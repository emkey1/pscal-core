#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // For strcmp, strdup, atoll
#include <float.h>
#include <math.h>
#include <ctype.h>
#include <errno.h>
#include <strings.h>
#include <limits.h>
#include <stdint.h>

#include "compiler/compiler.h"
#include "lexer/lexer.h"
#include "backend_ast/builtin.h" // For isBuiltin
#include "core/utils.h"
#include "core/wide_int.h"
#include "core/types.h"
#include "core/globals.h"
#include "core/type_registry.h"
#include "common/name_index.h"
#include "common/frontend_kind.h"
#include "common/stack_guard.h"
#include "ast/ast.h"
#include "symbol/symbol.h" // For access to the main global symbol table, if needed,
                           // though for bytecode compilation, we often build our own tables/mappings.
#include "vm/vm.h"         // For HostFunctionID
#include "compiler/explore.h"
#include "compiler/bytecode.h"
#include <stdlib.h>

// Debug printing gate
static PSCAL_THREAD_LOCAL int compiler_debug = 0;
#define DBG_PRINTF(...) do { if (compiler_debug) fprintf(stderr, __VA_ARGS__); } while(0)

#define MAX_LOCALS 32768 // A slot has 15 bits in a saved capture (core/cache.c)
#define NO_VTABLE_ENTRY -1

static PSCAL_THREAD_LOCAL bool compiler_had_error = false;

static bool compilerSucceeded(void) {
#ifdef SUPPRESS_EXIT
    /* An error that ends the process elsewhere, while the program was read or compiled. */
    if (pscalRunFailed()) {
        compiler_had_error = true;
    }
#endif
    return !compiler_had_error;
}
/* "too many constants" came once per constant past the limit: 9,477 lines for
 * a 50,000-entry map literal (an Aether test campaign, 2026-12-16). Once per
 * compile. */
static PSCAL_THREAD_LOCAL bool compiler_reported_constant_limit = false;

static void reportTooManyConstants(int line, int index) {
    compiler_had_error = true;
    if (compiler_reported_constant_limit) return;
    compiler_reported_constant_limit = true;
    fprintf(stderr, "%s: Compiler error: too many constants (%d). Limit is 65535.\n", pscalLineName(line), index);
}

/* Every level of a program comes through compileNode, compileStatement, compileRValue or
 * compileLValue, and each of them asks this first. Reported once per compile: what holds the
 * part that was left out is compiled to its end. */
static PSCAL_THREAD_LOCAL bool compiler_reported_nesting = false;

/* The mistakes in constant expressions that have been told, and how often one was met. */
enum { MISTAKES_KEPT = 32 };
static PSCAL_THREAD_LOCAL struct { int line, column; const char* format; } gTold[MISTAKES_KEPT];
static PSCAL_THREAD_LOCAL unsigned gToldCount = 0;
static PSCAL_THREAD_LOCAL unsigned gConstantMistakes = 0;

static void reportNestedTooDeeply(int line) {
    compiler_had_error = true;
    if (compiler_reported_nesting) return;
    compiler_reported_nesting = true;
    fprintf(stderr, "%s: Compiler error: " PSCAL_NESTED_TOO_DEEPLY ".\n", pscalLineName(line));
}

/* A part of the tree was left out, or a pass had no room to look into it. */
static bool reportTooDeepTree(void) {
    int line = astTooDeepLine(NULL);
    if (line) reportNestedTooDeeply(line);
    return line != 0;
}

/* Adds a jump still to be patched to a CASE statement's list. Out of memory is a compile
 * error and the jump is left out: the list is not written past its end, and no bytecode is
 * run from a compile that failed. */
static void compilerAppendJump(int **jumps, int *count, int offset) {
    int *grown = (int *)realloc(*jumps, (size_t)(*count + 1) * sizeof(int));
    if (!grown) {
        fprintf(stderr, "Memory allocation error compiling a CASE statement\n");
        compiler_had_error = true;
        return;
    }
    grown[(*count)++] = offset;
    *jumps = grown;
}
static PSCAL_THREAD_LOCAL const char* current_compilation_unit_name = NULL;
static PSCAL_THREAD_LOCAL AST* gCurrentProgramRoot = NULL;
static PSCAL_THREAD_LOCAL HashTable* current_class_const_table = NULL;
static PSCAL_THREAD_LOCAL AST* current_class_record_type = NULL;
static PSCAL_THREAD_LOCAL int compiler_dynamic_locals = 0;
static PSCAL_THREAD_LOCAL int anonymous_type_name_counter = 1;

typedef struct {
    int constant_index;
    int original_address;
    int element_index;
    char* symbol_name;
    Symbol* symbol_ref;
} AddressConstantEntry;

static VarType resolveOrdinalBuiltinTypeName(const char *name) {
    VarType type = lookupBuiltinPascalTypeName(name);
    if (!isOrdinalType(type)) {
        return TYPE_UNKNOWN;
    }
    return type;
}

static PSCAL_THREAD_LOCAL AddressConstantEntry* address_constant_entries = NULL;
static PSCAL_THREAD_LOCAL int address_constant_count = 0;
static PSCAL_THREAD_LOCAL int address_constant_capacity = 0;
typedef struct {
    BytecodeChunk* chunk;
    char** classes;
    int count;
    int capacity;
} VTableTrackerState;

typedef enum InterfaceBoxingResult {
    INTERFACE_BOX_NOT_NEEDED = 0,
    INTERFACE_BOX_DONE = 1,
    INTERFACE_BOX_FAILED = -1
} InterfaceBoxingResult;

static AST* lookupTypeChain(const char* name);
static AST* resolveTypeAlias(AST* type_node);
static AST* getRecordTypeFromExpr(AST* expr);
static AST* resolveInterfaceAST(AST* typeNode);
static AST* getParameterTypeAST(AST* param_node);
static AST* getInterfaceASTForParam(AST* param_node, AST* param_type);
static void emitConstantNoImmediate(BytecodeChunk* chunk, int constant_index, int line);
static bool procedureSymbolNeedsClosureLiteral(Symbol *psym);
static bool emitProcedureReferenceLiteral(Symbol *psym, BytecodeChunk *chunk, int line, AST *context_node);
static InterfaceBoxingResult maybeAutoBoxInterfaceForType(AST* interfaceType,
                                                          AST* valueExpr,
                                                          BytecodeChunk* chunk,
                                                          int line,
                                                          bool recoverWithNil,
                                                          bool strictRecord);
static const char* getSerializablePointerBaseTypeName(AST* type_node);
static const char* anonymousPointerTypeName(AST* pointer_type);
static bool emitImplicitMyselfFieldValue(BytecodeChunk* chunk, int line, const char* fieldName);
static bool emitImplicitMyselfFieldAddress(BytecodeChunk* chunk, int line, const char* fieldName);
static bool closureLiteralEscapesCurrentRoutine(AST *expr_node);
static void markClosureLiteralEscapes(Symbol *psym);
static PSCAL_THREAD_LOCAL BytecodeChunk* tracked_vtable_chunk = NULL;
static PSCAL_THREAD_LOCAL char** emitted_vtable_classes = NULL;
static PSCAL_THREAD_LOCAL int emitted_vtable_count = 0;
static PSCAL_THREAD_LOCAL int emitted_vtable_capacity = 0;
static PSCAL_THREAD_LOCAL VTableTrackerState* vtable_tracker_stack = NULL;
static PSCAL_THREAD_LOCAL int vtable_tracker_depth = 0;
static PSCAL_THREAD_LOCAL int vtable_tracker_capacity = 0;

static void freeVTableClassList(char** list, int count) {
    if (!list) return;
    for (int i = 0; i < count; i++) {
        free(list[i]);
    }
    free(list);
}

static void clearCurrentVTableTracker(void) {
    if (emitted_vtable_classes) {
        for (int i = 0; i < emitted_vtable_count; i++) {
            free(emitted_vtable_classes[i]);
        }
        free(emitted_vtable_classes);
    }
    emitted_vtable_classes = NULL;
    emitted_vtable_count = 0;
    emitted_vtable_capacity = 0;
}

static void initializeVTableTracker(BytecodeChunk* chunk) {
    if (vtable_tracker_depth != 0) {
        return;
    }
    clearCurrentVTableTracker();
    tracked_vtable_chunk = chunk;
}

static void ensureVTableTrackerForChunk(BytecodeChunk* chunk) {
    if (tracked_vtable_chunk == chunk) {
        return;
    }
    if (vtable_tracker_depth == 0) {
        clearCurrentVTableTracker();
    }
    tracked_vtable_chunk = chunk;
}

static bool vtableTrackerHasClass(const char* class_name) {
    if (!class_name) return false;
    for (int i = 0; i < emitted_vtable_count; i++) {
        if (strcmp(emitted_vtable_classes[i], class_name) == 0) {
            return true;
        }
    }
    return false;
}

static bool vtableTrackerEnsureCapacity(int needed) {
    if (needed <= emitted_vtable_capacity) {
        return true;
    }
    int new_capacity = emitted_vtable_capacity < 8 ? 8 : emitted_vtable_capacity * 2;
    while (new_capacity < needed) {
        if (new_capacity > INT_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }
    char** resized = realloc(emitted_vtable_classes,
                             (size_t)new_capacity * sizeof(char*));
    if (!resized) {
        fprintf(stderr, "Compiler error: Out of memory expanding vtable tracker.\n");
        compiler_had_error = true;
        return false;
    }
    emitted_vtable_classes = resized;
    emitted_vtable_capacity = new_capacity;
    return true;
}

static void vtableTrackerRecordClass(const char* class_name) {
    if (!class_name || vtableTrackerHasClass(class_name)) {
        return;
    }
    if (!vtableTrackerEnsureCapacity(emitted_vtable_count + 1)) {
        return;
    }
    char* copy = strdup(class_name);
    if (!copy) {
        fprintf(stderr, "Compiler error: Out of memory storing vtable tracker entry.\n");
        compiler_had_error = true;
        return;
    }
    emitted_vtable_classes[emitted_vtable_count++] = copy;
}

static bool pushVTableTrackerState(BytecodeChunk* chunk) {
    if (vtable_tracker_depth == vtable_tracker_capacity) {
        int new_capacity = vtable_tracker_capacity < 4 ? 4 : vtable_tracker_capacity * 2;
        VTableTrackerState* resized = realloc(vtable_tracker_stack,
                                              (size_t)new_capacity * sizeof(VTableTrackerState));
        if (!resized) {
            fprintf(stderr, "Compiler error: Out of memory growing vtable tracker stack.\n");
            compiler_had_error = true;
            return false;
        }
        vtable_tracker_stack = resized;
        vtable_tracker_capacity = new_capacity;
    }

    VTableTrackerState saved = {
        .chunk = tracked_vtable_chunk,
        .classes = emitted_vtable_classes,
        .count = emitted_vtable_count,
        .capacity = emitted_vtable_capacity,
    };
    vtable_tracker_stack[vtable_tracker_depth++] = saved;

    tracked_vtable_chunk = chunk;
    emitted_vtable_classes = NULL;
    emitted_vtable_count = 0;
    emitted_vtable_capacity = 0;

    if (saved.chunk == chunk && saved.classes && saved.count > 0) {
        emitted_vtable_capacity = saved.count;
        emitted_vtable_classes = (char**)malloc((size_t)saved.count * sizeof(char*));
        if (!emitted_vtable_classes) {
            fprintf(stderr, "Compiler error: Out of memory copying vtable tracker.\n");
            compiler_had_error = true;
            emitted_vtable_capacity = 0;
            return true;
        }
        for (int i = 0; i < saved.count; i++) {
            emitted_vtable_classes[i] = strdup(saved.classes[i]);
            if (!emitted_vtable_classes[i]) {
                fprintf(stderr, "Compiler error: Out of memory copying vtable tracker entry.\n");
                compiler_had_error = true;
                for (int j = 0; j < i; j++) {
                    free(emitted_vtable_classes[j]);
                }
                free(emitted_vtable_classes);
                emitted_vtable_classes = NULL;
                emitted_vtable_capacity = 0;
                emitted_vtable_count = 0;
                return true;
            }
        }
        emitted_vtable_count = saved.count;
    }
    return true;
}

static void popVTableTrackerState(void) {
    VTableTrackerState child = {
        .chunk = tracked_vtable_chunk,
        .classes = emitted_vtable_classes,
        .count = emitted_vtable_count,
        .capacity = emitted_vtable_capacity,
    };

    if (vtable_tracker_depth <= 0) {
        if (child.classes) {
            freeVTableClassList(child.classes, child.count);
        }
        tracked_vtable_chunk = NULL;
        emitted_vtable_classes = NULL;
        emitted_vtable_count = 0;
        emitted_vtable_capacity = 0;
        return;
    }

    VTableTrackerState parent = vtable_tracker_stack[--vtable_tracker_depth];
    tracked_vtable_chunk = parent.chunk;
    emitted_vtable_classes = parent.classes;
    emitted_vtable_count = parent.count;
    emitted_vtable_capacity = parent.capacity;

    if (!parent.chunk && child.chunk) {
        tracked_vtable_chunk = child.chunk;
        emitted_vtable_classes = child.classes;
        emitted_vtable_count = child.count;
        emitted_vtable_capacity = child.capacity;
        return;
    }

    if (parent.chunk == child.chunk && child.classes) {
        for (int i = 0; i < child.count; i++) {
            vtableTrackerRecordClass(child.classes[i]);
        }
    }

    if (child.classes) {
        freeVTableClassList(child.classes, child.count);
    }
}

static void recordAddressConstantEntry(int constant_index,
                                       int element_index,
                                       int address,
                                       const char* symbol_name,
                                       Symbol* symbol_ref) {
    if (constant_index < 0) return;
    if (address_constant_count >= address_constant_capacity) {
        int new_capacity = address_constant_capacity < 8 ? 8 : address_constant_capacity * 2;
        AddressConstantEntry* resized = (AddressConstantEntry*)realloc(address_constant_entries,
                                                                      (size_t)new_capacity * sizeof(AddressConstantEntry));
        if (!resized) {
            return;
        }
        address_constant_entries = resized;
        address_constant_capacity = new_capacity;
    }
    address_constant_entries[address_constant_count].constant_index = constant_index;
    address_constant_entries[address_constant_count].original_address = address;
    address_constant_entries[address_constant_count].element_index = element_index;
    address_constant_entries[address_constant_count].symbol_name = symbol_name ? strdup(symbol_name) : NULL;
    address_constant_entries[address_constant_count].symbol_ref = symbol_ref;
    address_constant_count++;
}

static void recordAddressConstant(int constant_index, int address) {
    recordAddressConstantEntry(constant_index, -1, address, NULL, NULL);
}

/* A constant for a routine's address. Until settleAddressConstants() gives it its value it is a Void, which no other
 * constant is the same as: a number of the program's that is equal to an address must not move with it. */
static int addAddressConstant(BytecodeChunk* chunk) {
    Value place = makeVoid();
    return addConstantToChunk(chunk, &place);
}

static void recordArrayAddressConstant(int constant_index, int element_index, int address) {
    recordAddressConstantEntry(constant_index, element_index, address, NULL, NULL);
}

static void recordNamedAddressConstant(int constant_index, int address, const char* symbol_name, Symbol* symbol_ref) {
    recordAddressConstantEntry(constant_index, -1, address, symbol_name, symbol_ref);
}

static void resetAddressConstantTracking(void) {
    for (int i = 0; i < address_constant_count; ++i) {
        free(address_constant_entries[i].symbol_name);
        address_constant_entries[i].symbol_name = NULL;
        address_constant_entries[i].symbol_ref = NULL;
    }
    address_constant_count = 0;
}

void compilerEnableDynamicLocals(int enable) {
    compiler_dynamic_locals = enable ? 1 : 0;
}

void compilerSetCurrentUnitName(const char *name) {
    current_compilation_unit_name = name;
}

const char *compilerCurrentUnitName(void) {
    return current_compilation_unit_name;
}

static bool astNodeIsDescendant(AST* ancestor, AST* node) {
    if (!ancestor || !node) return false;
    for (AST* cur = node; cur != NULL; cur = cur->parent) {
        if (cur == ancestor) return true;
    }
    return false;
}

// Forward declarations for helpers used before definition
static void emitConstant(BytecodeChunk* chunk, int constant_index, int line);
static void emitDefineGlobal(BytecodeChunk* chunk, int name_idx, int line);
static void emitConstantIndex16(BytecodeChunk* chunk, int constant_index, int line);
static void emitGlobalNameIdx(BytecodeChunk* chunk, OpCode op8, OpCode op16,
                              int name_idx, int line);
static bool recordTypeHasVTable(AST* recordType);
static int slotsBeforeFields(AST* recordType);
static bool emitDirectStoreForVariable(AST* lvalue, BytecodeChunk* chunk, int line);
static bool resolveUnitQualifiedGlobal(AST* node, char* outName, size_t outSize, Symbol** outSymbol);
static void queueDeferredGlobalInitializer(AST* var_decl);
static void emitDeferredGlobalInitializers(BytecodeChunk* chunk);
static void emitGlobalInitializerForVar(AST* var_decl, AST* varNameNode,
                                       AST* actual_type_def_node,
                                       BytecodeChunk* chunk);
static void emitGlobalVarDefinition(AST* var_decl,
                                    AST* varNameNode,
                                    AST* type_specifier_node,
                                    AST* actual_type_def_node,
                                    BytecodeChunk* chunk,
                                    bool emit_initializer);
static void noteGlobalDeclared(const char* name);
static bool valueToOrdinal(const Value* value, long long* out);
static AST* resolveTypeAlias(AST* typeNode);
static bool isReaTypeParameter(const AST* type);

typedef struct {
    char* name;
    int depth; // Scope depth
    bool is_ref;
    bool is_captured;
    bool boxed;   // lives in a cell from the routine's start (see pascalBoxEscapingLocals)
    AST* decl_node;
} CompilerLocal;

typedef struct {
    int start;          // Address of the loop's start
    int* break_jumps;   // Dynamic array of jump instructions from 'break'
    int break_count;    // Number of 'break' statements
    int* continue_jumps; // Dynamic array of jump instructions from 'continue'
    int continue_count;  // Number of 'continue' statements
    int continue_target; // If known, 'continue' jumps directly here
    int scope_depth;    // The scope depth of this loop
    bool is_switch;     // C's switch: 'break' leaves it, 'continue' belongs to the loop around it
} Loop;

// The loops (and C switches) around the statement that is being compiled
static PSCAL_THREAD_LOCAL Loop* loop_stack = NULL;
static PSCAL_THREAD_LOCAL int loop_capacity = 0;
static PSCAL_THREAD_LOCAL int loop_depth = -1; // -1 means we are not in a loop

typedef struct {
    bool is_field;
    char base_name[MAX_SYMBOL_LENGTH];
    char field_name[MAX_SYMBOL_LENGTH];
} LoopControlTarget;

// On the heap, since a TLS block is per thread whether or not the thread compiles.
static PSCAL_THREAD_LOCAL LoopControlTarget* loop_control_stack = NULL;
static PSCAL_THREAD_LOCAL int loop_control_capacity = 0;
static PSCAL_THREAD_LOCAL int loop_control_depth = 0;

typedef struct {
    uint16_t index;
    bool isLocal;
    bool is_ref;
    bool source_is_ref;
} CompilerUpvalue;

#define MAX_UPVALUES 255 // Symbol.upvalue_count is a uint8_t

typedef struct FunctionCompilerState {
    CompilerLocal* locals;
    int local_capacity;
    NameIndex local_names; // Of locals, but may still have some past local_count
    int local_count;
    int max_local_count;
    int max_slot_used;
    int scope_depth;
    const char* name;
    struct FunctionCompilerState* enclosing;
    Symbol* function_symbol;
    CompilerUpvalue upvalues[MAX_UPVALUES];
    int upvalue_count;
    bool returns_value;
    bool locals_full; // "Too many local variables" was said for this routine
    AST* box_block;   // the routine's block, whose boxed locals are boxed after its declarations
} FunctionCompilerState;

static PSCAL_THREAD_LOCAL FunctionCompilerState* current_function_compiler = NULL;
static PSCAL_THREAD_LOCAL bool inline_routine_active = false;
static PSCAL_THREAD_LOCAL int inline_routine_result_slot = -1;
static PSCAL_THREAD_LOCAL int* inline_routine_exit_jumps = NULL;
static PSCAL_THREAD_LOCAL int inline_routine_exit_count = 0;
static PSCAL_THREAD_LOCAL int inline_routine_exit_capacity = 0;

static int addUpvalue(FunctionCompilerState* fc, uint16_t index, bool isLocal, bool is_ref, bool source_is_ref);
static void emitLocalOp(BytecodeChunk* chunk, uint8_t opcode, int slot, int line);
static void emitPascalLocalBoxes(BytecodeChunk* chunk, int line);

/* Captures for nested routines reached from below their enclosing routine.
 *
 * A nested routine reaches its enclosing routine's variables through upvalues
 * bound at each call. Called from that routine, they come from its frame.
 * Called from deeper inside it (by a sibling, by itself, by a routine nested
 * in either, or by a closure of any of these that outlived the enclosing
 * frame), the VM binds them through the caller's own upvalues
 * (vmBindNestedCallUpvalues, vm.c). So such a caller, and every routine
 * between it and the enclosing routine, captures each variable the callee
 * captures; a closure literal taken there captures through the same chain.
 *
 * A callee whose body comes later (forward, mutual recursion, a routine
 * nested in the callee calling it) knows its captures only once that body is
 * compiled, so each such call is recorded, and a routine whose list grows
 * after its body was compiled passes the growth on to its recorded callers.
 * A list a closure literal has been emitted from cannot grow (the literal
 * pushed one address per upvalue); a call that would need it to falls back
 * on the VM's search for the enclosing routine's frame. All of this is
 * within one top-level routine, and is dropped when that one is compiled. */
typedef struct {
    Symbol* caller;
    Symbol* callee;
} NestedCallCapture;

#define NESTED_CAPTURE_PATH_MAX 64
#define NESTED_CAPTURE_LIST_MAX 255  // Symbol.upvalue_count is a uint8_t

static PSCAL_THREAD_LOCAL NestedCallCapture* nested_call_captures = NULL;
static PSCAL_THREAD_LOCAL int nested_call_capture_count = 0;
static PSCAL_THREAD_LOCAL int nested_call_capture_capacity = 0;
static PSCAL_THREAD_LOCAL Symbol** fixed_capture_lists = NULL;  // routines a closure literal was emitted for
static PSCAL_THREAD_LOCAL int fixed_capture_list_count = 0;
static PSCAL_THREAD_LOCAL int fixed_capture_list_capacity = 0;
static PSCAL_THREAD_LOCAL Symbol** grown_capture_lists = NULL;  // compiled routines whose list grew, to pass on
static PSCAL_THREAD_LOCAL int grown_capture_list_count = 0;
static PSCAL_THREAD_LOCAL int grown_capture_list_capacity = 0;

static bool appendCaptureSymbol(Symbol*** list, int* count, int* capacity, Symbol* sym) {
    for (int i = 0; i < *count; i++) {
        if ((*list)[i] == sym) {
            return true;
        }
    }
    if (*count == *capacity) {
        int cap = *capacity ? *capacity * 2 : 8;
        Symbol** grown = (Symbol**)realloc(*list, sizeof(Symbol*) * (size_t)cap);
        if (!grown) {
            fprintf(stderr, "Compiler error: Out of memory tracking nested routine captures.\n");
            compiler_had_error = true;
            return false;
        }
        *list = grown;
        *capacity = cap;
    }
    (*list)[(*count)++] = sym;
    return true;
}

static void resetNestedCallCaptures(void) {
    free(nested_call_captures);
    nested_call_captures = NULL;
    nested_call_capture_count = 0;
    nested_call_capture_capacity = 0;
    free(fixed_capture_lists);
    fixed_capture_lists = NULL;
    fixed_capture_list_count = 0;
    fixed_capture_list_capacity = 0;
    free(grown_capture_lists);
    grown_capture_lists = NULL;
    grown_capture_list_count = 0;
    grown_capture_list_capacity = 0;
}

// The compiler state of `sym` while its body is being compiled; its symbol
// gets the capture list only at the end of the body.
static FunctionCompilerState* liveFunctionCompilerFor(const Symbol* sym) {
    for (FunctionCompilerState* fc = current_function_compiler; fc; fc = fc->enclosing) {
        if (fc->function_symbol == sym) {
            return fc;
        }
    }
    return NULL;
}

static bool captureListIsFixed(const Symbol* sym) {
    for (int i = 0; i < fixed_capture_list_count; i++) {
        if (fixed_capture_lists[i] == sym) {
            return true;
        }
    }
    return false;
}

static int findCapture(const Symbol* sym, bool isLocal, uint16_t index) {
    FunctionCompilerState* fc = liveFunctionCompilerFor(sym);
    int count = fc ? fc->upvalue_count : sym->upvalue_count;
    for (int i = 0; i < count; i++) {
        bool up_local = fc ? fc->upvalues[i].isLocal : sym->upvalues[i].isLocal;
        uint16_t up_index = fc ? fc->upvalues[i].index : sym->upvalues[i].index;
        if (up_local == isLocal && up_index == index) {
            return i;
        }
    }
    return -1;
}

// Adds (isLocal, index) to the capture list of `sym`; -1 when it cannot grow.
static int addCapture(Symbol* sym, bool isLocal, uint16_t index, bool source_is_ref) {
    FunctionCompilerState* fc = liveFunctionCompilerFor(sym);
    if (fc) {
        if (fc->upvalue_count >= NESTED_CAPTURE_LIST_MAX) {
            return -1;
        }
        return addUpvalue(fc, index, isLocal, false, source_is_ref);
    }
    if (sym->upvalue_count >= NESTED_CAPTURE_LIST_MAX || captureListIsFixed(sym)) {
        return -1;
    }
    bool boxed = false;
    if (isLocal) {
        FunctionCompilerState* home = sym->enclosing ? liveFunctionCompilerFor(sym->enclosing) : NULL;
        boxed = home && index < home->local_count && home->locals[index].boxed;
    }
    int at = sym->upvalue_count++;
    sym->upvalues[at].index = index;
    sym->upvalues[at].isLocal = isLocal;
    sym->upvalues[at].is_ref = boxed;
    sym->upvalues[at].source_is_ref = boxed ? false : source_is_ref;
    appendCaptureSymbol(&grown_capture_lists, &grown_capture_list_count, &grown_capture_list_capacity, sym);
    return at;
}

// Fills path[] with `routine` and its enclosing routines up to, not including,
// `home`. Returns their number: 0 when routine is home, -1 when home does not
// enclose it.
static int lexicalPathTo(Symbol* routine, const Symbol* home, Symbol** path) {
    int depth = 0;
    for (Symbol* s = routine; s; s = s->enclosing) {
        if (s == home) {
            return depth;
        }
        if (depth == NESTED_CAPTURE_PATH_MAX) {
            return -1;
        }
        path[depth++] = s;
    }
    return -1;
}

// The position in path[0]'s capture list of the variable that a routine nested
// directly in `home` captures as (isLocal, index), where path[] is from
// lexicalPathTo(path[0], home). Adds it to each routine on the way that lacks
// it; -1 when one of them cannot take it.
static int captureThroughPath(Symbol* const* path, int depth, bool isLocal, uint16_t index, bool source_is_ref) {
    for (int level = depth - 1; level >= 0; --level) {
        int at = findCapture(path[level], isLocal, index);
        if (at < 0) {
            at = addCapture(path[level], isLocal, index, source_is_ref);
        }
        if (at < 0) {
            return -1;
        }
        isLocal = false;
        index = (uint8_t)at;
    }
    return index;
}

static void captureCalleeVariables(Symbol* caller, Symbol* callee) {
    Symbol* path[NESTED_CAPTURE_PATH_MAX];
    int depth = lexicalPathTo(caller, callee->enclosing, path);
    if (depth <= 0) {
        return;
    }
    FunctionCompilerState* live = liveFunctionCompilerFor(callee);
    int count = live ? live->upvalue_count : callee->upvalue_count;
    for (int i = 0; i < count; i++) {
        bool isLocal = live ? live->upvalues[i].isLocal : callee->upvalues[i].isLocal;
        uint16_t index = live ? live->upvalues[i].index : callee->upvalues[i].index;
        bool source_is_ref = live ? live->upvalues[i].source_is_ref : callee->upvalues[i].source_is_ref;
        if (captureThroughPath(path, depth, isLocal, index, source_is_ref) < 0) {
            return;
        }
    }
}

static void passOnCaptureGrowth(void) {
    while (grown_capture_list_count > 0) {
        Symbol* grown = grown_capture_lists[--grown_capture_list_count];
        for (int i = 0; i < nested_call_capture_count; i++) {
            if (nested_call_captures[i].callee == grown) {
                captureCalleeVariables(nested_call_captures[i].caller, grown);
            }
        }
    }
}

// A call or spawn of `callee` compiled in the current routine.
static void captureForNestedCall(Symbol* callee) {
    if (callee && callee->is_alias && callee->real_symbol) {
        callee = callee->real_symbol;
    }
    FunctionCompilerState* fc = current_function_compiler;
    if (!callee || !fc || !fc->function_symbol || !fc->enclosing || inline_routine_active) {
        return;
    }
    Symbol* caller = fc->function_symbol;
    Symbol* path[NESTED_CAPTURE_PATH_MAX];
    // A forward-declared routine learns its enclosing routine with its body:
    // record the call, and let captureListCompiled() settle it then.
    bool pending = !callee->enclosing && !callee->is_body_compiled;
    if (!pending && (!callee->enclosing || lexicalPathTo(caller, callee->enclosing, path) <= 0)) {
        return;
    }
    bool recorded = false;
    for (int i = 0; i < nested_call_capture_count && !recorded; i++) {
        recorded = nested_call_captures[i].caller == caller && nested_call_captures[i].callee == callee;
    }
    if (!recorded) {
        if (nested_call_capture_count == nested_call_capture_capacity) {
            int cap = nested_call_capture_capacity ? nested_call_capture_capacity * 2 : 8;
            NestedCallCapture* grown = (NestedCallCapture*)realloc(nested_call_captures,
                                                                   sizeof(NestedCallCapture) * (size_t)cap);
            if (!grown) {
                fprintf(stderr, "Compiler error: Out of memory tracking nested routine captures.\n");
                compiler_had_error = true;
                return;
            }
            nested_call_captures = grown;
            nested_call_capture_capacity = cap;
        }
        nested_call_captures[nested_call_capture_count].caller = caller;
        nested_call_captures[nested_call_capture_count].callee = callee;
        nested_call_capture_count++;
    }
    captureCalleeVariables(caller, callee);
    passOnCaptureGrowth();
}

// A closure literal's capture list is fixed when it is emitted. A routine it
// calls that is still being compiled (the literal sits inside it and calls it
// back, or calls a sibling being compiled around it) may capture more of its
// enclosing routine afterwards, which the literal could then not pass on: on
// a worker thread, with no frame of the enclosing routine to fall back on,
// that call failed. Have such a callee capture every variable of its
// enclosing routine now, and the literal take them, before it is fixed.
static void captureForLiteralCallees(Symbol* literal) {
    if (!literal || inline_routine_active) return;
    for (int i = 0; i < nested_call_capture_count; i++) {
        if (nested_call_captures[i].caller != literal) continue;
        Symbol* callee = nested_call_captures[i].callee;
        FunctionCompilerState* calleeFc = liveFunctionCompilerFor(callee);
        FunctionCompilerState* encl = calleeFc ? calleeFc->enclosing : NULL;
        if (!encl || !callee->enclosing || encl->function_symbol != callee->enclosing) continue;
        for (int l = 0; l < encl->local_count && calleeFc->upvalue_count < NESTED_CAPTURE_LIST_MAX; l++) {
            if (!encl->locals[l].name) continue;
            if (findCapture(callee, true, (uint16_t)l) >= 0) continue;
            encl->locals[l].is_captured = true;
            if (addUpvalue(calleeFc, (uint16_t)l, true, false, encl->locals[l].is_ref) < 0) break;
        }
        for (int u = 0; u < encl->upvalue_count && calleeFc->upvalue_count < NESTED_CAPTURE_LIST_MAX; u++) {
            if (findCapture(callee, false, (uint8_t)u) >= 0) continue;
            if (addUpvalue(calleeFc, (uint8_t)u, false, false, encl->upvalues[u].source_is_ref) < 0) break;
        }
        captureCalleeVariables(literal, callee);
    }
}

// The body of `sym` has been compiled and its symbol holds its capture list.
static void captureListCompiled(Symbol* sym) {
    if (inline_routine_active) {
        return;
    }
    appendCaptureSymbol(&grown_capture_lists, &grown_capture_list_count, &grown_capture_list_capacity, sym);
    passOnCaptureGrowth();
}

static int addStringConstant(BytecodeChunk* chunk, const char* str);
static int addIntConstant(BytecodeChunk* chunk, long long intValue);
static void noteLocalSlotUse(FunctionCompilerState* fc, int slot);
static void addLocal(FunctionCompilerState* fc, const char* name, int line, bool is_ref);
static int resolveLocal(FunctionCompilerState* fc, const char* name);
static void keepInlineBody(AST* held, const AST* decl, bool nested);
#define PASCAL_SHADOWED_RESULT_LOCAL "__result_of_shadowed_function"
static AST* resolveTypeAlias(AST* type_node);
static const char* ensureSerializableTypeName(AST* type_node);
static long long pascalShortStringCap(AST* td);
static int addArrayElemTypeNameConstant(BytecodeChunk* chunk, AST* arrayType, AST* elemType);
static void emitDefaultValue(BytecodeChunk* chunk, VarType type, AST* type_node, int line);
static void recordInlineRoutineExitJump(int jump_opcode_offset);

static void recordInlineRoutineExitJump(int jump_opcode_offset) {
    if (!inline_routine_active) {
        return;
    }
    if (inline_routine_exit_count >= inline_routine_exit_capacity) {
        int new_capacity = inline_routine_exit_capacity > 0 ? inline_routine_exit_capacity * 2 : 8;
        int* grown = (int*)realloc(inline_routine_exit_jumps, sizeof(int) * (size_t)new_capacity);
        if (!grown) {
            fprintf(stderr, "Compiler error: failed to grow inline exit jump list.\n");
            compiler_had_error = true;
            return;
        }
        inline_routine_exit_jumps = grown;
        inline_routine_exit_capacity = new_capacity;
    }
    inline_routine_exit_jumps[inline_routine_exit_count++] = jump_opcode_offset;
}

/* The function gives a routine back (`function f: TCallback`). */
static bool pascalResultIsRoutine(const FunctionCompilerState* fc) {
    AST* decl = (fc && fc->function_symbol) ? fc->function_symbol->type_def : NULL;
    AST* t = (decl && decl->type == AST_FUNCTION_DECL) ? resolveTypeAlias(decl->right) : NULL;
    if (t && t->type == AST_TYPE_DECL && t->left) t = resolveTypeAlias(t->left);
    return t && t->type == AST_PROC_PTR_TYPE;
}

static bool isCurrentFunctionResultIdentifier(const FunctionCompilerState* fc, const char* name) {
    if (!fc || !fc->returns_value || !name) {
        return false;
    }
    if (!frontendIsPascal()) {
        return false;
    }

    if (strcasecmp(name, "result") == 0) {
        return true;
    }

    if (fc->name && strcasecmp(name, fc->name) == 0) {
        return resolveLocal((FunctionCompilerState*)fc, PASCAL_SHADOWED_RESULT_LOCAL) < 0;
    }

    if (fc->name) {
        const char* dot = strrchr(fc->name, '.');
        if (dot && dot[1] != '\0' && strcasecmp(name, dot + 1) == 0) {
            return true;
        }
    }

    return false;
}

/* The element type and type name of a `file of T` (or of a type naming
 * one), for a global's DEFINE_GLOBAL and a local's INIT_LOCAL_FILE. The name is T as written, so
 * the VM's lookupType finds a record's definition. */
static void fileElementInfo(AST *fileType, VarType *outType, const char **outName, bool *outText) {
    *outType = TYPE_VOID;
    *outName = "";
    *outText = false;
    AST *resolved_file_type = resolveTypeAlias(fileType);
    if (resolved_file_type && resolved_file_type->type == AST_TYPE_DECL && resolved_file_type->left) {
        resolved_file_type = resolveTypeAlias(resolved_file_type->left);
    }
    if (resolved_file_type && resolved_file_type->type == AST_VAR_DECL && resolved_file_type->right) {
        resolved_file_type = resolveTypeAlias(resolved_file_type->right);
    }
    if (!resolved_file_type || resolved_file_type->type != AST_VARIABLE ||
        !resolved_file_type->token || !resolved_file_type->token->value) {
        return;
    }
    const char *file_token = resolved_file_type->token->value;
    if (strcasecmp(file_token, "file") == 0 && resolved_file_type->right) {
        AST *written = resolved_file_type->right;
        AST *element_node = resolveTypeAlias(written);
        AST *source_node = element_node ? element_node : written;
        if (source_node && source_node->var_type != TYPE_VOID && source_node->var_type != TYPE_UNKNOWN) {
            *outType = source_node->var_type;
        }
        if ((written->type == AST_VARIABLE || written->type == AST_TYPE_REFERENCE) &&
            written->token && written->token->value && lookupType(written->token->value)) {
            *outName = written->token->value;
        } else if (source_node && source_node->token && source_node->token->value) {
            *outName = source_node->token->value;
        }
    } else if (strcasecmp(file_token, "text") == 0 || strcasecmp(file_token, "textfile") == 0) {
        *outText = true;
    } else if (frontendIsPascal() && strcasecmp(file_token, "file") == 0 && !resolved_file_type->right) {
        /* An untyped file: TYPE_UNKNOWN tells the VM, so it opens in binary
         * and FileSize, Seek and FilePos count records of its record size. */
        *outType = TYPE_UNKNOWN;
    }
}

static void emitRoutineResultSlotInit(AST* type_specifier_node,
                                      int slot,
                                      BytecodeChunk* chunk,
                                      int line) {
    if (slot < 0 || !type_specifier_node || !current_function_compiler) {
        return;
    }

    AST* actual_type_def_node = resolveTypeAlias(type_specifier_node);
    if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_DECL &&
        actual_type_def_node->left) {
        actual_type_def_node = resolveTypeAlias(actual_type_def_node->left);
    }
    if (!actual_type_def_node) {
        return;
    }

    if (actual_type_def_node->var_type == TYPE_ARRAY) {
        int dimension_count = actual_type_def_node->child_count;
        if (dimension_count > 255) {
            fprintf(stderr, "%s: Compiler error: Maximum array dimensions (255) exceeded.\n", pscalLineName(line));
            compiler_had_error = true;
            return;
        }

        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, INIT_LOCAL_ARRAY, slot, line);
        writeBytecodeChunk(chunk, (uint8_t)dimension_count, line);

        for (int dim = 0; dim < dimension_count; dim++) {
            AST* subrange = actual_type_def_node->children[dim];
            if (subrange && subrange->type == AST_SUBRANGE) {
                Value lower_b = evaluateCompileTimeValue(subrange->left);
                Value upper_b = evaluateCompileTimeValue(subrange->right);
                long long lower_ord = 0;
                long long upper_ord = 0;

                if (valueToOrdinal(&lower_b, &lower_ord)) {
                    emitConstantIndex16(chunk, addIntConstant(chunk, lower_ord), line);
                } else {
                    fprintf(stderr, "%s: Compiler error: Array bound did not evaluate to a constant ordinal.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                freeValue(&lower_b);

                if (valueToOrdinal(&upper_b, &upper_ord)) {
                    emitConstantIndex16(chunk, addIntConstant(chunk, upper_ord), line);
                } else {
                    fprintf(stderr, "%s: Compiler error: Array bound did not evaluate to a constant ordinal.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                freeValue(&upper_b);
            } else {
                fprintf(stderr, "%s: Compiler error: Malformed array return type.\n", pscalLineName(line));
                compiler_had_error = true;
                emitShort(chunk, 0, line);
                emitShort(chunk, 0, line);
            }
        }

        AST* elem_type = actual_type_def_node->right;
        writeBytecodeChunk(chunk, (uint8_t)(elem_type ? elem_type->var_type : TYPE_VOID), line);
        /* An anonymous element type (`array of array of Real`) gets a name
         * the VM can look up, as a local variable's does, so SetLength on
         * Result knows what its rows hold. */
        emitConstantIndex16(chunk, addArrayElemTypeNameConstant(chunk, actual_type_def_node, elem_type), line);
        return;
    }

    if (actual_type_def_node->type == AST_RECORD_TYPE) {
        emitDefaultValue(chunk, TYPE_RECORD, actual_type_def_node, line);
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, SET_LOCAL, slot, line);
        return;
    }

    if (actual_type_def_node->var_type == TYPE_STRING) {
        int len = 0;
        if (actual_type_def_node->right) {
            Value len_val = evaluateCompileTimeValue(actual_type_def_node->right);
            if (VALUE_TYPE(len_val) == TYPE_INTEGER) {
                len = (int)VAL_INT(len_val);
                if (len < 0 || len > 255) {
                    fprintf(stderr, "%s: Compiler error: Fixed string length out of range (0-255).\n", pscalLineName(line));
                    compiler_had_error = true;
                    len = 0;
                }
            } else {
                fprintf(stderr, "%s: Compiler error: String length did not evaluate to a constant integer.\n", pscalLineName(line));
                compiler_had_error = true;
            }
            freeValue(&len_val);
        }

        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, INIT_LOCAL_STRING, slot, line);
        writeBytecodeChunk(chunk, (uint8_t)len, line);
        return;
    }

    if (actual_type_def_node->var_type == TYPE_FILE) {
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, INIT_LOCAL_FILE, slot, line);
        writeBytecodeChunk(chunk, (uint8_t)TYPE_VOID, line);
        emitConstantIndex16(chunk, addStringConstant(chunk, ""), line);
        return;
    }

    if (actual_type_def_node->var_type == TYPE_POINTER) {
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, INIT_LOCAL_POINTER, slot, line);

        const char* type_name = "";
        AST* ptr_ast = type_specifier_node ? type_specifier_node : actual_type_def_node;
        if (ptr_ast && ptr_ast->type == AST_POINTER_TYPE) {
            AST* base = ptr_ast->right;
            if (base && base->token && base->token->value) {
                type_name = base->token->value;
            } else if (ptr_ast->token && ptr_ast->token->value) {
                type_name = ptr_ast->token->value;
            }
        }
        if (type_name[0] == '\0') {
            if (type_specifier_node && type_specifier_node->token && type_specifier_node->token->value) {
                type_name = type_specifier_node->token->value;
            } else if (actual_type_def_node->token && actual_type_def_node->token->value) {
                type_name = actual_type_def_node->token->value;
            }
        }
        emitConstantIndex16(chunk, addStringConstant(chunk, type_name ? type_name : ""), line);
        return;
    }

    /* A real result starts as a real of its declared type, as a declared real
     * local does: otherwise the first value stored types the slot, and a
     * Double function whose result was set from a Single literal (Result :=
     * 0.0) rounded every later sum to Single. */
    /* The same for an integer result: `Result := 0` in an Int64 or UInt64
     * function typed the slot as a 32-bit integer, and every later
     * `Result := Result * x` or `Result += x` wrapped at 32 bits. */
    if (frontendIsPascal() && (isRealType(actual_type_def_node->var_type) ||
                               isIntegerFamilyType(actual_type_def_node->var_type))) {
        emitDefaultValue(chunk, actual_type_def_node->var_type, actual_type_def_node, line);
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, SET_LOCAL, slot, line);
    }
}

static void emitInlineParamSlotInit(AST* type_specifier_node,
                                    int slot,
                                    bool by_ref,
                                    BytecodeChunk* chunk,
                                    int line) {
    if (!current_function_compiler || slot < 0) {
        return;
    }

    if (by_ref) {
        const char* type_name = ensureSerializableTypeName(type_specifier_node);
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, INIT_LOCAL_POINTER, slot, line);
        emitConstantIndex16(chunk, addStringConstant(chunk, type_name ? type_name : ""), line);
        return;
    }

    emitRoutineResultSlotInit(type_specifier_node, slot, chunk, line);
}

// Track global objects created with NEW so their hidden
// vtable fields can be initialised after all vtables are defined.
typedef struct {
    char* var_name;
    char* class_name;
} PendingGlobalVTableInit;

static PSCAL_THREAD_LOCAL PendingGlobalVTableInit* pending_global_vtables = NULL;
static PSCAL_THREAD_LOCAL int pending_global_vtable_count = 0;

static PSCAL_THREAD_LOCAL bool postpone_global_initializers = false;
static PSCAL_THREAD_LOCAL AST** deferred_global_initializers = NULL;
static PSCAL_THREAD_LOCAL int deferred_global_initializer_count = 0;
static PSCAL_THREAD_LOCAL int deferred_global_initializer_capacity = 0;
static PSCAL_THREAD_LOCAL NameIndex deferred_global_initializer_index; // By the node's address

// Global declarations a C-like frontend left in the program's statement list
// rather than its declaration section, because there they interleave with
// executable statements and the order between the two is part of the source's
// meaning. Their slots are defined up front (see hoistStatementGlobalSlots)
// and only the initializing store runs at the declaration's own position.
static PSCAL_THREAD_LOCAL AST** ordered_global_slot_decls = NULL;
static PSCAL_THREAD_LOCAL int ordered_global_slot_decl_count = 0;
static PSCAL_THREAD_LOCAL int ordered_global_slot_decl_capacity = 0;
// Set while such an initializer is emitted at its source position.
static PSCAL_THREAD_LOCAL bool emitting_ordered_global_init = false;

// A declaration inside a block of the main program -- an `if` or loop body, a
// bare `{ }`, the header of a C-style `for` -- has no function frame to hold
// it, so it lives in a global slot. Naming that slot after the variable made
// every such block share it: two sibling blocks that each declared `k`
// defined one slot twice ("Global variable 'k' redefined", or a type clash
// when the two declared different types), and a block-local `k` overwrote the
// real global `k` it only shadows. Each block-scoped declaration therefore gets
// a slot of its own, "<name>@<n>" ('@' never occurs in an identifier), and a
// reference to the name from inside that block resolves to it. A second
// declaration of the name in the *same* block reuses the slot, so the VM still
// reports it as a redefinition, just as it does for two top-level ones.
typedef struct {
    char* name;       // the name as the source spells it
    char* slot_name;  // the global slot the declaration lives in
    AST* scope;       // the block that declared it
} TopLevelBlockVar;

static PSCAL_THREAD_LOCAL TopLevelBlockVar* top_level_block_vars = NULL;
static PSCAL_THREAD_LOCAL int top_level_block_var_count = 0;
static PSCAL_THREAD_LOCAL int top_level_block_var_capacity = 0;
static PSCAL_THREAD_LOCAL AST** top_level_block_scopes = NULL;  // innermost last
static PSCAL_THREAD_LOCAL int top_level_block_depth = 0;
static PSCAL_THREAD_LOCAL int top_level_block_scope_capacity = 0;
// Never reset: modules and the program compile into one chunk, so a slot name
// must stay unique across every compile in the process.
static PSCAL_THREAD_LOCAL int top_level_block_serial = 0;

// Opens `scope` as a block of the main program; returns the mark that
// endTopLevelBlockScope() unwinds its declarations to.
static int beginTopLevelBlockScope(AST* scope) {
    if (top_level_block_depth >= top_level_block_scope_capacity) {
        int new_capacity = top_level_block_scope_capacity ? top_level_block_scope_capacity * 2 : 8;
        AST** resized = realloc(top_level_block_scopes, sizeof(AST*) * (size_t)new_capacity);
        if (!resized) {
            fprintf(stderr, "Compiler error: Out of memory tracking block scopes.\n");
            compiler_had_error = true;
            return top_level_block_var_count;
        }
        top_level_block_scopes = resized;
        top_level_block_scope_capacity = new_capacity;
    }
    top_level_block_scopes[top_level_block_depth++] = scope;
    return top_level_block_var_count;
}

static void endTopLevelBlockScope(AST* scope, int mark) {
    while (top_level_block_var_count > mark) {
        TopLevelBlockVar* var = &top_level_block_vars[--top_level_block_var_count];
        free(var->name);
        free(var->slot_name);
    }
    if (top_level_block_depth > 0 && top_level_block_scopes[top_level_block_depth - 1] == scope) {
        top_level_block_depth--;
    }
}

static void resetTopLevelBlockScopes(void) {
    endTopLevelBlockScope(NULL, 0);
    top_level_block_depth = 0;
}

static void freeTopLevelBlockScopes(void) {
    resetTopLevelBlockScopes();
    free(top_level_block_vars);
    top_level_block_vars = NULL;
    top_level_block_var_capacity = 0;
    free(top_level_block_scopes);
    top_level_block_scopes = NULL;
    top_level_block_scope_capacity = 0;
}

// True while a declaration compiled now belongs to a block of the main program
// rather than to the program itself or to a routine.
static bool inTopLevelBlockScope(void) {
    return top_level_block_depth > 0 && current_function_compiler == NULL;
}

// The slot for a declaration of `name` in the innermost open block.
static const char* declareTopLevelBlockVar(const char* name) {
    AST* scope = top_level_block_scopes[top_level_block_depth - 1];
    for (int i = top_level_block_var_count - 1;
         i >= 0 && top_level_block_vars[i].scope == scope; i--) {
        if (strcasecmp(top_level_block_vars[i].name, name) == 0) {
            return top_level_block_vars[i].slot_name;
        }
    }
    if (top_level_block_var_count >= top_level_block_var_capacity) {
        int new_capacity = top_level_block_var_capacity ? top_level_block_var_capacity * 2 : 16;
        TopLevelBlockVar* resized = realloc(top_level_block_vars,
                                            sizeof(TopLevelBlockVar) * (size_t)new_capacity);
        if (!resized) {
            fprintf(stderr, "Compiler error: Out of memory tracking block-scoped variables.\n");
            compiler_had_error = true;
            return name;
        }
        top_level_block_vars = resized;
        top_level_block_var_capacity = new_capacity;
    }
    size_t slot_len = strlen(name) + 16;
    char* slot_name = malloc(slot_len);
    char* name_copy = strdup(name);
    if (!slot_name || !name_copy) {
        free(slot_name);
        free(name_copy);
        fprintf(stderr, "Compiler error: Out of memory naming a block-scoped variable.\n");
        compiler_had_error = true;
        return name;
    }
    snprintf(slot_name, slot_len, "%s@%d", name, ++top_level_block_serial);
    TopLevelBlockVar* var = &top_level_block_vars[top_level_block_var_count++];
    var->name = name_copy;
    var->slot_name = slot_name;
    var->scope = scope;
    return slot_name;
}

// Whether a reference at `ref` sees a declaration made in `scope`: only from
// inside that block. A routine's body is compiled where it is first called when
// that comes before its declaration, and an inline routine's body at every call
// site, so compile order alone would let a block's locals capture the body's
// references to real globals. A fragment with no parent chain back to the
// program cannot be placed; it is taken to belong where it is being compiled,
// unless it is a routine body.
static bool topLevelBlockScopeEncloses(AST* scope, AST* ref) {
    if (!ref) return true;
    bool in_routine = false;
    AST* root = ref;
    for (AST* cur = ref; cur; cur = cur->parent) {
        if (cur == scope) return true;
        if (cur->type == AST_FUNCTION_DECL || cur->type == AST_PROCEDURE_DECL) in_routine = true;
        root = cur;
    }
    return root->type != AST_PROGRAM && !in_routine;
}

// The global slot a reference to `name` at `ref` resolves to: that of the
// innermost enclosing block that declares it, otherwise the global `name`.
static const char* topLevelBlockSlotName(const char* name, AST* ref) {
    if (!name) return name;
    for (int i = top_level_block_var_count - 1; i >= 0; i--) {
        TopLevelBlockVar* var = &top_level_block_vars[i];
        if (strcasecmp(var->name, name) == 0 && topLevelBlockScopeEncloses(var->scope, ref)) {
            return var->slot_name;
        }
    }
    return name;
}

// Flag indicating we are compiling a global variable initializer. In that
// situation vtables have not yet been emitted, so NEW expressions should not
// attempt to resolve their class vtables immediately.
static PSCAL_THREAD_LOCAL bool compiling_global_var_init = false;
// Tracks nested NEW expressions when compiling a global initializer so that
// only the outermost object defers its vtable setup. Nested NEWs must initialize
// their vtable pointers immediately.
static PSCAL_THREAD_LOCAL int global_init_new_depth = 0;

static PSCAL_THREAD_LOCAL bool compiler_defined_myself_global = false;
static PSCAL_THREAD_LOCAL bool compiler_defined_recv_tmp_global = false;
static PSCAL_THREAD_LOCAL int compiler_myself_global_name_idx = -1;

typedef struct {
    int offset;
    int line;
} LabelPatch;

typedef struct {
    char* name;
    int declared_line;
    int defined_line;
    int bytecode_offset;
    LabelPatch* patches;
    int patch_count;
    int patch_capacity;
} LabelInfo;

typedef struct LabelTableState {
    LabelInfo* labels;
    int label_count;
    int label_capacity;
    struct LabelTableState* enclosing;
} LabelTableState;

static PSCAL_THREAD_LOCAL LabelTableState* current_label_table = NULL;

static void initLabelTable(LabelTableState* table);
static void finalizeLabelTable(LabelTableState* table, const char* context_name);
static void registerLabelDeclarations(AST* node);
static void declareLabel(Token* token);
static void defineLabel(Token* token, BytecodeChunk* chunk, int line);
static void compileGotoStatement(AST* node, BytecodeChunk* chunk, int line);

static int addStringConstant(BytecodeChunk* chunk, const char* str) {
    Value val = makeString(str);
    int index = addConstantToChunk(chunk, &val);
    freeValue(&val); // The temporary Value's contents are freed here.
    return index;
}

static int ensureBuiltinStringConstants(BytecodeChunk* chunk, const char* original_name, int* out_lower_index) {
    if (!original_name) {
        original_name = "";
    }

    int name_index = addStringConstant(chunk, original_name);
    int lower_index = getBuiltinLowercaseIndex(chunk, name_index);
    if (lower_index < 0) {
        char normalized_name[MAX_SYMBOL_LENGTH];
        strncpy(normalized_name, original_name, sizeof(normalized_name) - 1);
        normalized_name[sizeof(normalized_name) - 1] = '\0';
        toLowerString(normalized_name);
        lower_index = addStringConstant(chunk, normalized_name);
        setBuiltinLowercaseIndex(chunk, name_index, lower_index);
    }
    if (out_lower_index) {
        *out_lower_index = lower_index;
    }
    return name_index;
}

static int addIntConstant(BytecodeChunk* chunk, long long intValue) {
    // A literal outside INT32 range must widen to INT64 rather than
    // silently truncate -- makeInt() always tags TYPE_INT32, whose tagged
    // immediate is a real 32-bit budget (VM 2.0 Phase 4i checkpoint 3d
    // made this authoritative; previously a coexisting untruncated legacy
    // field masked the overflow).
    Value val = (intValue > INT32_MAX || intValue < INT32_MIN) ? makeInt64(intValue) : makeInt(intValue);
    int index = addConstantToChunk(chunk, &val);
    // No need to call freeValue for simple types, but it's harmless.
    return index;
}

static int addRealConstant(BytecodeChunk* chunk, double floatValue) {
    Value val = makeReal(floatValue);
    int index = addConstantToChunk(chunk, &val);
    // No need to call freeValue for simple types, but it's harmless.
    return index;
}

static int addNilConstant(BytecodeChunk* chunk) {
    Value val = makeNil();
    int index = addConstantToChunk(chunk, &val);
    // freeValue(&val) is not needed as TYPE_NIL holds no dynamic memory.
    return index;
}

static int addBooleanConstant(BytecodeChunk* chunk, bool boolValue) {
    Value val = makeBoolean(boolValue);
    int index = addConstantToChunk(chunk, &val);
    // No freeValue needed for simple boolean types.
    return index;
}

static int ensureMyselfGlobalNameIndex(BytecodeChunk* chunk) {
    if (compiler_myself_global_name_idx < 0) {
        compiler_myself_global_name_idx = addStringConstant(chunk, "myself");
    }
    return compiler_myself_global_name_idx;
}

static void emitBuiltinProcedureCall(BytecodeChunk* chunk, const char* name, uint8_t arg_count, int line) {
    if (!name) name = "";

    int name_index = ensureBuiltinStringConstants(chunk, name, NULL);
    int builtin_id = getBuiltinIDForCompiler(name);
    if (builtin_id < 0) {
        fprintf(stderr, "%s: Compiler Error: Unknown built-in procedure '%s'.\n", pscalLineName(line), pscalPlainName(name));
        compiler_had_error = true;

        writeBytecodeChunk(chunk, CALL_BUILTIN, line);
        emitShort(chunk, (uint16_t)name_index, line);
        writeBytecodeChunk(chunk, arg_count, line);
        return;
    }

    writeBytecodeChunk(chunk, CALL_BUILTIN_PROC, line);
    emitShort(chunk, (uint16_t)builtin_id, line);
    emitShort(chunk, (uint16_t)name_index, line);
    writeBytecodeChunk(chunk, arg_count, line);
}

static void compileLValue(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileRValue(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void pascalEmitAnsiIndexCheck(AST* node, BytecodeChunk* chunk, int line);
static int getLine(AST* node);

static void emitPascalCastBuiltin(BytecodeChunk* chunk, const char* name, int argc, int line);
/* Pascal's Move(Source, Dest, Count). A VM variable holds values, not bytes,
 * so the builtin copies whole elements and must know where each side's array
 * ends: pass each side as (variable or array by reference, start index or
 * nil) instead of an element's bare address. An argument a[i] or a[i, j]
 * passes a (or a[i]) and the last index, and s[i] of a string passes s and i;
 * anything else passes itself and nil. A program's own Move is compiled as any call. */
static bool compilePascalMoveSideArg(AST* arg, BytecodeChunk* chunk, int line) {
    {
        if (arg && arg->type == AST_ARRAY_ACCESS && arg->child_count >= 1 && arg->left &&
            (arg->left->var_type != TYPE_STRING || arg->child_count == 1)) {
            AST* base = arg->left;
            AST* partial = NULL;
            if (arg->child_count > 1) {
                partial = copyAST(arg);
                if (!partial) return false;
                AST* last = partial->children[partial->child_count - 1];
                partial->children[--partial->child_count] = NULL;
                freeAST(last);
                partial->parent = arg->parent;
                base = partial;
            }
            compileLValue(base, chunk, getLine(base));
            compileRValue(arg->children[arg->child_count - 1], chunk, line);
            if (partial) freeAST(partial);
        } else {
            compileLValue(arg, chunk, arg ? getLine(arg) : line);
            emitConstant(chunk, addNilConstant(chunk), line);
        }
    }
    return true;
}

/* How many of the arguments of one of the routines that work on a variable's bytes are such variables, the first ones;
 * 0 for any other name. *gives says whether it is a function. */
int pascalByteRoutineSides(const char* name, bool* gives) {
    static const struct { const char* name; int sides; bool gives; } routines[] = {
        {"move", 2, false}, {"fillchar", 1, false}, {"fillbyte", 1, false}, {"fillword", 1, false},
        {"filldword", 1, false}, {"fillqword", 1, false}, {"indexbyte", 1, true}, {"indexchar", 1, true},
        {"indexchar0", 1, true}, {"indexword", 1, true}, {"indexdword", 1, true}, {"indexqword", 1, true},
        {"comparebyte", 2, true}, {"comparechar", 2, true}, {"comparechar0", 2, true}, {"compareword", 2, true},
        {"comparedword", 2, true},
    };
    for (size_t i = 0; name && i < sizeof(routines) / sizeof(routines[0]); i++) {
        if (strcasecmp(name, routines[i].name) != 0) continue;
        if (gives) *gives = routines[i].gives;
        return routines[i].sides;
    }
    return 0;
}

/* Move, FillChar and their relatives: each side as compilePascalMoveSideArg passes it, then the other arguments. The
 * value of a function that is called as a statement is dropped. */
static bool compilePascalMoveCall(AST* node, BytecodeChunk* chunk, int line, bool want_value) {
    bool gives = false;
    if (!frontendIsPascal() || !node || node->left || !node->token || !node->token->value) {
        return false;
    }
    const char* name = node->token->value;
    int sides = pascalByteRoutineSides(name, &gives);
    if (sides == 0 || node->child_count != 3 || (want_value && !gives) || lookupProcedure(name)) return false;
    for (int k = 0; k < sides; k++) {
        if (!compilePascalMoveSideArg(node->children[k], chunk, line)) return false;
    }
    for (int k = sides; k < 3; k++) compileRValue(node->children[k], chunk, line);
    if (gives) {
        emitPascalCastBuiltin(chunk, name, 3 + sides, line);
        if (!want_value) writeBytecodeChunk(chunk, POP, line);
    } else {
        emitBuiltinProcedureCall(chunk, name, (uint8_t)(3 + sides), line);
    }
    return true;
}

/* Rea's string methods s.insert(pos, t) and s.remove(pos, n) change s in
 * place: s = strinsert(s, pos, t) or s = strdelete(s, pos, n), with s's
 * address taken once. The parser gives a method call the receiver as `left`
 * and as the first argument. Returns the builtin's name for such a call. */
static const char* reaStringMethodBuiltin(AST* node) {
    if (!frontendIsRea() || !node || node->type != AST_PROCEDURE_CALL || !node->left ||
        !node->token || !node->token->value) {
        return NULL;
    }
    VarType t = node->left->var_type;
    if (t != TYPE_STRING && t != TYPE_UNICODE_STRING) return NULL;
    if (strcasecmp(node->token->value, "insert") == 0) return "strinsert";
    if (strcasecmp(node->token->value, "remove") == 0) return "strdelete";
    return NULL;
}

static bool compileReaStringMethodCall(AST* node, BytecodeChunk* chunk, int line) {
    const char* builtin = reaStringMethodBuiltin(node);
    if (!builtin) return false;
    const char* method = node->token->value;
    if (node->child_count != 3) {
        fprintf(stderr, "%s: Compiler error: '%s' takes two arguments: %s.\n", pscalLineName(line), method,
                strcmp(builtin, "strinsert") == 0 ? "a position and the text to insert"
                                                  : "a position and a count");
        compiler_had_error = true;
        return true;
    }
    AST* recv = node->left;
    if (recv->type != AST_VARIABLE && recv->type != AST_FIELD_ACCESS &&
        recv->type != AST_ARRAY_ACCESS && recv->type != AST_DEREFERENCE) {
        fprintf(stderr,
                "%s: Compiler error: '%s' changes a string variable; use %s() for a new string.\n",
                pscalLineName(line), method, builtin);
        compiler_had_error = true;
        return true;
    }
    compileLValue(recv, chunk, getLine(recv));
    writeBytecodeChunk(chunk, DUP, line);
    writeBytecodeChunk(chunk, GET_INDIRECT, line);
    compileRValue(node->children[1], chunk, line);
    compileRValue(node->children[2], chunk, line);
    int nameIndex = ensureBuiltinStringConstants(chunk, builtin, NULL);
    writeBytecodeChunk(chunk, CALL_BUILTIN, line);
    emitShort(chunk, (uint16_t)nameIndex, line);
    writeBytecodeChunk(chunk, 3, line);
    writeBytecodeChunk(chunk, SET_INDIRECT, line);
    return true;
}

static void ensureMyselfGlobalDefined(BytecodeChunk* chunk, int line) {
    if (compiler_defined_myself_global) return;
    int myself_idx = ensureMyselfGlobalNameIndex(chunk);
    emitConstant(chunk, addNilConstant(chunk), line);
    emitGlobalNameIdx(chunk, DEFINE_GLOBAL_SLOT, DEFINE_GLOBAL_SLOT, myself_idx, line);
    // Declare the implicit "myself" variable as a generic pointer with a
    // placeholder type name.  The VM's DEFINE_GLOBAL_SLOT handler expects every
    // global definition to include the declared VarType and an associated
    // type-name constant index.  Previously we omitted these operands, which
    // caused the VM to misinterpret the bytecode stream for the first
    // statement following the implicit declaration (often a WRITELN), leading
    // to stack underflows at runtime.
    writeBytecodeChunk(chunk, (uint8_t)TYPE_POINTER, line);
    int pointer_type_name_idx = addStringConstant(chunk, "");
    emitConstantIndex16(chunk, pointer_type_name_idx, line);
    compiler_defined_myself_global = true;
}

/* Pascal: `myself` is a global the caller sets to the receiver, so a call to
 * another record's method left it pointing there, and the caller's later
 * `myself^.f` read the wrong record ("Field 'v' not found"). Inside a routine
 * the caller's value is kept in a scratch local over the call. */
static int beginMyselfSave(BytecodeChunk* chunk, int line) {
    if (!frontendIsPascal() || !current_function_compiler) return -1;
    int slot = current_function_compiler->local_count;
    addLocal(current_function_compiler, "__myself_save", line, false);
    if (current_function_compiler->local_count <= slot) return -1;
    int myself_idx = ensureMyselfGlobalNameIndex(chunk);
    noteLocalSlotUse(current_function_compiler, slot);
    emitLocalOp(chunk, RESET_LOCAL, slot, line);
    emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT, myself_idx, line);
    noteLocalSlotUse(current_function_compiler, slot);
    emitLocalOp(chunk, SET_LOCAL, slot, line);
    return slot;
}

static void endMyselfSave(BytecodeChunk* chunk, int slot, int line) {
    if (slot < 0 || !current_function_compiler) return;
    int myself_idx = ensureMyselfGlobalNameIndex(chunk);
    noteLocalSlotUse(current_function_compiler, slot);
    emitLocalOp(chunk, GET_LOCAL, slot, line);
    emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, myself_idx, line);
}

/* Whether the program calls a method on a record a call returns
 * (`Mk(5).Total`): a record-typed call that is another call's receiver. */
static bool astHasRecordCallReceiver(AST* n) {
    if (!n || astNoRoomFor(n)) return false;
    if (n->type == AST_PROCEDURE_CALL) {
        AST* r = n->left ? n->left : (n->child_count > 0 ? n->children[0] : NULL);
        if (r && r->type == AST_PROCEDURE_CALL && r->var_type == TYPE_RECORD) return true;
    }
    if (astHasRecordCallReceiver(astOwnLeft(n)) || astHasRecordCallReceiver(n->right) ||
        astHasRecordCallReceiver(n->extra)) return true;
    for (int i = 0; i < n->child_count; i++) {
        if (astHasRecordCallReceiver(n->children[i])) return true;
    }
    return false;
}

static void ensureRecvTmpGlobalDefined(BytecodeChunk* chunk, AST* root, int line) {
    /* The main program's scratch for a record a call returns when it is a
     * method's receiver (see compileLValue); only programs that need it get
     * it, so other programs' bytecode is unchanged. */
    if (compiler_defined_recv_tmp_global || !frontendIsPascal()) return;
    if (!astHasRecordCallReceiver(root)) return;
    int nameIdx = addStringConstant(chunk, "__recv_tmp");
    emitConstant(chunk, addNilConstant(chunk), line);
    emitGlobalNameIdx(chunk, DEFINE_GLOBAL_SLOT, DEFINE_GLOBAL_SLOT, nameIdx, line);
    writeBytecodeChunk(chunk, (uint8_t)TYPE_RECORD, line);
    emitConstantIndex16(chunk, addStringConstant(chunk, ""), line);
    compiler_defined_recv_tmp_global = true;
}

// Determine if a variable declaration node resides in the true global scope.
// Walks up the AST parent chain and reports "global" only if no enclosing
// function or procedure is encountered before reaching the program root.
static bool isGlobalScopeNode(AST* node) {
    AST* p = node;
    while (p) {
        if (p->type == AST_FUNCTION_DECL || p->type == AST_PROCEDURE_DECL) {
            return false; // inside routine -> not global
        }
        if (p->type == AST_PROGRAM) {
            return true; // reached program root with no routine -> global
        }
        p = p->parent;
    }
    // If we couldn't find a program node, err on the side of "local"
    // to avoid misclassifying routine locals as globals.
    return false;

}

static LabelInfo* findLabelInfo(LabelTableState* table, const char* name) {
    if (!table || !name) return NULL;
    for (int i = 0; i < table->label_count; i++) {
        LabelInfo* info = &table->labels[i];
        if (info->name && strcasecmp(info->name, name) == 0) {
            return info;
        }
    }
    return NULL;
}

static bool ensureLabelTableCapacity(LabelTableState* table, int needed) {
    if (!table) return false;
    if (needed <= table->label_capacity) return true;

    int new_capacity = table->label_capacity < 8 ? 8 : table->label_capacity * 2;
    while (new_capacity < needed) {
        if (new_capacity > INT_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }

    LabelInfo* resized = realloc(table->labels, (size_t)new_capacity * sizeof(LabelInfo));
    if (!resized) {
        fprintf(stderr, "Compiler error: Out of memory expanding label table.\n");
        compiler_had_error = true;
        return false;
    }

    for (int i = table->label_capacity; i < new_capacity; i++) {
        resized[i].name = NULL;
        resized[i].declared_line = -1;
        resized[i].defined_line = -1;
        resized[i].bytecode_offset = -1;
        resized[i].patches = NULL;
        resized[i].patch_count = 0;
        resized[i].patch_capacity = 0;
    }

    table->labels = resized;
    table->label_capacity = new_capacity;
    return true;
}

static bool ensurePatchCapacity(LabelInfo* info, int needed) {
    if (!info) return false;
    if (needed <= info->patch_capacity) return true;

    int new_capacity = info->patch_capacity < 4 ? 4 : info->patch_capacity * 2;
    while (new_capacity < needed) {
        if (new_capacity > INT_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }

    LabelPatch* resized = realloc(info->patches, (size_t)new_capacity * sizeof(LabelPatch));
    if (!resized) {
        fprintf(stderr, "Compiler error: Out of memory expanding goto patch list.\n");
        compiler_had_error = true;
        return false;
    }

    info->patches = resized;
    info->patch_capacity = new_capacity;
    return true;
}

static void initLabelTable(LabelTableState* table) {
    if (!table) return;
    table->labels = NULL;
    table->label_count = 0;
    table->label_capacity = 0;
    table->enclosing = current_label_table;
    current_label_table = table;
}

static void finalizeLabelTable(LabelTableState* table, const char* context_name) {
    if (!table) return;
    const char* ctx = context_name ? context_name : "this routine";

    for (int i = 0; i < table->label_count; i++) {
        LabelInfo* info = &table->labels[i];
        if (info->name && info->bytecode_offset < 0) {
            fprintf(stderr,
                    "Compiler Error: label '%s' declared on line %d in %s was never defined.\n",
                    pscalPlainName(info->name),
                    pscalPlainLine(info->declared_line),
                    ctx);
            compiler_had_error = true;
        }
        if (info->patch_count > 0 && info->bytecode_offset < 0) {
            int report_line = info->patches[0].line > 0 ? info->patches[0].line : info->declared_line;
            fprintf(stderr,
                    "%s: Compiler Error: goto target '%s' is not defined in %s.\n",
                    pscalLineName(report_line),
                    pscalPlainName(info->name ? info->name : "label"),
                    ctx);
            compiler_had_error = true;
        }
        if (info->patches) {
            free(info->patches);
        }
        if (info->name) {
            free(info->name);
        }
    }

    free(table->labels);
    table->labels = NULL;
    table->label_count = 0;
    table->label_capacity = 0;
    current_label_table = table->enclosing;
    table->enclosing = NULL;
}

static void declareLabel(Token* token) {
    if (!current_label_table || !token || !token->value) return;

    LabelInfo* existing = findLabelInfo(current_label_table, token->value);
    if (existing) {
        fprintf(stderr,
                "%s: Compiler Error: label '%s' is declared more than once (first declared at line %d).\n",
                pscalLineName(token->line),
                pscalPlainName(existing->name ? existing->name : token->value),
                pscalPlainLine(existing->declared_line));
        compiler_had_error = true;
        return;
    }

    if (!ensureLabelTableCapacity(current_label_table, current_label_table->label_count + 1)) {
        return;
    }

    LabelInfo* info = &current_label_table->labels[current_label_table->label_count++];
    info->name = strdup(token->value);
    if (!info->name) {
        fprintf(stderr, "Compiler error: Out of memory storing label name.\n");
        compiler_had_error = true;
        current_label_table->label_count--;
        return;
    }
    info->declared_line = token->line;
    info->defined_line = -1;
    info->bytecode_offset = -1;
    info->patches = NULL;
    info->patch_count = 0;
    info->patch_capacity = 0;
}

static void registerLabelDeclarations(AST* node) {
    if (!current_label_table || !node || astNoRoomFor(node)) return;
    if (node->type == AST_LABEL_DECL) {
        if (node->token) {
            declareLabel(node->token);
        }
        return;
    }
    if (node->type == AST_PROCEDURE_DECL || node->type == AST_FUNCTION_DECL) {
        return;
    }
    if (node->children) {
        for (int i = 0; i < node->child_count; i++) {
            registerLabelDeclarations(node->children[i]);
        }
    }
}

static void defineLabel(Token* token, BytecodeChunk* chunk, int line) {
    if (!current_label_table || !token || !token->value) return;

    int report_line = token->line > 0 ? token->line : line;
    LabelInfo* info = findLabelInfo(current_label_table, token->value);
    if (!info) {
        fprintf(stderr,
                "%s: Compiler Error: label '%s' is not declared in this routine.\n",
                pscalLineName(report_line),
                pscalPlainName(token->value));
        compiler_had_error = true;
        return;
    }
    if (info->bytecode_offset >= 0) {
        fprintf(stderr,
                "%s: Compiler Error: label '%s' is defined more than once (previous definition at line %d).\n",
                pscalLineName(report_line),
                pscalPlainName(token->value),
                pscalPlainLine(info->defined_line));
        compiler_had_error = true;
        return;
    }

    info->bytecode_offset = chunk->count;
    info->defined_line = report_line;

    for (int i = 0; i < info->patch_count; i++) {
        int operand_index = info->patches[i].offset;
        int distance = info->bytecode_offset - (operand_index + 4);
        patchInt32(chunk, operand_index, (uint32_t)distance);
    }
    if (info->patches) {
        free(info->patches);
        info->patches = NULL;
    }
    info->patch_count = 0;
    info->patch_capacity = 0;
}

static void compileGotoStatement(AST* node, BytecodeChunk* chunk, int line) {
    if (!node || !node->token || !node->token->value) return;
    if (!current_label_table) {
        fprintf(stderr,
                "%s: Compiler Error: goto statements are not permitted in this context.\n",
                pscalLineName(line));
        compiler_had_error = true;
        return;
    }

    LabelInfo* info = findLabelInfo(current_label_table, node->token->value);
    int report_line = node->token->line > 0 ? node->token->line : line;
    if (!info) {
        /* A label of an enclosing routine: Free Pascal's non-local goto,
         * which unwinds every call in between. */
        bool enclosing = false;
        int routines = 0;
        for (AST* up = node->parent; up && !enclosing; up = up->parent) {
            if (up->type != AST_PROCEDURE_DECL && up->type != AST_FUNCTION_DECL) continue;
            if (routines++ == 0) continue;
            AST* body = up->type == AST_PROCEDURE_DECL ? up->right : up->extra;
            AST* decls = (body && body->type == AST_BLOCK && body->child_count > 0) ? body->children[0] : NULL;
            for (int i = 0; decls && i < decls->child_count && !enclosing; i++) {
                AST* d = decls->children[i];
                if (d && d->type == AST_LABEL_DECL && d->token && d->token->value &&
                    strcasecmp(d->token->value, node->token->value) == 0) enclosing = true;
                for (int j = 0; d && d->type == AST_COMPOUND && j < d->child_count && !enclosing; j++) {
                    AST* l = d->children[j];
                    if (l && l->type == AST_LABEL_DECL && l->token && l->token->value &&
                        strcasecmp(l->token->value, node->token->value) == 0) enclosing = true;
                }
            }
        }
        if (enclosing) {
            fprintf(stderr,
                    "%s: Compiler Error: goto %s leaves this routine for a label of an enclosing one "
                    "(a non-local goto), which PSCAL does not support; raise an exception or return "
                    "a flag to unwind instead.\n",
                    pscalLineName(report_line), pscalPlainName(node->token->value));
            compiler_had_error = true;
            return;
        }
        fprintf(stderr,
                "%s: Compiler Error: goto target '%s' is not declared in this routine.\n",
                pscalLineName(report_line),
                pscalPlainName(node->token->value));
        compiler_had_error = true;
        return;
    }

    writeBytecodeChunk(chunk, JUMP, line);
    int operand_index = chunk->count;
    emitInt32(chunk, 0xFFFFFFFF, line);

    if (info->bytecode_offset >= 0) {
        int distance = info->bytecode_offset - (operand_index + 4);
        patchInt32(chunk, operand_index, (uint32_t)distance);
    } else {
        if (!ensurePatchCapacity(info, info->patch_count + 1)) {
            return;
        }
        info->patches[info->patch_count].offset = operand_index;
        info->patches[info->patch_count].line = report_line;
        info->patch_count++;
    }
}

typedef struct {
    char* class_name;
    int method_count;
    int capacity;
    int* addrs;
    bool merged;
    bool has_unresolved;
} VTableInfo;

/* Ensure the global procedure table exists; callers often run after the shell
 * has swapped out Pascal state, leaving the table NULL. */
static bool ensureProcedureTableInitialized(void) {
    if (!procedure_table) {
        procedure_table = createHashTable();
    }
    if (!procedure_table) {
        return false;
    }
    if (!current_procedure_table) {
        current_procedure_table = procedure_table;
    }
    return true;
}

static int findVTableIndex(VTableInfo* tables, int table_count, const char* name) {
    for (int i = 0; i < table_count; i++) {
        if (strcmp(tables[i].class_name, name) == 0) return i;
    }
    return -1;
}

static bool mergeParentTable(VTableInfo* tables, int table_count, VTableInfo* vt) {
    if (!vt || vt->merged || astNoRoomFor(NULL)) return true;
    AST* cls = lookupType(vt->class_name);
    const char* parent_name = NULL;
    if (cls && cls->extra && cls->extra->token) parent_name = cls->extra->token->value;
    if (parent_name) {
        int pidx = findVTableIndex(tables, table_count, parent_name);
        if (pidx != -1) {
            if (!mergeParentTable(tables, table_count, &tables[pidx])) {
                return false;
            }
            VTableInfo* parent = &tables[pidx];
            if (vt->capacity < parent->method_count) {
                int newcap = parent->method_count;
                int* resized = (int*)realloc(vt->addrs, sizeof(int) * newcap);
                if (!resized) {
                    fprintf(stderr, "Compiler error: Out of memory expanding merged vtable entries.\n");
                    compiler_had_error = true;
                    return false;
                }
                vt->addrs = resized;
                for (int j = vt->capacity; j < newcap; j++) vt->addrs[j] = NO_VTABLE_ENTRY;
                vt->capacity = newcap;
            }
            for (int j = 0; j < parent->method_count; j++) {
                if (vt->addrs[j] == NO_VTABLE_ENTRY) vt->addrs[j] = parent->addrs[j];
            }
            if (parent->method_count > vt->method_count) vt->method_count = parent->method_count;
            if (parent->has_unresolved) {
                vt->has_unresolved = true;
            }
        }
    }
    vt->merged = true;
    return true;
}

/* ONLY_CLASS, when set, limits the tables to that class. A type declared
 * inside a function emits its own table there; it emitted every class's, and
 * marked them all as emitted, so a type with methods declared at the top was
 * defined only when that function ran: `new UF { ... }` above the call stopped
 * with "Global 'uf_vtable' not found in symbol table". */
static void emitVTablesFor(BytecodeChunk* chunk, const char* only_class);
static void emitVTables(BytecodeChunk* chunk) {
    emitVTablesFor(chunk, NULL);
}

static void emitVTablesFor(BytecodeChunk* chunk, const char* only_class) {
    if (!ensureProcedureTableInitialized()) {
        return;
    }
    ensureVTableTrackerForChunk(chunk);
    VTableInfo* tables = NULL;
    int table_count = 0;
    for (int b = 0; b < HASHTABLE_SIZE; b++) {
        Symbol* sym = procedure_table->buckets[b];
        while (sym) {
            Symbol* base = sym->is_alias ? sym->real_symbol : sym;
            if (base && base->type_def && base->type_def->is_virtual && sym->name) {
                const char* dot = strchr(sym->name, '.');
                /* A module registers a copy of each of its methods under its own name
                 * ("stack.stack.push" beside "stack.push"), and the copy is never compiled.
                 * In `mod stack { type Stack { ... } }` the copies counted as methods of the
                 * class `stack`, so its table had holes and was not written: the first
                 * `new Stack` stopped with "Global 'stack_vtable' not found". The same
                 * goes for Rea's `module Stack { class Stack { ... } }`. */
                if (dot && (frontendIsAether() || frontendIsRea()) && strchr(dot + 1, '.')) {
                    sym = sym->next;
                    continue;
                }
                if (dot) {
                    size_t cls_len = (size_t)(dot - sym->name);
                    char cls[256];
                    if (cls_len < sizeof(cls)) {
                        memcpy(cls, sym->name, cls_len);
                        cls[cls_len] = '\0';
                        if (only_class && strcasecmp(cls, only_class) != 0) {
                            sym = sym->next;
                            continue;
                        }
                        int idx = -1;
                        for (int i = 0; i < table_count; i++) {
                            if (strcmp(tables[i].class_name, cls) == 0) { idx = i; break; }
                        }
                        if (idx == -1) {
                            VTableInfo* resized_tables =
                                (VTableInfo*)realloc(tables, sizeof(VTableInfo) * (table_count + 1));
                            if (!resized_tables) {
                                fprintf(stderr, "Compiler error: Out of memory growing vtable table list.\n");
                                compiler_had_error = true;
                                goto oom_cleanup;
                            }
                            tables = resized_tables;
                            idx = table_count++;
                            tables[idx].method_count = 0;
                            tables[idx].capacity = 0;
                            tables[idx].addrs = NULL;
                            tables[idx].merged = false;
                            tables[idx].has_unresolved = false;
                            tables[idx].class_name = strdup(cls);
                            if (!tables[idx].class_name) {
                                fprintf(stderr, "Compiler error: Out of memory storing vtable class name.\n");
                                compiler_had_error = true;
                                goto oom_cleanup;
                            }
                        }
                        int mindex = base->type_def->i_val;
                        if (mindex < 0) {
                            tables[idx].has_unresolved = true;
                            sym = sym->next;
                            continue;
                        }
                        if (mindex >= tables[idx].capacity) {
                            int newcap = mindex + 1;
                            int* resized_addrs =
                                (int*)realloc(tables[idx].addrs, sizeof(int) * newcap);
                            if (!resized_addrs) {
                                fprintf(stderr, "Compiler error: Out of memory growing vtable method slots.\n");
                                compiler_had_error = true;
                                goto oom_cleanup;
                            }
                            tables[idx].addrs = resized_addrs;
                            for (int j = tables[idx].capacity; j < newcap; j++) tables[idx].addrs[j] = NO_VTABLE_ENTRY;
                            tables[idx].capacity = newcap;
                        }
                        tables[idx].addrs[mindex] = base->bytecode_address;
                        if (base->bytecode_address <= 0) {
                            tables[idx].has_unresolved = true;
                        }
                        if (mindex + 1 > tables[idx].method_count) tables[idx].method_count = mindex + 1;
                    }
                }
            }
            sym = sym->next;
        }
    }

    for (int i = 0; i < table_count; i++) {
        if (!mergeParentTable(tables, table_count, &tables[i])) {
            goto oom_cleanup;
        }
    }

    for (int i = 0; i < table_count; i++) {
        VTableInfo* vt = &tables[i];
        if (vt->method_count == 0) {
            free(vt->class_name);
            free(vt->addrs);
            continue;
        }
        if (vt->has_unresolved) {
            free(vt->class_name);
            free(vt->addrs);
            continue;
        }
        if (vtableTrackerHasClass(vt->class_name)) {
            free(vt->class_name);
            free(vt->addrs);
            continue;
        }
        int lb = 0;
        int ub = vt->method_count - 1;
        Value arr = makeArrayND(1, &lb, &ub, TYPE_INT32, NULL);
        for (int j = 0; j < vt->method_count; j++) {
            int addr = vt->addrs[j];
            AS_ARRAY(arr)[j] = makeInt(addr == NO_VTABLE_ENTRY ? 0 : addr);
        }
        int cidx = addConstantToChunk(chunk, &arr);
        for (int j = 0; j < vt->method_count; j++) {
            int addr = vt->addrs[j];
            if (addr != NO_VTABLE_ENTRY) {
                recordArrayAddressConstant(cidx, j, addr);
            }
        }
        freeValue(&arr);
        emitConstant(chunk, cidx, 0);
        char gname[512];
        snprintf(gname, sizeof(gname), "%s_vtable", vt->class_name);
        int nameIdx = addStringConstant(chunk, gname);
        emitDefineGlobal(chunk, nameIdx, 0);
        writeBytecodeChunk(chunk, (uint8_t)TYPE_ARRAY, 0); // variable type
        writeBytecodeChunk(chunk, 1, 0);                   // dimension count
        int lbIdx = addIntConstant(chunk, lb);
        int ubIdx = addIntConstant(chunk, ub);
        emitConstantIndex16(chunk, lbIdx, 0);              // lower bound
        emitConstantIndex16(chunk, ubIdx, 0);              // upper bound
        writeBytecodeChunk(chunk, (uint8_t)TYPE_INT32, 0); // element type
        int elemNameIdx = addStringConstant(chunk, "integer");
        emitConstantIndex16(chunk, elemNameIdx, 0);
        emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, nameIdx, 0);
        vtableTrackerRecordClass(vt->class_name);
        free(vt->class_name);
        free(vt->addrs);
    }
    free(tables);
    return;

oom_cleanup:
    for (int i = 0; i < table_count; i++) {
        free(tables[i].class_name);
        free(tables[i].addrs);
    }
    free(tables);
}

static void syncVirtualMethodSymbolToGlobalTable(Symbol* source) {
    if (!source || !source->name || !procedure_table) {
        return;
    }

    Symbol* resolved = resolveSymbolAlias(source);
    if (!resolved || !resolved->name || !resolved->type_def) {
        return;
    }

    if (!resolved->type_def->is_virtual || strchr(resolved->name, '.') == NULL) {
        return;
    }

    Symbol* target = hashTableLookup(procedure_table, resolved->name);
    if (target && target->is_alias && target->real_symbol) {
        target = target->real_symbol;
    }

    if (target == resolved) {
        return;
    }

    if (!target) {
        target = (Symbol*)calloc(1, sizeof(Symbol));
        if (!target) {
            fprintf(stderr, "Compiler error: Out of memory mirroring virtual method '%s'.\n",
                    resolved->name);
            compiler_had_error = true;
            return;
        }
        target->name = strdup(resolved->name);
        if (!target->name) {
            fprintf(stderr, "Compiler error: Out of memory storing virtual method name '%s'.\n",
                    resolved->name);
            free(target);
            compiler_had_error = true;
            return;
        }
        hashTableInsert(procedure_table, target);
    }

    target->type = resolved->type;
    target->is_defined = resolved->is_defined;
    target->is_body_compiled = resolved->is_body_compiled;
    target->bytecode_address = resolved->bytecode_address;
    target->arity = resolved->arity;
    target->locals_count = resolved->locals_count;
    target->slot_index = resolved->slot_index;
    target->enclosing = resolved->enclosing;
    target->upvalue_count = resolved->upvalue_count;
    target->is_const = resolved->is_const;
    target->is_inline = resolved->is_inline;
    target->closure_captures = resolved->closure_captures;
    target->closure_escapes = resolved->closure_escapes;
    target->is_local_var = false;
    target->is_alias = false;
    target->real_symbol = NULL;
    memcpy(target->upvalues, resolved->upvalues, sizeof(resolved->upvalues));

    if (target->type_def) {
        freeAST(target->type_def);
        target->type_def = NULL;
    }
    target->type_def = copyAST(resolved->type_def);
    if (resolved->type_def && !target->type_def) {
        fprintf(stderr, "Compiler error: Out of memory copying virtual method AST for '%s'.\n",
                resolved->name);
        compiler_had_error = true;
    }
}

static int getLine(AST* node);
static void compileRValue(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileLValue(AST* node, BytecodeChunk* chunk, int current_line_approx);

static bool emitClosureLiteral(Symbol *psym, BytecodeChunk *chunk, int line) {
    if (!psym) {
        return false;
    }

    captureForLiteralCallees(psym);
    int capture_count = psym->upvalue_count;
    if (capture_count > 0 && !current_function_compiler) {
        fprintf(stderr, "%s: Compiler error: capturing closure cannot escape global scope.\n", pscalLineName(line));
        compiler_had_error = true;
        return false;
    }

    // Taken below the routine's enclosing routine (in a sibling, or in a
    // routine nested in one), the literal reaches the enclosing routine's
    // variables through the current routine's upvalues: its own locals are
    // not the ones the descriptors name.
    Symbol* path[NESTED_CAPTURE_PATH_MAX];
    int depth = 0;
    if (capture_count > 0 && psym->enclosing && current_function_compiler->function_symbol &&
        !inline_routine_active) {
        depth = lexicalPathTo(current_function_compiler->function_symbol, psym->enclosing, path);
        if (depth < 0) {
            depth = 0;
        }
    }
    appendCaptureSymbol(&fixed_capture_lists, &fixed_capture_list_count, &fixed_capture_list_capacity, psym);

    for (int i = 0; i < capture_count; i++) {
        uint16_t slot_index = psym->upvalues[i].index;
        bool isLocal = psym->upvalues[i].isLocal;
        bool source_is_ref = psym->upvalues[i].source_is_ref;

        if (depth > 0) {
            int via = captureThroughPath(path, depth, isLocal, slot_index, source_is_ref);
            if (via < 0) {
                fprintf(stderr, "%s: Compiler error: a routine here uses more than %d variables of the routines around it.\n",
                        pscalLineName(line), MAX_UPVALUES);
                compiler_had_error = true;
                return false;
            }
            writeBytecodeChunk(chunk, GET_UPVALUE_ADDRESS, line);
            writeBytecodeChunk(chunk, (uint8_t)via, line);
        } else if (isLocal && psym->upvalues[i].is_ref) {
            // A boxed local: its slot holds the cell's address, which the
            // closure binds to (vmFindCaptureCell).
            emitLocalOp(chunk, GET_LOCAL, slot_index, line);
        } else if (isLocal) {
            // The slot itself, also for a VAR parameter: the routine's code
            // reads such an upvalue as the slot holding the reference, as a
            // direct call binds it.
            emitLocalOp(chunk, GET_LOCAL_ADDRESS, slot_index, line);
        } else {
            writeBytecodeChunk(chunk, GET_UPVALUE_ADDRESS, line);
            writeBytecodeChunk(chunk, slot_index, line);
        }
    }

    int countConst = addIntConstant(chunk, capture_count);
    emitConstant(chunk, countConst, line);

    int addrConst = addAddressConstant(chunk);
    recordAddressConstant(addrConst, psym->bytecode_address);
    emitConstantNoImmediate(chunk, addrConst, line);

    writeBytecodeChunk(chunk, CALL_HOST, line);
    writeBytecodeChunk(chunk, (uint8_t)HOST_FN_CREATE_CLOSURE, line);
    return true;
}

// A function with no parameters whose result is a procedure value: its bare
// name in a procedure-variable context is a call, not a reference.
static bool pascalRoutineReturnsProcValue(Symbol *psym) {
    /* An anonymous routine literal is always the routine itself, also one
     * that returns a procedure value (`Result := function: TStep ...`). */
    if (psym && psym->name && strncasecmp(psym->name, "__anon_", 7) == 0) {
        return false;
    }
    AST *fdecl = psym ? psym->type_def : NULL;
    if (!fdecl || fdecl->type != AST_FUNCTION_DECL) {
        return false;
    }
    for (int pi = 0; pi < fdecl->child_count; pi++) {
        if (fdecl->children[pi] && fdecl->children[pi]->type == AST_VAR_DECL) {
            return false;
        }
    }
    AST *fres = fdecl->right;
    if (fres && fres->type == AST_TYPE_REFERENCE && fres->right) {
        fres = fres->right;
    }
    return fres && fres->type == AST_PROC_PTR_TYPE;
}

static bool procedureSymbolNeedsClosureLiteral(Symbol *psym) {
    if (!psym) {
        return false;
    }
    return psym->closure_captures || psym->closure_escapes || psym->upvalue_count > 0;
}

static bool emitProcedureReferenceLiteral(Symbol *psym, BytecodeChunk *chunk, int line, AST *context_node) {
    if (!psym || !chunk) {
        return false;
    }

    if (procedureSymbolNeedsClosureLiteral(psym)) {
        if (context_node && closureLiteralEscapesCurrentRoutine(context_node)) {
            markClosureLiteralEscapes(psym);
        }
        return emitClosureLiteral(psym, chunk, line);
    }

    int addrConst = addAddressConstant(chunk);
    recordNamedAddressConstant(addrConst, psym->bytecode_address, psym->name, psym);
    emitConstantNoImmediate(chunk, addrConst, line);
    return true;
}

static bool closureLiteralEscapesCurrentRoutine(AST *expr_node) {
    if (!expr_node || !expr_node->parent || expr_node->parent->type != AST_ASSIGN ||
        !expr_node->parent->left) {
        return false;
    }

    AST *lhs = expr_node->parent->left;
    if (!current_function_compiler || !lhs || lhs->type != AST_VARIABLE ||
        !lhs->token || !lhs->token->value) {
        return true;
    }

    const char *lhs_name = lhs->token->value;
    if (isCurrentFunctionResultIdentifier(current_function_compiler, lhs_name)) {
        return true;
    }

    return resolveLocal(current_function_compiler, lhs_name) == -1;
}

static void markClosureLiteralEscapes(Symbol *psym) {
    if (!psym) return;
    psym->closure_escapes = true;
    if (psym->is_alias && psym->real_symbol) {
        psym->real_symbol->closure_escapes = true;
    }
}

static void queueDeferredGlobalInitializer(AST* var_decl) {
    if (!var_decl) return;
    nameIndexCut(&deferred_global_initializer_index, deferred_global_initializer_count);
    for (int i = nameIndexNewest(&deferred_global_initializer_index, (const char*)&var_decl, sizeof(var_decl)); i >= 0;
         i = nameIndexOlder(&deferred_global_initializer_index, i)) {
        if (deferred_global_initializers[i] == var_decl) {
            return;
        }
    }
    if (deferred_global_initializer_count == deferred_global_initializer_capacity) {
        int new_cap = deferred_global_initializer_capacity == 0 ? 4
                                                                  : deferred_global_initializer_capacity * 2;
        AST** resized = realloc(deferred_global_initializers, sizeof(AST*) * new_cap);
        if (!resized) {
            fprintf(stderr, "Compiler error: Out of memory deferring global initializers.\n");
            compiler_had_error = true;
            return;
        }
        deferred_global_initializers = resized;
        deferred_global_initializer_capacity = new_cap;
    }
    if (!nameIndexAdd(&deferred_global_initializer_index, (const char*)&var_decl, sizeof(var_decl))) EXIT_FAILURE_HANDLER();
    deferred_global_initializers[deferred_global_initializer_count++] = var_decl;
}

static bool arrayLiteralRequiresRuntimeInit(AST* arrayLiteral);
static void emitGlobalArrayLiteralRuntime(AST* arrayLiteral, int name_idx, BytecodeChunk* chunk,
                                          int line);
static void fillGlobalArray(AST* arrayLiteral, Value array, int name_idx, BytecodeChunk* chunk, int line);

/* Pascal typed array constants and initialised arrays, built from their
 * initializer at compile time: `((1, 2, 3), (4, 5, 6))` against the declared
 * array type, dynamic (`array of array of Real`) or static
 * (`array[0..1, 0..2]`, `array[0..1] of array[0..2]`), nested to any depth,
 * each leaf converted to the element type as fpc does (1 is 1.0 in an array
 * of Real). An element that is not a list where a row is due is a row of one,
 * `((1), (2, 3))`, since `(1)` parses as a parenthesised expression. False,
 * with an error printed, when an element is not a constant or a row's length
 * does not fit a static dimension. */
static bool buildPascalArrayLiteral(AST* arrayType, AST* literal, int line, Value* out);
static void pascalElementTakesString(Value* value, AST* type);
static bool pascalValueIsOfType(const char* what, const Value* value, AST* type, int line);
static const char* pascalEnumBaseName(AST* t);

static bool pascalArrayLeafValue(AST* elemType, AST* leaf, int line, Value* out) {
    AST* et = resolveTypeAlias(elemType);
    if (et && et->type == AST_ARRAY_TYPE && et->var_type != TYPE_SET) {
        return buildPascalArrayLiteral(et, leaf, line, out);
    }
    Value ev = evaluateCompileTimeValue(leaf);
    if (VALUE_TYPE(ev) == TYPE_VOID || VALUE_TYPE(ev) == TYPE_UNKNOWN) {
        freeValue(&ev);
        fprintf(stderr, "%s: Compiler error: an array constant's element must be a constant.\n", pscalLineName(line));
        compiler_had_error = true;
        return false;
    }
    if (!pascalValueIsOfType("an element of the array", &ev, elemType, line)) {
        freeValue(&ev);
        return false;
    }
    pascalElementTakesString(&ev, elemType);
    VarType target = et ? et->var_type : (elemType ? elemType->var_type : TYPE_UNKNOWN);
    if (isRealType(target) && (isRealType(VALUE_TYPE(ev)) || IS_INTLIKE(ev)) && VALUE_TYPE(ev) != target) {
        Value rv;
        memset(&rv, 0, sizeof(rv));
        SET_VALUE_TYPE(&rv, target);
        setRealFrom(&rv, ev);
        freeValue(&ev);
        *out = rv;
        return true;
    }
    if (isIntegerFamilyType(target) && isIntegerFamilyType(VALUE_TYPE(ev)) && VALUE_TYPE(ev) != target) {
        long long iv = AS_INTEGER(ev);
        Value nv;
        memset(&nv, 0, sizeof(nv));
        SET_VALUE_TYPE(&nv, target);
        SET_INT_VALUE(&nv, iv);
        freeValue(&ev);
        *out = nv;
        return true;
    }
    *out = ev;
    return true;
}

/* Fills a static array's elements in order, dimension `dim` of `dims`. */
static bool pascalFillStaticLiteral(AST* lit, int dim, int dims, const int* lb, const int* ub,
                                    AST* elemType, Value* arr, int* flat, int line) {
    if (astNoRoomFor(lit)) return false;
    if (dim == dims) {
        Value v;
        if (!pascalArrayLeafValue(elemType, lit, line, &v)) return false;
        Value* cell = &AS_ARRAY(*arr)[(*flat)++];
        freeValue(cell);
        *cell = v;
        return true;
    }
    int extent = ub[dim] - lb[dim] + 1;
    bool isList = lit && lit->type == AST_ARRAY_LITERAL;
    AST* charElem = resolveTypeAlias(elemType);
    if (!isList && dim == dims - 1 &&
        (charElem ? charElem->var_type : (elemType ? elemType->var_type : TYPE_UNKNOWN)) == TYPE_CHAR) {
        /* A row of Chars given as a string, 'abc'; a short one is filled up
         * with #0, as fpc does. */
        Value text = evaluateCompileTimeValue(lit);
        bool isChar = VALUE_TYPE(text) == TYPE_CHAR;
        const char* chars = VALUE_TYPE(text) == TYPE_STRING ? AS_STRING(text) : NULL;
        if (isChar || chars) {
            int len = isChar ? 1 : (int)strlen(chars);
            if (len > extent) {
                fprintf(stderr, "%s: Compiler error: a string of %d characters does not fit an array of %d.\n",
                        pscalLineName(line), len, extent);
                compiler_had_error = true;
                freeValue(&text);
                return false;
            }
            for (int i = 0; i < extent; i++) {
                Value* cell = &AS_ARRAY(*arr)[(*flat)++];
                freeValue(cell);
                *cell = makeChar(i >= len ? 0 : (isChar ? AS_CHAR(text) : (unsigned char)chars[i]));
            }
            freeValue(&text);
            return true;
        }
        freeValue(&text);
    }
    int count = isList ? lit->child_count : 1;
    if (count != extent) {
        fprintf(stderr, "%s: Compiler error: an array constant's row has %d elements where its type has %d.\n",
                pscalLineName(line), count, extent);
        compiler_had_error = true;
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (!pascalFillStaticLiteral(isList ? lit->children[i] : lit, dim + 1, dims, lb, ub, elemType,
                                     arr, flat, line)) {
            return false;
        }
    }
    return true;
}

static bool buildPascalArrayLiteral(AST* arrayType, AST* literal, int line, Value* out) {
    if (astNoRoomFor(literal)) return false;
    AST* at = resolveTypeAlias(arrayType);
    if (!at || at->type != AST_ARRAY_TYPE) return false;
    AST* elemType = at->right;
    AST* et = resolveTypeAlias(elemType);
    VarType elemVt = et ? et->var_type : (elemType ? elemType->var_type : TYPE_UNKNOWN);
    /* A set type is an AST_ARRAY_TYPE whose var_type is TYPE_SET. */
    if (et && et->type == AST_ARRAY_TYPE && et->var_type != TYPE_SET) elemVt = TYPE_ARRAY;
    bool isList = literal && literal->type == AST_ARRAY_LITERAL;
    if (at->child_count == 0) {
        int n = isList ? literal->child_count : 1;
        Value v;
        if (n > 0) {
            int lo = 0, hi = n - 1;
            v = makeArrayND(1, &lo, &hi, elemVt, elemType);
        } else {
            v = makeEmptyArray(elemVt, elemType);
            ArrayObj* ea = PSCAL_VALUE_PTR(v, ArrayObj);
            if (ea) {
                ea->dimensions = 1;
                ea->lower_bounds = (int*)malloc(sizeof(int));
                ea->upper_bounds = (int*)malloc(sizeof(int));
                if (ea->lower_bounds) ea->lower_bounds[0] = 0;
                if (ea->upper_bounds) ea->upper_bounds[0] = -1;
            }
        }
        ArrayObj* a = PSCAL_VALUE_PTR(v, ArrayObj);
        if (a) {
            a->is_dynamic = true;
            a->lower_bound = 0;
            a->upper_bound = n - 1;
        }
        for (int i = 0; i < n; i++) {
            Value ev;
            if (!pascalArrayLeafValue(elemType, isList ? literal->children[i] : literal, line, &ev)) {
                freeValue(&v);
                return false;
            }
            if (a && a->is_packed) {
                long long ord = 0;
                valueToOrdinal(&ev, &ord);
                a->raw[i] = (uint8_t)ord;
                freeValue(&ev);
            } else {
                freeValue(&AS_ARRAY(v)[i]);
                AS_ARRAY(v)[i] = ev;
            }
        }
        *out = v;
        return true;
    }
    int dims = at->child_count;
    int lb[16], ub[16];
    if (dims > 16) return false;
    for (int d = 0; d < dims; d++) {
        AST* sub = at->children[d];
        long long lo = 0, hi = -1;
        Value lv = sub ? evaluateCompileTimeValue(sub->left) : makeVoid();
        Value hv = sub ? evaluateCompileTimeValue(sub->right) : makeVoid();
        bool ok = valueToOrdinal(&lv, &lo) && valueToOrdinal(&hv, &hi);
        freeValue(&lv);
        freeValue(&hv);
        if (!ok) return false;
        lb[d] = (int)lo;
        ub[d] = (int)hi;
    }
    Value v = makeArrayND(dims, lb, ub, elemVt, elemType);
    if (ARRAY_IS_PACKED(v)) {
        freeValue(&v);
        return false; /* packed byte arrays keep the existing path */
    }
    PSCAL_VALUE_PTR(v, ArrayObj)->is_bitpacked = pascalArrayTypeIsBitpacked(at);
    int flat = 0;
    if (!pascalFillStaticLiteral(literal, 0, dims, lb, ub, elemType, &v, &flat, line)) {
        freeValue(&v);
        return false;
    }
    *out = v;
    return true;
}

/* array[0..15] of Char = '0123456789ABCDEF': a static array of Char given as
 * one string, which the builder lays out as its characters. */
static bool pascalCharArrayFromString(AST* arrayType, AST* literal) {
    if (!frontendIsPascal() || !literal || literal->type != AST_STRING) return false;
    AST* at = resolveTypeAlias(arrayType);
    if (!at || at->type != AST_ARRAY_TYPE || at->var_type == TYPE_SET || at->child_count != 1) return false;
    AST* et = resolveTypeAlias(at->right);
    VarType evt = et ? et->var_type : (at->right ? at->right->var_type : TYPE_UNKNOWN);
    return evt == TYPE_CHAR;
}

/* The arrays the existing one-dimension path does not build: dynamic, more
 * than one dimension, or arrays of arrays. */
static bool pascalArrayLiteralNeedsBuilder(AST* arrayType) {
    if (!frontendIsPascal()) return false;
    AST* at = resolveTypeAlias(arrayType);
    if (!at || at->type != AST_ARRAY_TYPE) return false;
    AST* et = resolveTypeAlias(at->right);
    return at->child_count != 1 || (et && et->type == AST_ARRAY_TYPE);
}

/* The array that a declaration's literal fills: its type is the declared one, and every element still has that
 * type's default value. In Rea it may have several dimensions, whose values the literal gives one after the
 * other, or none, `int a[] = [1, 2]`. False if the literal alone says what the array is. */
static bool makeArrayForLiteral(AST* array_type, AST* literal, Value* out) {
    int lower[255], upper[255];
    int dimensions = array_type && array_type->type == AST_ARRAY_TYPE ? array_type->child_count : -1;
    if (dimensions == 0 && frontendIsRea() && literal->child_count > 0) {
        for (int i = 0; i < literal->child_count; i++) {
            if (literal->children[i] && literal->children[i]->type == AST_ARRAY_LITERAL) return false;
        }
        lower[0] = 0;
        upper[0] = literal->child_count - 1;
        dimensions = 1;
    } else if (dimensions == 1 || (dimensions > 1 && dimensions <= 255 && frontendIsRea())) {
        for (int i = 0; i < dimensions; i++) {
            AST* bounds = array_type->children[i];
            long long low = 0, high = -1;
            Value low_v = evaluateCompileTimeValue(bounds->left);
            Value high_v = evaluateCompileTimeValue(bounds->right);
            valueToOrdinal(&low_v, &low);
            valueToOrdinal(&high_v, &high);
            freeValue(&low_v);
            freeValue(&high_v);
            lower[i] = (int)low;
            upper[i] = (int)high;
        }
    } else {
        return false;
    }
    AST* element = array_type->right;
    *out = makeArrayND(dimensions, lower, upper, element ? element->var_type : TYPE_VOID, element);
    return true;
}

static bool populateCompileTimeArrayLiteral(Value* arr_val, AST* array_literal, int line) {
    if (!arr_val || VALUE_TYPE(*arr_val) != TYPE_ARRAY || !array_literal ||
        array_literal->type != AST_ARRAY_LITERAL) {
        return false;
    }

    int total = calculateArrayTotalSize(arr_val);
    for (int j = 0; j < total && j < array_literal->child_count; j++) {
        Value ev = evaluateCompileTimeValue(array_literal->children[j]);
        AST* element_type = PSCAL_VALUE_PTR(*arr_val, ArrayObj)->element_type_def;
        if (!pascalValueIsOfType("an element of the array", &ev, element_type, line)) {
            freeValue(&ev);
            return false;
        }
        pascalElementTakesString(&ev, element_type);
        if (ARRAY_IS_PACKED(*arr_val)) {
            long long ordinal = 0;
            if (!valueToOrdinal(&ev, &ordinal)) {
                fprintf(stderr,
                        "%s: Compiler error: Packed byte array initializer element must be ordinal.\n",
                        pscalLineName(line));
                compiler_had_error = true;
                freeValue(&ev);
                return false;
            }
            AS_ARRAY_RAW(*arr_val)[j] = (uint8_t)ordinal;
        } else {
            freeValue(&AS_ARRAY(*arr_val)[j]);
            AS_ARRAY(*arr_val)[j] = makeCopyOfValue(&ev);
            /* Pascal: an element takes its array's element type, as fpc
             * stores it: 0.5 in an array of Double is a Double (not the
             * Single the literal alone would be), 1 is 1.0. Rea does the
             * same where an element is set as the program runs. */
            VarType elem_vt = ARRAY_ELEMENT_TYPE(*arr_val);
            if ((frontendIsPascal() || frontendIsRea()) && elem_vt != VALUE_TYPE(ev)) {
                Value* cell = &AS_ARRAY(*arr_val)[j];
                if (isRealType(elem_vt) && (isRealType(VALUE_TYPE(ev)) || IS_INTLIKE(ev))) {
                    freeValue(cell);
                    memset(cell, 0, sizeof(*cell));
                    SET_VALUE_TYPE(cell, elem_vt);
                    setRealFrom(cell, ev);
                } else if (isIntegerFamilyType(elem_vt) && isIntegerFamilyType(VALUE_TYPE(ev))) {
                    long long iv = AS_INTEGER(ev);
                    freeValue(cell);
                    memset(cell, 0, sizeof(*cell));
                    SET_VALUE_TYPE(cell, elem_vt);
                    SET_INT_VALUE(cell, iv);
                }
            }
            /* Aether has no character type: "é" in a list of Texts is a Text. */
            if (frontendIsAether() && isPascalCharType(VALUE_TYPE(ev)) &&
                isPascalStringType(ARRAY_ELEMENT_TYPE(*arr_val))) {
                char utf8[5] = {0};
                size_t n = encodeUtf8Codepoint((uint32_t)AS_CHAR(ev), utf8);
                freeValue(&AS_ARRAY(*arr_val)[j]);
                AS_ARRAY(*arr_val)[j] = makeUnicodeStringLen(utf8, n);
            }
        }
        freeValue(&ev);
    }

    return true;
}

static bool pascalIsCharPointerType(AST* t);
static bool pascalIsPCharSource(AST* n);
static void emitPascalToPChar(BytecodeChunk* chunk, AST* arg, int line);

static void emitGlobalInitializerForVar(AST* var_decl, AST* varNameNode,
                                       AST* actual_type_def_node,
                                       BytecodeChunk* chunk) {
    if (!var_decl || !varNameNode || !varNameNode->token || !varNameNode->token->value) {
        return;
    }
    AST* initializer = var_decl->left;
    if (!initializer) {
        return;
    }

        if (var_decl->var_type == TYPE_ARRAY && initializer->type == AST_ARRAY_LITERAL) {
        AST* array_type = actual_type_def_node;
        int dimension_count = array_type ? array_type->child_count : 0;
            Value built;
            Value arr_val;
            if (pascalArrayLiteralNeedsBuilder(array_type)) {
                if (!buildPascalArrayLiteral(array_type, initializer, getLine(initializer), &built)) {
                    return;
                }
                int constIdx = addConstantToChunk(chunk, &built);
                freeValue(&built);
                emitConstant(chunk, constIdx, getLine(var_decl));
            } else if (makeArrayForLiteral(array_type, initializer, &arr_val)) {
            if (!frontendIsPascal() && arrayLiteralRequiresRuntimeInit(initializer)) {
                /* `int a[2] = [x, new P()];`: the elements get their values as the program runs. */
                int name_idx = addStringConstant(chunk,
                                                 topLevelBlockSlotName(varNameNode->token->value, varNameNode));
                fillGlobalArray(initializer, arr_val, name_idx, chunk, getLine(initializer));
                return;
            }
            if (!populateCompileTimeArrayLiteral(&arr_val, initializer, getLine(initializer))) {
                freeValue(&arr_val);
                return;
            }
            int constIdx = addConstantToChunk(chunk, &arr_val);
            freeValue(&arr_val);
            emitConstant(chunk, constIdx, getLine(var_decl));
            } else if (!frontendIsPascal() && dimension_count == 0 && initializer->child_count > 0 &&
                       arrayLiteralRequiresRuntimeInit(initializer)) {
                int name_idx = addStringConstant(chunk,
                                                 topLevelBlockSlotName(varNameNode->token->value, varNameNode));
                emitGlobalArrayLiteralRuntime(initializer, name_idx, chunk, getLine(initializer));
                return;
            } else {
                compileRValue(initializer, chunk, getLine(initializer));
                maybeAutoBoxInterfaceForType(actual_type_def_node, initializer, chunk, getLine(initializer), true, false);
            }
        } else {
            bool prev_global_init = compiling_global_var_init;
            bool set_global_guard = (current_function_compiler == NULL && initializer->type == AST_NEW);
            if (set_global_guard) compiling_global_var_init = true;
            compileRValue(initializer, chunk, getLine(initializer));
            /* const P: PChar = 'text': P points at the text, as an
             * assignment p := 'text' makes it. */
            if (frontendIsPascal() && var_decl->var_type == TYPE_POINTER && actual_type_def_node &&
                pascalIsCharPointerType(actual_type_def_node) && pascalIsPCharSource(initializer)) {
                emitPascalToPChar(chunk, initializer, getLine(initializer));
            }
            maybeAutoBoxInterfaceForType(actual_type_def_node, initializer, chunk, getLine(initializer), true, false);
            if (set_global_guard) compiling_global_var_init = prev_global_init;
        // A source-ordered initializer needs no end-of-declarations vtable
        // refresh: every vtable is already emitted by the time it runs, AST_NEW
        // installs the object's vtable pointer inline, and the refresh would
        // fire after statements that may since have reassigned the global.
        if (set_global_guard && !emitting_ordered_global_init &&
            initializer->token && initializer->token->value) {
            char* lower_cls = strdup(initializer->token->value);
            if (!lower_cls) {
                fprintf(stderr, "Compiler error: Memory allocation failed for class name.\n");
                compiler_had_error = true;
            } else {
                toLowerString(lower_cls);
                AST* clsType = lookupType(lower_cls);
                if (recordTypeHasVTable(clsType)) {
                    PendingGlobalVTableInit* resized = realloc(
                        pending_global_vtables,
                        sizeof(PendingGlobalVTableInit) * (pending_global_vtable_count + 1));
                    if (!resized) {
                        fprintf(stderr, "Compiler error: Out of memory queuing global vtable init.\n");
                        free(lower_cls);
                        compiler_had_error = true;
                    } else {
                        pending_global_vtables = resized;
                        pending_global_vtables[pending_global_vtable_count].var_name =
                            strdup(topLevelBlockSlotName(varNameNode->token->value, varNameNode));
                        pending_global_vtables[pending_global_vtable_count].class_name = lower_cls;
                        pending_global_vtable_count++;
                    }
                } else {
                    free(lower_cls);
                }
            }
        }
    }

    int name_idx_set = addStringConstant(chunk, topLevelBlockSlotName(varNameNode->token->value, varNameNode));
    if (frontendHasPointerArithmetic() && var_decl->var_type == TYPE_POINTER) {
        /* A pointer is stored as an assignment stores it (SET_INDIRECT
         * keeps what a PChar holds on to, the string it points into;
         * SET_GSLOT copies only the address). */
        emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS, name_idx_set, getLine(varNameNode));
        writeBytecodeChunk(chunk, SWAP, getLine(varNameNode));
        writeBytecodeChunk(chunk, SET_INDIRECT, getLine(varNameNode));
        return;
    }
    emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, name_idx_set, getLine(varNameNode));
}

static void emitGlobalVarDefinition(AST* var_decl,
                                    AST* varNameNode,
                                    AST* type_specifier_node,
                                    AST* actual_type_def_node,
                                    BytecodeChunk* chunk,
                                    bool emit_initializer) {
    if (!var_decl || !varNameNode || !varNameNode->token) {
        return;
    }

    int line = getLine(varNameNode);
    const char* slot_name = inTopLevelBlockScope()
                                ? declareTopLevelBlockVar(varNameNode->token->value)
                                : varNameNode->token->value;
    int var_name_idx = addStringConstant(chunk, slot_name);
    emitDefineGlobal(chunk, var_name_idx, line);
    writeBytecodeChunk(chunk, (uint8_t)var_decl->var_type, line);

    if (var_decl->var_type == TYPE_ARRAY) {
        int dimension_count = actual_type_def_node ? actual_type_def_node->child_count : 0;
        if (dimension_count > 255) {
            fprintf(stderr, "%s: Compiler error: Maximum array dimensions (255) exceeded.\n", pscalLineName(line));
            compiler_had_error = true;
            return;
        }
        writeBytecodeChunk(chunk, (uint8_t)dimension_count, line);

        for (int dim = 0; dim < dimension_count; dim++) {
            AST* subrange = actual_type_def_node->children[dim];
            if (subrange && subrange->type == AST_SUBRANGE) {
                Value lower_b = evaluateCompileTimeValue(subrange->left);
                Value upper_b = evaluateCompileTimeValue(subrange->right);
                long long lower_ord = 0;
                long long upper_ord = 0;

                if (valueToOrdinal(&lower_b, &lower_ord)) {
                    emitConstantIndex16(chunk,
                                        addIntConstant(chunk, lower_ord),
                                        line);
                } else {
                    fprintf(stderr,
                            "%s: Compiler error: Array bound did not evaluate to a constant ordinal.\n",
                            pscalLineName(line));
                    compiler_had_error = true;
                }
                freeValue(&lower_b);

                if (valueToOrdinal(&upper_b, &upper_ord)) {
                    emitConstantIndex16(chunk,
                                        addIntConstant(chunk, upper_ord),
                                        line);
                } else {
                    fprintf(stderr,
                            "%s: Compiler error: Array bound did not evaluate to a constant ordinal.\n",
                            pscalLineName(line));
                    compiler_had_error = true;
                }
                freeValue(&upper_b);

            } else {
                fprintf(stderr,
                        "%s: Compiler error: Malformed array definition for '%s'.\n",
                        pscalLineName(line),
                        pscalPlainName(varNameNode->token->value));
                compiler_had_error = true;
                emitShort(chunk, 0, line);
                emitShort(chunk, 0, line);
            }
        }

        AST* elem_type = actual_type_def_node ? actual_type_def_node->right : NULL;
        writeBytecodeChunk(chunk, (uint8_t)(elem_type ? elem_type->var_type : TYPE_VOID), line);
        emitConstantIndex16(chunk, addArrayElemTypeNameConstant(chunk, actual_type_def_node, elem_type), line);
    } else {
        const char* type_name = "";
        if (var_decl->var_type == TYPE_POINTER) {
            type_name = getSerializablePointerBaseTypeName(type_specifier_node ? type_specifier_node
                                                                               : actual_type_def_node);
        }
        if (type_name[0] == '\0' && var_decl->var_type != TYPE_STRING && var_decl->var_type != TYPE_FILE) {
            AST* serializable = type_specifier_node ? type_specifier_node : actual_type_def_node;
            type_name = ensureSerializableTypeName(serializable);
        }
        if (type_name[0] == '\0' && type_specifier_node && type_specifier_node->token && type_specifier_node->token->value) {
            type_name = type_specifier_node->token->value;
        } else if (type_name[0] == '\0' && actual_type_def_node && actual_type_def_node->token && actual_type_def_node->token->value) {
            type_name = actual_type_def_node->token->value;
        }
        emitConstantIndex16(chunk, addStringConstant(chunk, type_name), line);

        if (var_decl->var_type == TYPE_STRING) {
            int max_len = 0;
            if (actual_type_def_node && actual_type_def_node->right) {
                Value len_val = evaluateCompileTimeValue(actual_type_def_node->right);
                if (VALUE_TYPE(len_val) == TYPE_INTEGER) {
                    max_len = (int)VAL_INT(len_val);
                }
                freeValue(&len_val);
            }
            emitConstantIndex16(chunk, addIntConstant(chunk, max_len), line);
        } else if (var_decl->var_type == TYPE_FILE) {
            VarType file_element_type = TYPE_VOID;
            const char *file_element_name = "";
            bool is_text_file = false;
            fileElementInfo(actual_type_def_node, &file_element_type, &file_element_name, &is_text_file);

            writeBytecodeChunk(chunk, (uint8_t)file_element_type, line);
            if (!is_text_file && file_element_name && file_element_name[0]) {
                emitConstantIndex16(chunk, addStringConstant(chunk, file_element_name), line);
            } else {
                emitShort(chunk, 0xFFFF, line);
            }
        }
    }

    noteGlobalDeclared(slot_name);

    if (emit_initializer && var_decl->left) {
        emitGlobalInitializerForVar(var_decl, varNameNode, actual_type_def_node, chunk);
    }
}

static bool isOrderedGlobalSlotDecl(AST* decl);
static void compileStatement(AST* node, BytecodeChunk* chunk, int current_line_approx);

/* Whether a part of a module does something when the module is loaded. In a module of Rea that stands among the
 * declarations, in the order of the source: `int x = 1; x = 5; int y = x;`. */
static bool runsWhenLoaded(const AST* part) {
    switch (part->type) {
        case AST_TYPE_DECL:
        case AST_CONST_DECL:
        case AST_PROCEDURE_DECL:
        case AST_FUNCTION_DECL:
        case AST_USES_CLAUSE:
        case AST_IMPORT:
        case AST_MODULE:
            return false;
        default:
            return true;
    }
}

static void emitDeferredGlobalInitializers(BytecodeChunk* chunk) {
    for (int i = 0; i < deferred_global_initializer_count; i++) {
        AST* decl = deferred_global_initializers[i];
        if (!decl) continue;
        if (decl->type != AST_VAR_DECL || isOrderedGlobalSlotDecl(decl)) { // of a module of Rea
            compileStatement(decl, chunk, getLine(decl));
            continue;
        }
        AST* type_specifier_node = decl->right;
        AST* actual_type_def_node = type_specifier_node;
        if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE) {
            AST* resolved_node = lookupTypeChain(actual_type_def_node->token->value);
            if (resolved_node) {
                actual_type_def_node = resolved_node;
            } else if (!isReaTypeParameter(actual_type_def_node)) {
                fprintf(stderr,
                        "%s: identifier '%s' not in scope.\n",
                        pscalLineName(getLine(actual_type_def_node)),
                        pscalPlainName(actual_type_def_node->token ? actual_type_def_node->token->value : "?"));
                compiler_had_error = true;
                continue;
            }
        }
        if (!actual_type_def_node) {
            fprintf(stderr,
                    "%s: Compiler error: Could not determine type definition for a variable declaration.\n",
                    pscalLineName(getLine(decl)));
            compiler_had_error = true;
            continue;
        }
        for (int j = 0; j < decl->child_count; j++) {
            AST* varNameNode = decl->children[j];
            if (!varNameNode || !varNameNode->token) continue;
            emitGlobalVarDefinition(decl,
                                    varNameNode,
                                    type_specifier_node,
                                    actual_type_def_node,
                                    chunk,
                                    decl->left != NULL);
        }
    }
    deferred_global_initializer_count = 0;
    nameIndexFree(&deferred_global_initializer_index);
    if (deferred_global_initializers) {
        free(deferred_global_initializers);
        deferred_global_initializers = NULL;
        deferred_global_initializer_capacity = 0;
    }
}

static bool isOrderedGlobalSlotDecl(AST* decl) {
    for (int i = 0; i < ordered_global_slot_decl_count; i++) {
        if (ordered_global_slot_decls[i] == decl) return true;
    }
    return false;
}

static void rememberOrderedGlobalSlotDecl(AST* decl) {
    if (!decl || isOrderedGlobalSlotDecl(decl)) return;
    if (ordered_global_slot_decl_count == ordered_global_slot_decl_capacity) {
        int new_cap = ordered_global_slot_decl_capacity == 0 ? 4
                                                             : ordered_global_slot_decl_capacity * 2;
        AST** resized = realloc(ordered_global_slot_decls, sizeof(AST*) * new_cap);
        if (!resized) {
            fprintf(stderr, "Compiler error: Out of memory tracking global declarations.\n");
            compiler_had_error = true;
            return;
        }
        ordered_global_slot_decls = resized;
        ordered_global_slot_decl_capacity = new_cap;
    }
    ordered_global_slot_decls[ordered_global_slot_decl_count++] = decl;
}

static void resetOrderedGlobalSlotDecls(void) {
    free(ordered_global_slot_decls);
    ordered_global_slot_decls = NULL;
    ordered_global_slot_decl_count = 0;
    ordered_global_slot_decl_capacity = 0;
}

// Pascal keeps every global in a `var` section ahead of `begin`, so hoisting
// its initializers costs nothing. A C-like frontend (Rea, Aether) instead lets
// a declaration sit between two statements, and those parsers leave such a
// declaration in the program's statement list so its position survives. Define
// each one's slot here, before any statement runs -- a declaration's binding is
// visible to the whole program, exactly as a declaration-section one is -- and
// leave the initializing store to compileNode(AST_VAR_DECL), which reaches it
// in source order. Running the store here instead would let a declaration read
// a global as it stood before an earlier statement assigned to it.
static void hoistStatementGlobalSlots(AST* statements, BytecodeChunk* chunk) {
    if (!statements || statements->type != AST_COMPOUND) return;
    for (int i = 0; i < statements->child_count && !compiler_had_error; i++) {
        AST* decl = statements->children[i];
        if (!decl || decl->type != AST_VAR_DECL) continue;
        if (!isGlobalScopeNode(decl)) continue;
        if (isOrderedGlobalSlotDecl(decl)) continue;

        AST* type_specifier_node = decl->right;
        AST* actual_type_def_node = type_specifier_node;
        if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE) {
            // An unresolvable type is reported where the declaration is
            // compiled; stay silent here so it is not reported twice.
            actual_type_def_node = actual_type_def_node->token
                                       ? lookupTypeChain(actual_type_def_node->token->value)
                                       : NULL;
        }
        if (!actual_type_def_node) continue;

        for (int j = 0; j < decl->child_count; j++) {
            AST* varNameNode = decl->children[j];
            if (!varNameNode || !varNameNode->token) continue;
            emitGlobalVarDefinition(decl, varNameNode, type_specifier_node,
                                    actual_type_def_node, chunk, false);
        }
        rememberOrderedGlobalSlotDecl(decl);
    }
}

// Return an ordinal ranking for integer-like types so we can detect
// potential narrowing conversions. Larger ranks represent wider types.
static int intTypeRank(VarType t) {
    switch (t) {
        case TYPE_INT64:
        case TYPE_UINT64:
            return 64;
        case TYPE_INT32:
        case TYPE_UINT32:
            return 32;
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_WORD:
            return 16;
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
            return 8;
        default:
            return 0;
    }
}

static bool isUnsignedIntVarType(VarType t) {
    switch (t) {
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_BYTE:
        case TYPE_WORD:
            return true;
        default:
            return false;
    }
}

static bool constantFitsInIntType(AST* expr, VarType targetType) {
    if (!expr || !isIntlikeType(targetType)) return false;

    Value const_val = evaluateCompileTimeValue(expr);
    bool fits = false;

    if (VALUE_TYPE(const_val) == TYPE_VOID || VALUE_TYPE(const_val) == TYPE_UNKNOWN) {
        freeValue(&const_val);
        return false;
    }

    bool hasOrdinal = false;
    long long sval = 0;
    unsigned long long uval = 0;
    bool value_is_unsigned = false;

    if (VALUE_TYPE(const_val) == TYPE_ENUM) {
        sval = AS_ENUM(const_val).ordinal;
        uval = (unsigned long long)AS_ENUM(const_val).ordinal;
        hasOrdinal = true;
        value_is_unsigned = (AS_ENUM(const_val).ordinal >= 0);
    } else if (isIntlikeType(const_val.type)) {
        sval = VAL_INT(const_val);
        uval = VAL_UINT(const_val);
        hasOrdinal = true;
        value_is_unsigned = isUnsignedIntVarType(const_val.type) ||
                            VALUE_TYPE(const_val) == TYPE_BOOLEAN ||
                            VALUE_TYPE(const_val) == TYPE_CHAR;
    }

    if (!hasOrdinal) {
        freeValue(&const_val);
        return false;
    }

    switch (targetType) {
        case TYPE_BOOLEAN:
            fits = (sval == 0 || sval == 1);
            break;
        case TYPE_CHAR:
            fits = (sval >= 0 && uval <= UCHAR_MAX);
            break;
        case TYPE_INT8:
            fits = (sval >= INT8_MIN && sval <= INT8_MAX);
            break;
        case TYPE_UINT8:
        case TYPE_BYTE:
            fits = ((value_is_unsigned || sval >= 0) && uval <= UINT8_MAX);
            break;
        case TYPE_INT16:
            fits = (sval >= INT16_MIN && sval <= INT16_MAX);
            break;
        case TYPE_UINT16:
        case TYPE_WORD:
            fits = ((value_is_unsigned || sval >= 0) && uval <= UINT16_MAX);
            break;
        case TYPE_INT32:
            fits = (sval >= INT32_MIN && sval <= INT32_MAX);
            break;
        case TYPE_UINT32:
            fits = ((value_is_unsigned || sval >= 0) && uval <= UINT32_MAX);
            break;
        case TYPE_INT64:
            if (value_is_unsigned && uval > (unsigned long long)LLONG_MAX) {
                fits = false;
            } else {
                fits = (sval >= LLONG_MIN && sval <= LLONG_MAX);
            }
            break;
        case TYPE_UINT64:
            fits = (value_is_unsigned || sval >= 0);
            break;
        default:
            fits = false;
            break;
    }

    freeValue(&const_val);
    return fits;
}

static bool emitImmediateConstant(BytecodeChunk* chunk, int constant_index, int line) {
    if (!chunk || constant_index < 0) {
        return false;
    }
    if (constant_index >= chunk->constants_count) {
        return false;
    }
    Value* value = &chunk->constants[constant_index];
    switch (value->type) {
        case TYPE_INTEGER: {
            long long iv = VAL_INT(*value);
            if (iv == 0) {
                writeBytecodeChunk(chunk, CONST_0, line);
                return true;
            }
            if (iv == 1) {
                writeBytecodeChunk(chunk, CONST_1, line);
                return true;
            }
            if (iv >= INT8_MIN && iv <= INT8_MAX) {
                writeBytecodeChunk(chunk, PUSH_IMMEDIATE_INT8, line);
                int8_t imm = (int8_t)iv;
                writeBytecodeChunk(chunk, (uint8_t)imm, line);
                return true;
            }
            break;
        }
        case TYPE_BOOLEAN:
            writeBytecodeChunk(chunk, VAL_INT(*value) ? CONST_TRUE : CONST_FALSE, line);
            return true;
        default:
            break;
    }
    return false;
}

static void emitConstant(BytecodeChunk* chunk, int constant_index, int line) {
    if (constant_index < 0) {
        fprintf(stderr, "%s: Compiler error: negative constant index.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    if (emitImmediateConstant(chunk, constant_index, line)) {
        return;
    }
    if (constant_index <= 0xFF) {
        writeBytecodeChunk(chunk, CONSTANT, line);
        writeBytecodeChunk(chunk, (uint8_t)constant_index, line);
    } else if (constant_index <= 0xFFFF) {
        writeBytecodeChunk(chunk, CONSTANT16, line);
        emitShort(chunk, (uint16_t)constant_index, line);
    } else {
        reportTooManyConstants(line, constant_index);
    }
}

static void emitConstantNoImmediate(BytecodeChunk* chunk, int constant_index, int line) {
    if (constant_index < 0) {
        fprintf(stderr, "%s: Compiler error: negative constant index.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    if (constant_index <= 0xFF) {
        writeBytecodeChunk(chunk, CONSTANT, line);
        writeBytecodeChunk(chunk, (uint8_t)constant_index, line);
    } else if (constant_index <= 0xFFFF) {
        writeBytecodeChunk(chunk, CONSTANT16, line);
        emitShort(chunk, (uint16_t)constant_index, line);
    } else {
        reportTooManyConstants(line, constant_index);
    }
}

// Emits a 16-bit constant pool index without selecting an opcode.
static void emitConstantIndex16(BytecodeChunk* chunk, int constant_index, int line) {
    if (constant_index < 0 || constant_index > 0xFFFF) {
        fprintf(stderr, "%s: Compiler error: constant index out of range (%d).\n", pscalLineName(line), constant_index);
        compiler_had_error = true;
        return;
    }
    emitShort(chunk, (uint16_t)constant_index, line);
}

// Helper to emit global-variable opcodes that take a name index operand.
// Two shapes: field-access opcodes (GET_FIELD_ADDRESS/16,
// GET_FIELD_ADDRESS_KEEP/16, LOAD_FIELD_VALUE_BY_NAME/16, ...) still select
// an 8-bit or 16-bit variant based on the index value (op8 != op16, the
// original behavior); the VM 2.0 Phase 2b slot-addressed global opcodes
// (DEFINE_GLOBAL_SLOT/GET_GSLOT/SET_GSLOT/GET_GSLOT_ADDRESS) pass the same
// opcode for both op8 and op16, since they have a single always-wide (u16)
// form -- the compiler emits a raw constant-pool name index here, and the
// load-time link step (compiler/bytecode_link.c) rewrites that same 2-byte
// field in place into a resolved slot index before the chunk is verified
// or executed, which requires the operand to always be exactly 2 bytes
// (see opcodes.def's 's' spec-letter doc comment). The old per-call-site
// cache_id emission (VM 2.0 Phase 2a) is gone: GET_GLOBAL/SET_GLOBAL, the
// only opcodes that ever carried one, are retired.
static void emitGlobalNameIdx(BytecodeChunk* chunk, OpCode op8, OpCode op16,
                              int name_idx, int line) {
    if (name_idx < 0) {
        fprintf(stderr, "%s: Compiler error: negative name index.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    if (op8 == op16) {
        if (name_idx > 0xFFFF) {
            reportTooManyConstants(line, name_idx);
            return;
        }
        writeBytecodeChunk(chunk, op8, line);
        emitShort(chunk, (uint16_t)name_idx, line);
        return;
    }
    if (name_idx <= 0xFF) {
        writeBytecodeChunk(chunk, op8, line);
        writeBytecodeChunk(chunk, (uint8_t)name_idx, line);
    } else if (name_idx <= 0xFFFF) {
        writeBytecodeChunk(chunk, op16, line);
        emitShort(chunk, (uint16_t)name_idx, line);
    } else {
        reportTooManyConstants(line, name_idx);
    }
}

// Helper to emit DEFINE_GLOBAL_SLOT (VM 2.0 Phase 2b; retains its old name
// for minimal call-site churn even though DEFINE_GLOBAL/DEFINE_GLOBAL16,
// the opcodes it used to select between by index width, are retired).
static void emitDefineGlobal(BytecodeChunk* chunk, int name_idx, int line) {
    emitGlobalNameIdx(chunk, DEFINE_GLOBAL_SLOT, DEFINE_GLOBAL_SLOT, name_idx, line);
}

static const char* ensureSerializableTypeName(AST* type_node) {
    if (frontendIsPascal() && type_node && type_node->type == AST_VARIABLE && type_node->var_type == TYPE_STRING) {
        /* string[N] by that name; a plain `string` is string[255]. */
        long long room = pascalShortStringCap(type_node);
        if (room > 0) {
            char name[16];
            snprintf(name, sizeof(name), "string[%lld]", room);
            if (!findTypeEntry(name)) insertType(name, type_node);
            return findTypeEntry(name)->name;
        }
    }
    if (type_node && type_node->token && type_node->token->value &&
        type_node->token->value[0] != '\0' &&
        (type_node->type == AST_TYPE_DECL ||
         type_node->type == AST_TYPE_REFERENCE ||
         type_node->type == AST_VARIABLE)) {
        return type_node->token->value;
    }

    AST* actual = resolveTypeAlias(type_node);
    if (actual && actual->type == AST_TYPE_DECL && actual->left) {
        actual = resolveTypeAlias(actual->left);
    }

    if (!actual) {
        return "";
    }

    if (actual->token && actual->token->value && actual->token->value[0] != '\0' &&
        (actual->type == AST_TYPE_DECL ||
         actual->type == AST_TYPE_REFERENCE ||
         actual->type == AST_VARIABLE)) {
        return actual->token->value;
    }

    const char* prefix = "__pscal_anon_type";
    switch (actual->type) {
        case AST_ARRAY_TYPE:
            prefix = "__pscal_anon_array";
            break;
        case AST_RECORD_TYPE:
            prefix = "__pscal_anon_record";
            break;
        case AST_ENUM_TYPE:
            prefix = "__pscal_anon_enum";
            break;
        default:
            break;
    }

    char generated[64];
    do {
        snprintf(generated, sizeof(generated), "%s_%d", prefix, anonymous_type_name_counter++);
    } while (lookupType(generated) != NULL);

    insertType(generated, actual);
    TypeEntry* entry = findTypeEntry(generated);
    return (entry && entry->name) ? entry->name : "";
}

/* The element type name an array-making instruction carries (as a string
 * constant). "bitpacked " before it marks a Pascal bitpacked array, whose
 * Free Pascal layout gives each ordinal element only its bits; the VM takes
 * the mark off (vmArrayElemTypeName). */
static int addArrayElemTypeNameConstant(BytecodeChunk* chunk, AST* arrayType, AST* elemType) {
    const char* name = elemType ? ensureSerializableTypeName(elemType) : "";
    if (!name) name = "";
    if (!frontendIsPascal() || !pascalArrayTypeIsBitpacked(arrayType)) {
        return addStringConstant(chunk, name);
    }
    size_t len = strlen(name) + sizeof("bitpacked ");
    char* marked = (char*)malloc(len);
    if (!marked) return addStringConstant(chunk, name);
    snprintf(marked, len, "bitpacked %s", name);
    int idx = addStringConstant(chunk, marked);
    free(marked);
    return idx;
}

static const char* getSerializablePointerBaseTypeName(AST* type_node) {
    AST* ptr_ast = resolveTypeAlias(type_node);
    if (ptr_ast && ptr_ast->type == AST_TYPE_DECL && ptr_ast->left) {
        ptr_ast = resolveTypeAlias(ptr_ast->left);
    }
    if (ptr_ast && ptr_ast->type == AST_POINTER_TYPE && ptr_ast->right) {
        /* The base is a pointer type itself (`p: ^PInteger`): by its name the VM
         * would take it for the type of p, so p's type gets a name instead. */
        AST* base = resolveTypeAlias(ptr_ast->right);
        if (base && base->type == AST_TYPE_DECL && base->left) base = resolveTypeAlias(base->left);
        if (base && base->type == AST_POINTER_TYPE && base != ptr_ast) {
            const char* own = anonymousPointerTypeName(ptr_ast);
            return own ? own : ensureSerializableTypeName(ptr_ast);
        }
        return ensureSerializableTypeName(ptr_ast->right);
    }
    return "";
}

// The type-table name for an anonymous pointer type whose pointee is a named
// reference or absent (an untyped pointer, such as a Rea field typed with a
// class declared later), registered once per pointee; NULL for any other
// type. Every class-reference field in Rea and Aether declares its own
// pointer type node, and a registration per field would put an entry per
// field in the type table, which every later lookupType scans past.
static const char* anonymousPointerTypeName(AST* pointer_type) {
    if (!pointer_type || pointer_type->type != AST_POINTER_TYPE) {
        return NULL;
    }
    AST* pointee = pointer_type->right;
    if (pointee && ((pointee->type != AST_TYPE_REFERENCE && pointee->type != AST_VARIABLE) ||
                    !pointee->token || !pointee->token->value)) {
        return NULL;
    }
    char name[256];
    int written = pointee
        ? snprintf(name, sizeof(name), "__pscal_anon_pointer_%s", pointee->token->value)
        : snprintf(name, sizeof(name), "__pscal_anon_pointer");
    if (written < 0 || (size_t)written >= sizeof(name)) {
        return NULL;
    }

    TypeEntry* entry = findTypeEntry(name);
    if (!entry) {
        insertType(name, pointer_type);
        entry = findTypeEntry(name);
        return (entry && entry->name) ? entry->name : NULL;
    }
    // Reuse the entry only for the same pointee; the name lookup ignores case.
    AST* existing = entry->typeAST;
    if (!existing || existing->type != AST_POINTER_TYPE || existing->var_type != pointer_type->var_type) {
        return NULL;
    }
    AST* existing_pointee = existing->right;
    if (!pointee) {
        return existing_pointee ? NULL : entry->name;
    }
    if (existing_pointee && existing_pointee->type == pointee->type &&
        existing_pointee->var_type == pointee->var_type &&
        existing_pointee->right == pointee->right &&
        existing_pointee->token && existing_pointee->token->value &&
        strcmp(existing_pointee->token->value, pointee->token->value) == 0) {
        return entry->name;
    }
    return NULL;
}

// The type-table name the VM can rebuild a record, interface or pointer
// default from, or NULL when `type` is none of those or the type cannot be
// named. The compiler resolves type names through that same table
// (resolveTypeAlias), so this is whichever entry `type_node` resolves to; a
// type with no entry (an anonymous `record ... end` or `^T`) is registered
// under a generated name.
static const char* typeDefaultName(VarType type, AST* type_node) {
    const bool array = type == TYPE_ARRAY && frontendIsPascal();
    if (type != TYPE_RECORD && type != TYPE_INTERFACE && type != TYPE_POINTER && !array) {
        return NULL;
    }
    AST* resolved = resolveTypeAlias(type_node);
    if (resolved && resolved->type == AST_TYPE_DECL && resolved->left) {
        resolved = resolveTypeAlias(resolved->left);
    }
    if (!resolved || (type == TYPE_RECORD && resolved->type != AST_RECORD_TYPE) || (array && resolved->type != AST_ARRAY_TYPE)) {
        return NULL;
    }

    const TypeEntry* entry = typeEntryOf(resolved);
    if (!entry && resolved->parent && resolved->parent->type == AST_TYPE_DECL && resolved->parent->left == resolved) {
        entry = typeEntryOf(resolved->parent);
    }
    if (entry) return entry->name;
    // A reference that did not resolve names nothing the VM could look up.
    if (resolved->type == AST_TYPE_REFERENCE || resolved->type == AST_VARIABLE) {
        return NULL;
    }
    const char* type_name = anonymousPointerTypeName(resolved);
    if (!type_name) {
        type_name = ensureSerializableTypeName(resolved);
    }
    return (type_name && type_name[0] != '\0' && lookupType(type_name)) ? type_name : NULL;
}

// Pushes the default value of a declared `type`, as makeValueForType builds it.
//
// Most defaults are pooled as a constant. A record, interface or pointer
// default, and in Pascal an array, is built at runtime by PUSH_TYPE_DEFAULT
// instead: it carries type ASTs (a record its fields', an interface its own,
// a pointer its base type, an array its elements')
// that the PSB3 codec cannot encode. A chunk holding a record or interface
// constant is never cached, and a cached pointer constant comes back with
// OPAQUE_POINTER_SENTINEL for a base type, which field access through the
// pointer dereferences (see opcodes.def).
static void emitDefaultValue(BytecodeChunk* chunk, VarType type, AST* type_node, int line) {
    const char* type_name = typeDefaultName(type, type_node);
    if (type_name) {
        writeBytecodeChunk(chunk, PUSH_TYPE_DEFAULT, line);
        writeBytecodeChunk(chunk, (uint8_t)type, line);
        emitConstantIndex16(chunk, addStringConstant(chunk, type_name), line);
        return;
    }
    Value default_value = makeValueForType(type, type_node, NULL);
    int const_idx = addConstantToChunk(chunk, &default_value);
    freeValue(&default_value);
    emitConstant(chunk, const_idx, line);
}

// Resolve type references to their concrete definitions.
/* lookupType, following a type that names another type (`B = A` where A
 * is an array) to the definition: one step left B's variables a reference,
 * so they were set up as empty arrays. */
static AST* lookupTypeChain(const char* name) {
    AST* t = lookupType(name);
    for (int guard = 0; t && t->type == AST_TYPE_REFERENCE && t->token && t->token->value && guard < 32; guard++) {
        AST* next = lookupType(t->token->value);
        if (!next || next == t) break;
        t = next;
    }
    return t;
}

static AST* resolveTypeAlias(AST* type_node) {
    AST* last = NULL;
    while (type_node && type_node != last) {
        last = type_node;
        if ((type_node->type == AST_TYPE_REFERENCE || type_node->type == AST_VARIABLE) &&
            type_node->token && type_node->token->value) {
            AST* looked = lookupType(type_node->token->value);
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

static AST* resolveProcPointerSignature(AST* type_node) {
    type_node = resolveTypeAlias(type_node);
    if (!type_node) {
        return NULL;
    }
    if (type_node->type == AST_VAR_DECL) {
        if (type_node->right) {
            type_node = type_node->right;
        } else if (type_node->type_def) {
            type_node = type_node->type_def;
        }
        type_node = resolveTypeAlias(type_node);
    }
    if (!type_node) {
        return NULL;
    }
    if (type_node->type == AST_PROC_PTR_TYPE) {
        return type_node;
    }
    if (type_node->type == AST_POINTER_TYPE && type_node->right) {
        AST* inner = resolveTypeAlias(type_node->right);
        if (inner && inner->type == AST_PROC_PTR_TYPE) {
            return inner;
        }
    }
    return NULL;
}

static AST* findProcPointerSignatureForCall(AST* call) {
    if (!call) {
        return NULL;
    }

    AST* candidate = call->type_def;
    if (!candidate && call->left) {
        candidate = call->left->type_def;
        if (!candidate && call->left->right) {
            candidate = call->left->right;
        }
    }

    if (!candidate && call->token && call->token->value) {
        Symbol* sym = lookupLocalSymbol(call->token->value);
        if (!sym) {
            sym = lookupGlobalSymbol(call->token->value);
        }
        sym = resolveSymbolAlias(sym);
        if (sym && sym->type_def) {
            candidate = sym->type_def;
        }
    }

    if (candidate && candidate->type == AST_VAR_DECL) {
        if (candidate->right) {
            candidate = candidate->right;
        } else if (candidate->type_def) {
            candidate = candidate->type_def;
        }
    }

    if (!candidate && call->token && call->token->value && gCurrentProgramRoot) {
        AST* decl = findStaticDeclarationInAST(call->token->value, call, gCurrentProgramRoot);
        if (decl) {
            if (decl->type == AST_VAR_DECL) {
                if (decl->right) {
                    candidate = decl->right;
                } else if (decl->type_def) {
                    candidate = decl->type_def;
                }
            } else if (decl->type == AST_CONST_DECL && decl->right) {
                candidate = decl->right;
            }
        }
    }

    return resolveProcPointerSignature(candidate);
}

static AST* getInterfaceTypeFromExpression(AST* expr) {
    if (!expr) {
        return NULL;
    }

    AST* type_node = NULL;
    /* A method's result type written while its interface was still being
     * declared (IBuilder.Add returning IBuilder) refers to an empty copy of
     * it: the named type's definition has the methods. */
    if (expr->type_def && expr->type_def->type == AST_TYPE_REFERENCE &&
        expr->type_def->token && expr->type_def->token->value) {
        AST* named = resolveTypeAlias(lookupType(expr->type_def->token->value));
        if (named && named->var_type == TYPE_INTERFACE) {
            type_node = named;
        }
    }
    if (!type_node) type_node = resolveTypeAlias(expr->type_def);
    if (!type_node && expr->type == AST_VARIABLE && expr->token && expr->token->value) {
        Symbol* sym = lookupSymbolOptional(expr->token->value);
        if (sym && sym->type_def) {
            type_node = resolveTypeAlias(sym->type_def);
        }
    }

    if (!type_node && expr->type == AST_VARIABLE && expr->token && expr->token->value &&
        current_function_compiler && current_function_compiler->function_symbol &&
        current_function_compiler->function_symbol->type_def) {
        AST* func_decl = current_function_compiler->function_symbol->type_def;
        AST* decl = findDeclarationInScope(expr->token->value, func_decl, expr);
        if (decl) {
            AST* decl_type = getParameterTypeAST(decl);
            AST* iface_decl = getInterfaceASTForParam(decl, decl_type);
            if (iface_decl) {
                type_node = iface_decl;
            } else if (decl_type) {
                type_node = resolveTypeAlias(decl_type);
            }
        }
    }

    if (!type_node && expr->type == AST_VARIABLE && expr->token && expr->token->value &&
        gCurrentProgramRoot) {
        AST* decl = findStaticDeclarationInAST(expr->token->value, expr, gCurrentProgramRoot);
        if (decl) {
            AST* decl_type = getParameterTypeAST(decl);
            AST* iface_decl = getInterfaceASTForParam(decl, decl_type);
            if (iface_decl) {
                type_node = iface_decl;
            } else if (decl_type) {
                type_node = resolveTypeAlias(decl_type);
            }
        }
    }

    if (!type_node && current_function_compiler && current_function_compiler->returns_value &&
        expr->type == AST_VARIABLE && expr->token && expr->token->value) {
        const char* varName = expr->token->value;
        bool isFunctionResult =
            isCurrentFunctionResultIdentifier(current_function_compiler, varName);
        if (isFunctionResult && current_function_compiler->function_symbol &&
            current_function_compiler->function_symbol->type_def &&
            current_function_compiler->function_symbol->type_def->type == AST_FUNCTION_DECL) {
            AST* returnDecl = current_function_compiler->function_symbol->type_def->right;
            AST* resolvedReturn = resolveInterfaceAST(returnDecl);
            if (resolvedReturn) {
                type_node = resolvedReturn;
            }
        }
    }

    if (type_node && type_node->var_type == TYPE_POINTER && type_node->right) {
        AST* pointed = resolveTypeAlias(type_node->right);
        if (pointed) {
            type_node = pointed;
        }
    }

    if (type_node && type_node->var_type == TYPE_INTERFACE) {
        return type_node;
    }

    return NULL;
}

static const char* getTypeNameFromAST(AST* typeAst);
static bool compareTypeNodes(AST* a, AST* b);

static AST* resolveInterfaceAST(AST* typeNode) {
    typeNode = resolveTypeAlias(typeNode);
    if (!typeNode) return NULL;

    if (typeNode->type == AST_TYPE_DECL && typeNode->left) {
        typeNode = resolveTypeAlias(typeNode->left);
    }

    if (typeNode && typeNode->type == AST_INTERFACE) {
        return typeNode;
    }

    return NULL;
}

static AST* resolveRecordAST(AST* typeNode) {
    typeNode = resolveTypeAlias(typeNode);
    if (!typeNode) return NULL;

    if (typeNode->type == AST_TYPE_DECL && typeNode->left) {
        typeNode = resolveTypeAlias(typeNode->left);
    }

    if (typeNode && typeNode->type == AST_RECORD_TYPE) {
        return typeNode;
    }

    return NULL;
}

static AST* findRecordMethodInHierarchy(AST* recordType, const char* methodName) {
    recordType = resolveRecordAST(recordType);
    if (!recordType || !methodName) {
        return NULL;
    }

    for (int i = 0; i < recordType->child_count; i++) {
        AST* child = recordType->children[i];
        if (!child) continue;
        if ((child->type == AST_PROCEDURE_DECL || child->type == AST_FUNCTION_DECL) &&
            child->token && child->token->value &&
            strcasecmp(child->token->value, methodName) == 0) {
            return child;
        }
    }

    AST* parentRef = recordType->extra;
    if (!parentRef) {
        return NULL;
    }

    AST* parent = resolveRecordAST(parentRef);
    if (!parent && parentRef->token && parentRef->token->value) {
        parent = resolveRecordAST(lookupType(parentRef->token->value));
    }
    if (!parent && parentRef->type == AST_TYPE_REFERENCE && parentRef->token && parentRef->token->value) {
        parent = resolveRecordAST(lookupType(parentRef->token->value));
    }
    if (!parent && parentRef->type == AST_VARIABLE && parentRef->token && parentRef->token->value) {
        parent = resolveRecordAST(lookupType(parentRef->token->value));
    }

    if (parent && parent != recordType) {
        return findRecordMethodInHierarchy(parent, methodName);
    }

    return NULL;
}

static AST* findRecordTypeDefiningMethod(AST* recordType, const char* methodName) {
    recordType = resolveRecordAST(recordType);
    if (!recordType || !methodName) {
        return NULL;
    }

    for (int i = 0; i < recordType->child_count; i++) {
        AST* child = recordType->children[i];
        if (!child) continue;
        if ((child->type == AST_PROCEDURE_DECL || child->type == AST_FUNCTION_DECL) &&
            child->token && child->token->value &&
            strcasecmp(child->token->value, methodName) == 0) {
            return recordType;
        }
    }

    AST* parentRef = recordType->extra;
    if (!parentRef) {
        return NULL;
    }

    AST* parent = resolveRecordAST(parentRef);
    if (!parent && parentRef->token && parentRef->token->value) {
        parent = resolveRecordAST(lookupType(parentRef->token->value));
    }

    if (parent && parent != recordType) {
        return findRecordTypeDefiningMethod(parent, methodName);
    }

    return NULL;
}

static bool addInterfaceMethod(AST*** methods, int* count, int* capacity, AST* method) {
    if (!methods || !count || !capacity || !method) {
        return false;
    }

    if (!method->token || !method->token->value) {
        return true;
    }

    for (int i = 0; i < *count; i++) {
        AST* existing = (*methods)[i];
        if (!existing || !existing->token || !existing->token->value) {
            continue;
        }
        if (strcasecmp(existing->token->value, method->token->value) == 0) {
            (*methods)[i] = method;
            return true;
        }
    }

    if (*count >= *capacity) {
        int new_capacity = (*capacity < 4) ? 4 : (*capacity * 2);
        AST** resized = realloc(*methods, (size_t)new_capacity * sizeof(AST*));
        if (!resized) {
            fprintf(stderr, "Compiler error: Out of memory gathering interface methods.\n");
            compiler_had_error = true;
            return false;
        }
        *methods = resized;
        *capacity = new_capacity;
    }

    (*methods)[(*count)++] = method;
    return true;
}

static bool collectInterfaceMethods(AST* interfaceType, AST*** methods, int* count, int* capacity, int depth) {
    if (depth > 32) {
        fprintf(stderr, "Compiler error: Interface inheritance chain too deep.\n");
        compiler_had_error = true;
        return false;
    }

    interfaceType = resolveInterfaceAST(interfaceType);
    if (!interfaceType || astNoRoomFor(interfaceType)) {
        return true;
    }

    if (interfaceType->extra) {
        AST* baseList = interfaceType->extra;
        if (baseList->type == AST_LIST) {
            for (int i = 0; i < baseList->child_count; i++) {
                if (!collectInterfaceMethods(baseList->children[i], methods, count, capacity, depth + 1)) {
                    return false;
                }
            }
        } else {
            if (!collectInterfaceMethods(baseList, methods, count, capacity, depth + 1)) {
                return false;
            }
        }
    }

    for (int i = 0; i < interfaceType->child_count; i++) {
        AST* child = interfaceType->children[i];
        if (!child) continue;
        if (child->type == AST_PROCEDURE_DECL || child->type == AST_FUNCTION_DECL) {
            if (!addInterfaceMethod(methods, count, capacity, child)) {
                return false;
            }
        }
    }

    return true;
}

static const char* getReadableTypeName(AST* typeAst) {
    const char* name = getTypeNameFromAST(typeAst);
    if (name) {
        return name;
    }
    if (typeAst && typeAst->token && typeAst->token->value) {
        return typeAst->token->value;
    }
    return "<anonymous>";
}

typedef struct {
    AST* group;
    AST* identifier;
} MethodParameter;

static bool buildMethodParameterList(AST* method, MethodParameter** outParams, int* outCount) {
    if (!outParams || !outCount) {
        return false;
    }

    *outParams = NULL;
    *outCount = 0;

    if (!method) {
        return true;
    }

    int total = 0;
    for (int i = 0; i < method->child_count; i++) {
        AST* paramGroup = method->children[i];
        if (!paramGroup) continue;

        if (paramGroup->type == AST_VAR_DECL) {
            if (paramGroup->child_count > 0) {
                total += paramGroup->child_count;
            } else {
                total++;
            }
        } else {
            total++;
        }
    }

    if (total == 0) {
        return true;
    }

    MethodParameter* params = calloc((size_t)total, sizeof(MethodParameter));
    if (!params) {
        fprintf(stderr, "Compiler error: Out of memory while validating method parameters.\n");
        compiler_had_error = true;
        return false;
    }

    int index = 0;
    for (int i = 0; i < method->child_count; i++) {
        AST* paramGroup = method->children[i];
        if (!paramGroup) continue;

        if (paramGroup->type == AST_VAR_DECL) {
            if (paramGroup->child_count == 0) {
                params[index].group = paramGroup;
                params[index].identifier = NULL;
                index++;
            } else {
                for (int j = 0; j < paramGroup->child_count && index < total; j++) {
                    params[index].group = paramGroup;
                    params[index].identifier = paramGroup->children[j];
                    index++;
                }
            }
        } else {
            params[index].group = paramGroup;
            params[index].identifier = NULL;
            index++;
        }
    }

    *outParams = params;
    *outCount = index;
    return true;
}

static bool compareMethodSignatures(AST* ifaceMethod, AST* recordMethod,
                                    const char* recordName, const char* interfaceName,
                                    int line) {
    if (!ifaceMethod || !recordMethod) {
        return false;
    }

    if (ifaceMethod->type != recordMethod->type) {
        const char* kind_iface = (ifaceMethod->type == AST_FUNCTION_DECL) ? "function" : "procedure";
        const char* kind_record = (recordMethod->type == AST_FUNCTION_DECL) ? "function" : "procedure";
        fprintf(stderr,
                "%s: Compiler Error: Method '%s' on record '%s' must be a %s to satisfy interface '%s' (found %s).\n",
                pscalLineName(line),
                pscalPlainName(ifaceMethod->token && ifaceMethod->token->value ? ifaceMethod->token->value : "<anonymous>"),
                pscalPlainName(recordName),
                kind_iface,
                pscalPlainName(interfaceName),
                kind_record);
        compiler_had_error = true;
        return false;
    }

    MethodParameter* ifaceParams = NULL;
    MethodParameter* recordParams = NULL;
    int ifaceParamCount = 0;
    int recordParamCount = 0;

    if (!buildMethodParameterList(ifaceMethod, &ifaceParams, &ifaceParamCount) ||
        !buildMethodParameterList(recordMethod, &recordParams, &recordParamCount)) {
        free(ifaceParams);
        free(recordParams);
        return false;
    }

    if (ifaceParamCount != recordParamCount) {
        fprintf(stderr,
                "%s: Compiler Error: Method '%s' on record '%s' must take %d parameter(s) to satisfy interface '%s' (found %d).\n",
                pscalLineName(line),
                pscalPlainName(ifaceMethod->token && ifaceMethod->token->value ? ifaceMethod->token->value : "<anonymous>"),
                pscalPlainName(recordName),
                ifaceParamCount,
                pscalPlainName(interfaceName),
                recordParamCount);
        compiler_had_error = true;
        free(ifaceParams);
        free(recordParams);
        return false;
    }

    bool success = true;
    for (int i = 0; success && i < ifaceParamCount; i++) {
        AST* ifaceGroup = ifaceParams[i].group;
        AST* recordGroup = recordParams[i].group;

        if (!ifaceGroup || !recordGroup) {
            fprintf(stderr,
                    "%s: Compiler Error: Internal error validating parameter %d for method '%s'.\n",
                    pscalLineName(line),
                    i + 1,
                    pscalPlainName(ifaceMethod->token && ifaceMethod->token->value ? ifaceMethod->token->value : "<anonymous>"));
            compiler_had_error = true;
            success = false;
            break;
        }

        if ((ifaceGroup->by_ref ? 1 : 0) != (recordGroup->by_ref ? 1 : 0)) {
            fprintf(stderr,
                    "%s: Compiler Error: Parameter %d of method '%s' on record '%s' must %sbe VAR to satisfy interface '%s'.\n",
                    pscalLineName(line),
                    i + 1,
                    pscalPlainName(ifaceMethod->token && ifaceMethod->token->value ? ifaceMethod->token->value : "<anonymous>"),
                    pscalPlainName(recordName),
                    ifaceGroup->by_ref ? "" : "not ",
                    pscalPlainName(interfaceName));
            compiler_had_error = true;
            success = false;
            break;
        }

        AST* ifaceType = ifaceGroup->type_def ? ifaceGroup->type_def : ifaceGroup->right;
        AST* recordType = recordGroup->type_def ? recordGroup->type_def : recordGroup->right;
        if (!compareTypeNodes(ifaceType, recordType)) {
            const char* expected = ifaceType ? varTypeToString(ifaceType->var_type) : "UNKNOWN";
            const char* got = recordType ? varTypeToString(recordType->var_type) : "UNKNOWN";
            fprintf(stderr,
                    "%s: Compiler Error: Parameter %d of method '%s' on record '%s' must be type %s to satisfy interface '%s' (found %s).\n",
                    pscalLineName(line),
                    i + 1,
                    pscalPlainName(ifaceMethod->token && ifaceMethod->token->value ? ifaceMethod->token->value : "<anonymous>"),
                    pscalPlainName(recordName),
                    expected,
                    pscalPlainName(interfaceName),
                    got);
            compiler_had_error = true;
            success = false;
            break;
        }
    }

    if (success && ifaceMethod->type == AST_FUNCTION_DECL) {
        AST* ifaceReturn = ifaceMethod->right;
        AST* recordReturn = recordMethod->right;
        if (!compareTypeNodes(ifaceReturn, recordReturn)) {
            const char* expected = ifaceReturn ? varTypeToString(ifaceReturn->var_type) : "UNKNOWN";
            const char* got = recordReturn ? varTypeToString(recordReturn->var_type) : "UNKNOWN";
            fprintf(stderr,
                    "%s: Compiler Error: Function '%s' on record '%s' must return %s to satisfy interface '%s' (found %s).\n",
                    pscalLineName(line),
                    pscalPlainName(ifaceMethod->token && ifaceMethod->token->value ? ifaceMethod->token->value : "<anonymous>"),
                    pscalPlainName(recordName),
                    expected,
                    pscalPlainName(interfaceName),
                    got);
            compiler_had_error = true;
            success = false;
        }
    }

    free(ifaceParams);
    free(recordParams);
    return success;
}

static void propagateMethodSlotToSymbol(AST* recordType, AST* methodNode, int slot) {
    if (!recordType || !methodNode || slot < 0 || !methodNode->token || !methodNode->token->value) {
        return;
    }

    const char* recordName = getReadableTypeName(recordType);
    const char* methodName = methodNode->token->value;
    char qualified[MAX_SYMBOL_LENGTH * 2 + 2];
    snprintf(qualified, sizeof(qualified), "%s.%s", recordName, methodName);

    char lowered[MAX_SYMBOL_LENGTH * 2 + 2];
    strncpy(lowered, qualified, sizeof(lowered) - 1);
    lowered[sizeof(lowered) - 1] = '\0';
    toLowerString(lowered);

    Symbol* sym = lookupProcedure(lowered);
    if (sym && sym->is_alias && sym->real_symbol) {
        sym = sym->real_symbol;
    }
    if (sym && sym->type_def) {
        sym->type_def->i_val = slot;
    }
}

typedef struct {
    AST* interfaceMethod;
    AST* recordMethod;
} InterfaceMethodMatch;

static bool validateInterfaceImplementation(AST* recordType, AST* interfaceType, int line) {
    interfaceType = resolveInterfaceAST(interfaceType);
    recordType = resolveRecordAST(recordType);

    if (!interfaceType || !recordType) {
        fprintf(stderr, "%s: Compiler Error: Invalid interface or record type in cast.\n", pscalLineName(line));
        compiler_had_error = true;
        return false;
    }

    AST** ifaceMethods = NULL;
    int methodCount = 0;
    int methodCapacity = 0;
    if (!collectInterfaceMethods(interfaceType, &ifaceMethods, &methodCount, &methodCapacity, 0)) {
        free(ifaceMethods);
        return false;
    }

    if (compiler_had_error) {
        free(ifaceMethods);
        return false;
    }

    if (methodCount == 0) {
        interfaceType->i_val = 1;
        free(ifaceMethods);
        return true;
    }

    InterfaceMethodMatch* matches = calloc((size_t)methodCount, sizeof(InterfaceMethodMatch));
    if (!matches) {
        fprintf(stderr, "Compiler error: Out of memory validating interface methods.\n");
        compiler_had_error = true;
        free(ifaceMethods);
        return false;
    }

    const char* interfaceName = getReadableTypeName(interfaceType);
    const char* recordName = getReadableTypeName(recordType);

    bool success = true;
    for (int i = 0; success && i < methodCount; i++) {
        AST* ifaceMethod = ifaceMethods[i];
        const char* methodName = (ifaceMethod && ifaceMethod->token) ? ifaceMethod->token->value : NULL;
        if (!ifaceMethod || !methodName) {
            fprintf(stderr, "%s: Compiler Error: Interface method missing name during validation.\n", pscalLineName(line));
            compiler_had_error = true;
            success = false;
            break;
        }

        AST* recordMethod = findRecordMethodInHierarchy(recordType, methodName);
        if (!recordMethod) {
            fprintf(stderr,
                    "%s: Compiler Error: Record '%s' is missing virtual method '%s' required by interface '%s'.\n",
                    pscalLineName(line),
                    pscalPlainName(recordName),
                    pscalPlainName(methodName),
                    pscalPlainName(interfaceName));
            compiler_had_error = true;
            success = false;
            break;
        }

        if (!recordMethod->is_virtual) {
            fprintf(stderr,
                    "%s: Compiler Error: Method '%s' on record '%s' must be declared virtual to satisfy interface '%s'.\n",
                    pscalLineName(line),
                    pscalPlainName(methodName),
                    pscalPlainName(recordName),
                    pscalPlainName(interfaceName));
            compiler_had_error = true;
            success = false;
            break;
        }

        if (!compareMethodSignatures(ifaceMethod, recordMethod, recordName, interfaceName, line)) {
            success = false;
            break;
        }

        matches[i].interfaceMethod = ifaceMethod;
        matches[i].recordMethod = recordMethod;
    }

    if (success) {
        for (int i = 0; i < methodCount; i++) {
            AST* ifaceMethod = matches[i].interfaceMethod;
            AST* recordMethod = matches[i].recordMethod;
            ifaceMethod->i_val = i;
            if (ifaceMethod->parent && ifaceMethod->parent->type == AST_INTERFACE) {
                ifaceMethod->parent->i_val = 1;
            }
            if (recordMethod) {
                recordMethod->i_val = i;
                propagateMethodSlotToSymbol(recordType, recordMethod, i);
            }
        }
        interfaceType->i_val = 1;
    }

    free(matches);
    free(ifaceMethods);
    return success;
}

static void emitInterfaceBoxingCall(BytecodeChunk* chunk,
                                    AST* recordType,
                                    AST* interfaceType,
                                    const char* fallbackInterfaceName,
                                    int line) {
    if (!chunk || !recordType || !interfaceType) {
        return;
    }

    emitConstant(chunk, addNilConstant(chunk), line);
    writeBytecodeChunk(chunk, SWAP, line);

    const char* className = getTypeNameFromAST(recordType);
    if ((!className || className[0] == '\0') && recordType->token && recordType->token->value) {
        className = recordType->token->value;
    }
    if (!className) {
        className = "";
    }
    int classNameIndex = addStringConstant(chunk, className);
    emitConstant(chunk, classNameIndex, line);

    const char* ifaceName = getTypeNameFromAST(interfaceType);
    if ((!ifaceName || ifaceName[0] == '\0') && interfaceType->token && interfaceType->token->value) {
        ifaceName = interfaceType->token->value;
    }
    if ((!ifaceName || ifaceName[0] == '\0') && fallbackInterfaceName) {
        ifaceName = fallbackInterfaceName;
    }
    if (!ifaceName) {
        ifaceName = "";
    }
    int ifaceNameIndex = addStringConstant(chunk, ifaceName);
    emitConstant(chunk, ifaceNameIndex, line);

    writeBytecodeChunk(chunk, CALL_HOST, line);
    writeBytecodeChunk(chunk, (uint8_t)HOST_FN_BOX_INTERFACE, line);
}
static InterfaceBoxingResult autoBoxInterfaceValue(AST* interfaceAst,
                                                   AST* valueExpr,
                                                   BytecodeChunk* chunk,
                                                   int line,
                                                   const char* contextName,
                                                   bool recoverWithNil,
                                                   bool strictRecord) {
    if (!interfaceAst || !valueExpr || !chunk) {
        return INTERFACE_BOX_NOT_NEEDED;
    }

    if (valueExpr->var_type == TYPE_INTERFACE || getInterfaceTypeFromExpression(valueExpr)) {
        return INTERFACE_BOX_NOT_NEEDED;
    }

    AST* interfaceType = resolveInterfaceAST(interfaceAst);
    if (!interfaceType) {
        return INTERFACE_BOX_NOT_NEEDED;
    }

    AST* recordType = getRecordTypeFromExpr(valueExpr);
    recordType = resolveRecordAST(recordType);
    if ((!recordType || recordType->type != AST_RECORD_TYPE)) {
        if (strictRecord) {
            const char* ifaceName = getReadableTypeName(interfaceType);
            fprintf(stderr,
                    "%s: Compiler Error: Expression cannot be converted to interface '%s'.\n",
                    pscalLineName(line),
                    pscalPlainName(ifaceName));
            compiler_had_error = true;
            if (recoverWithNil) {
                writeBytecodeChunk(chunk, POP, line);
                emitConstant(chunk, addNilConstant(chunk), line);
            }
            return INTERFACE_BOX_FAILED;
        }
        return INTERFACE_BOX_NOT_NEEDED;
    }

    if (!recordTypeHasVTable(recordType)) {
        const char* ifaceName = getReadableTypeName(interfaceType);
        const char* recordName = getReadableTypeName(recordType);
        fprintf(stderr,
                "%s: Compiler Error: Only class records with virtual methods can be assigned to interface '%s' (record '%s').\n",
                pscalLineName(line),
                pscalPlainName(ifaceName),
                pscalPlainName(recordName));
        compiler_had_error = true;
        if (recoverWithNil) {
            writeBytecodeChunk(chunk, POP, line);
            emitConstant(chunk, addNilConstant(chunk), line);
        }
        return INTERFACE_BOX_FAILED;
    }

    if (!validateInterfaceImplementation(recordType, interfaceType, line)) {
        if (recoverWithNil) {
            writeBytecodeChunk(chunk, POP, line);
            emitConstant(chunk, addNilConstant(chunk), line);
        }
        return INTERFACE_BOX_FAILED;
    }

    emitInterfaceBoxingCall(chunk, recordType, interfaceType, contextName, line);
    return INTERFACE_BOX_DONE;
}

static InterfaceBoxingResult maybeAutoBoxInterfaceForExpression(AST* targetExpr,
                                                                AST* valueExpr,
                                                                BytecodeChunk* chunk,
                                                                int line,
                                                                bool recoverWithNil) {
    if (!targetExpr) {
        return INTERFACE_BOX_NOT_NEEDED;
    }
    AST* interfaceType = getInterfaceTypeFromExpression(targetExpr);
    if (!interfaceType) {
        return INTERFACE_BOX_NOT_NEEDED;
    }
    const char* fallback = getReadableTypeName(interfaceType);
    return autoBoxInterfaceValue(interfaceType, valueExpr, chunk, line, fallback, recoverWithNil, false);
}

static InterfaceBoxingResult maybeAutoBoxInterfaceForType(AST* interfaceType,
                                                          AST* valueExpr,
                                                          BytecodeChunk* chunk,
                                                          int line,
                                                          bool recoverWithNil,
                                                          bool strictRecord) {
    if (!interfaceType) {
        return INTERFACE_BOX_NOT_NEEDED;
    }
    AST* resolved = resolveInterfaceAST(interfaceType);
    if (!resolved) {
        return INTERFACE_BOX_NOT_NEEDED;
    }
    const char* fallback = getReadableTypeName(resolved);
    return autoBoxInterfaceValue(resolved, valueExpr, chunk, line, fallback, recoverWithNil, strictRecord);
}

static AST* getParameterTypeAST(AST* param_node) {
    if (!param_node) {
        return NULL;
    }
    if (param_node->type_def) {
        return param_node->type_def;
    }
    if (param_node->right) {
        return param_node->right;
    }
    AST* parent = param_node->parent;
    if (parent && parent->type == AST_VAR_DECL) {
        if (parent->type_def) {
            return parent->type_def;
        }
        if (parent->right) {
            return parent->right;
        }
        return parent;
    }
    return param_node;
}

static AST* getInterfaceASTForParam(AST* param_node, AST* param_type) {
    if (param_type) {
        AST* candidate = resolveInterfaceAST(param_type);
        if (candidate) {
            return candidate;
        }
    }

    if (param_node) {
        AST* candidate = resolveInterfaceAST(param_node);
        if (candidate) {
            return candidate;
        }
        if (param_node->type_def) {
            candidate = resolveInterfaceAST(param_node->type_def);
            if (candidate) {
                return candidate;
            }
        }
        if (param_node->right) {
            candidate = resolveInterfaceAST(param_node->right);
            if (candidate) {
                return candidate;
            }
        }
        AST* parent = param_node->parent;
        if (parent) {
            candidate = resolveInterfaceAST(parent);
            if (candidate) {
                return candidate;
            }
            if (parent->type_def) {
                candidate = resolveInterfaceAST(parent->type_def);
                if (candidate) {
                    return candidate;
                }
            }
            if (parent->right) {
                candidate = resolveInterfaceAST(parent->right);
                if (candidate) {
                    return candidate;
                }
            }
        }
    }
    return NULL;
}

static bool isInterfaceParameterNode(AST* param_node, AST* param_type) {
    if ((param_type && param_type->var_type == TYPE_INTERFACE) ||
        (param_node && param_node->var_type == TYPE_INTERFACE) ||
        (param_node && param_node->parent && param_node->parent->var_type == TYPE_INTERFACE)) {
        return true;
    }
    return getInterfaceASTForParam(param_node, param_type) != NULL;
}

static bool ensureInterfaceMethodLayout(AST* interfaceType) {
    interfaceType = resolveInterfaceAST(interfaceType);
    if (!interfaceType || interfaceType->var_type != TYPE_INTERFACE) {
        return false;
    }

    if (interfaceType->i_val != 0) {
        return true;
    }

    AST** ifaceMethods = NULL;
    int methodCount = 0;
    int methodCapacity = 0;
    if (!collectInterfaceMethods(interfaceType, &ifaceMethods, &methodCount, &methodCapacity, 0)) {
        free(ifaceMethods);
        return false;
    }

    for (int i = 0; i < methodCount; i++) {
        AST* method = ifaceMethods[i];
        if (!method) {
            continue;
        }
        method->i_val = i;
        if (method->parent && method->parent->type == AST_INTERFACE) {
            method->parent->i_val = 1;
        }
    }

    interfaceType->i_val = 1;
    free(ifaceMethods);
    return compilerSucceeded();
}

static int ensureInterfaceMethodSlot(AST* interfaceType, const char* methodName) {
    interfaceType = resolveInterfaceAST(interfaceType);
    if (!interfaceType || astNoRoomFor(interfaceType) || interfaceType->var_type != TYPE_INTERFACE || !methodName) {
        return -1;
    }

    if (!ensureInterfaceMethodLayout(interfaceType)) {
        return -1;
    }

    for (int i = 0; i < interfaceType->child_count; i++) {
        AST* child = interfaceType->children[i];
        if (!child) continue;
        if ((child->type == AST_PROCEDURE_DECL || child->type == AST_FUNCTION_DECL) &&
            child->token && child->token->value &&
            strcasecmp(child->token->value, methodName) == 0) {
            if (child->i_val >= 0) {
                return child->i_val;
            }
        }
    }

    if (interfaceType->extra) {
        AST* baseList = interfaceType->extra;
        if (baseList->type == AST_LIST) {
            for (int i = 0; i < baseList->child_count; i++) {
                int slot = ensureInterfaceMethodSlot(baseList->children[i], methodName);
                if (slot >= 0) {
                    return slot;
                }
            }
        } else {
            return ensureInterfaceMethodSlot(baseList, methodName);
        }
    }

    return -1;
}

static AST* findInterfaceMethodDecl(AST* interfaceType, const char* methodName) {
    interfaceType = resolveInterfaceAST(interfaceType);
    if (!interfaceType || astNoRoomFor(interfaceType) || interfaceType->var_type != TYPE_INTERFACE || !methodName) {
        return NULL;
    }

    ensureInterfaceMethodLayout(interfaceType);

    for (int i = 0; i < interfaceType->child_count; i++) {
        AST* child = interfaceType->children[i];
        if (!child) continue;
        if ((child->type == AST_PROCEDURE_DECL || child->type == AST_FUNCTION_DECL) &&
            child->token && child->token->value &&
            strcasecmp(child->token->value, methodName) == 0) {
            return child;
        }
    }

    if (interfaceType->extra) {
        AST* baseList = interfaceType->extra;
        if (baseList->type == AST_LIST) {
            for (int i = 0; i < baseList->child_count; i++) {
                AST* found = findInterfaceMethodDecl(baseList->children[i], methodName);
                if (found) {
                    return found;
                }
            }
        } else {
            return findInterfaceMethodDecl(baseList, methodName);
        }
    }

    return NULL;
}

// --- Object layout helpers -------------------------------------------------

static bool recordUsesExplicitFieldSlots(AST* recordType) {
    recordType = resolveTypeAlias(recordType);
    return recordType && recordType->type == AST_RECORD_TYPE && recordType->i_val > 0;
}

static void emitEmptyArrayLiteralForType(AST* targetType, BytecodeChunk* chunk, int line) {
    AST* resolvedType = resolveTypeAlias(targetType);
    AST* elementTypeNode = NULL;
    VarType elementType = TYPE_UNKNOWN;
    Value emptyArray;
    int constIdx;

    if (resolvedType && resolvedType->type == AST_TYPE_DECL && resolvedType->left) {
        resolvedType = resolveTypeAlias(resolvedType->left);
    }
    if (resolvedType && resolvedType->type == AST_VAR_DECL && resolvedType->right) {
        resolvedType = resolveTypeAlias(resolvedType->right);
    }
    if (frontendIsPascal() && resolvedType && resolvedType->type == AST_ARRAY_TYPE && resolvedType->child_count == 0) {
        emitDefaultValue(chunk, TYPE_ARRAY, resolvedType, line);
        return;
    }
    if (resolvedType && resolvedType->type == AST_ARRAY_TYPE) {
        elementTypeNode = resolveTypeAlias(resolvedType->right);
        if (!elementTypeNode) {
            elementTypeNode = resolvedType->right;
        }
        if (elementTypeNode) {
            elementType = elementTypeNode->var_type;
        }
    }

    emptyArray = makeEmptyArray(elementType, elementTypeNode);
    constIdx = addConstantToChunk(chunk, &emptyArray);
    freeValue(&emptyArray);
    emitConstant(chunk, constIdx, line);
}

// True if `element` is something evaluateCompileTimeValue can actually fold
// (a literal, a compiler constant/enum reference, a foldable unary op, ...)
// rather than falling through to its `default: return makeVoid();` case.
// Used to catch primitive-typed elements (bare variables, expressions,
// function-call results) that would otherwise silently become TYPE_VOID in
// a "compile-time constant" array literal (pscal-core#4) -- the pointer/
// record check below only ever caught this for object-typed elements.
static bool arrayLiteralElementIsCompileTimeConstant(AST* element) {
    if (!element) return true;
    Value v = evaluateCompileTimeValue(element);
    bool isConstant = (VALUE_TYPE(v) != TYPE_VOID && VALUE_TYPE(v) != TYPE_UNKNOWN);
    freeValue(&v);
    return isConstant;
}

// A non-empty array literal whose elements are heap objects (class/record
// pointers) cannot be materialized as a compile-time constant: `new T {...}`
// and references to runtime variables are not compile-time evaluable, so the
// constant path would store void/garbage and the elements would lose their
// pointer-to-record identity. Detect that case so it can be built at runtime.
static bool arrayLiteralRequiresRuntimeInit(AST* arrayLiteral) {
    if (!arrayLiteral) return false;
    for (int i = 0; i < arrayLiteral->child_count; i++) {
        AST* el = arrayLiteral->children[i];
        if (!el) continue;
        if (el->var_type == TYPE_POINTER || el->var_type == TYPE_RECORD) {
            return true;
        }
        if (el->type == AST_NEW) {
            return true;
        }
        if (!arrayLiteralElementIsCompileTimeConstant(el)) {
            return true;
        }
    }
    return false;
}

// Determine the element VarType / type AST for an object-array literal by
// scanning the literal's elements for the first one carrying usable type info.
static VarType resolveArrayLiteralElementType(AST* arrayLiteral, AST** out_type_node) {
    if (out_type_node) *out_type_node = NULL;
    VarType elemType = TYPE_VOID;
    for (int i = 0; i < arrayLiteral->child_count; i++) {
        AST* el = arrayLiteral->children[i];
        if (!el) continue;
        /* Aether: a character of a Text (`[t[1], "word"]`) is a Text. The read comes
         * typed as a pointer to Text's internal type, so the list was one of
         * pointers, and only that type's node, which the bytecode cache does not
         * keep, turned the character into a Text: from the cache or a bundle the
         * list held the character and the next longer Text stopped ("Cannot assign
         * multi-character string to WIDECHAR"). */
        if (frontendIsAether() && el->type == AST_ARRAY_ACCESS && el->left &&
            isPascalStringType(el->left->var_type)) {
            elemType = TYPE_UNICODE_STRING;
            break;
        }
        if (el->var_type != TYPE_VOID && el->var_type != TYPE_UNKNOWN) {
            elemType = el->var_type;
            if (out_type_node) {
                if (el->type_def) {
                    *out_type_node = el->type_def;
                } else if (el->type == AST_NEW && el->token && el->token->value) {
                    char lowerName[MAX_SYMBOL_LENGTH];
                    strncpy(lowerName, el->token->value, sizeof(lowerName) - 1);
                    lowerName[sizeof(lowerName) - 1] = '\0';
                    toLowerString(lowerName);
                    *out_type_node = lookupType(lowerName);
                }
            }
            break;
        }
    }
    /* Aether has no character type: a list that starts with one character ("é", t[0],
     * chr(65)) is a list of Texts. As a list of characters it stopped on a longer Text
     * ("Cannot assign multi-character string to WIDECHAR"), and after a chr it held
     * another character for a non-ASCII one. */
    if (frontendIsAether() && isPascalCharType(elemType)) {
        elemType = TYPE_UNICODE_STRING;
        if (out_type_node) *out_type_node = NULL;
    }
    if (elemType == TYPE_VOID) {
        // Best effort: object literals always lower to pointers.
        elemType = TYPE_POINTER;
    }
    return elemType;
}

// Build a non-empty array literal whose elements must be evaluated at runtime
// (e.g. arrays of `new`-constructed objects). Stores the array in a scratch
// local, fills each slot with a full r-value evaluation of the element (so
// heap objects keep their pointer identity), and leaves the finished array on
// the stack. Mirrors the working append path (setlength + indexed store).
// Requires a function-compiler context for the scratch local; returns false so
// the caller can fall back to the constant path otherwise.
// Shared core of emitArrayLiteralRuntime: builds an array of the given
// element type/bounds in a scratch local, fills every slot with a full
// r-value evaluation of its literal element (so heap objects keep their
// pointer identity and non-constant primitive elements -- bare variables,
// expressions, call results -- get their real value instead of silently
// becoming TYPE_VOID, pscal-core#4), and leaves the finished array on the
// stack. Takes the element type/bounds explicitly so callers that already
// know the array's *declared* type (e.g. a `let x: Int[] = [...]` local's
// own type annotation) can use that instead of inferring it from the
// literal's own elements, which can disagree (e.g. an Aether integer
// literal's compile-time-value type vs. the declared element's runtime
// type) and previously corrupted the array.
static bool emitArrayLiteralRuntimeInto(AST* arrayLiteral, Value arrVal, BytecodeChunk* chunk, int line) {
    if (!current_function_compiler) {
        freeValue(&arrVal);
        return false;
    }

    int count = arrayLiteral->child_count;

    // Reserve a scratch local slot to hold the array while we fill it.
    int slot = current_function_compiler->local_count;
    addLocal(current_function_compiler, "__array_literal_tmp", line, false);
    if (current_function_compiler->local_count <= slot) {
        freeValue(&arrVal);
        return false; // addLocal failed (e.g. too many locals)
    }

    // This slot number is reused across sibling lexical scopes within the
    // same function (each scope's local_count resets to its starting value
    // on exit, so a later scope's own scratch/named local can land on the
    // exact same physical slot a prior, differently-typed sibling used).
    // Unlike a named `let`, this scratch local has no declaration-time
    // RESET_LOCAL/INIT_LOCAL_* of its own, so the slot's stale runtime type
    // tag (e.g. Int, left behind by an unrelated intlike local that
    // previously occupied this slot) survives into this array-literal's
    // first write here. SET_LOCAL's runtime type check treats "already
    // holds an intlike value" as "must stay intlike", so writing an array
    // into a recycled intlike slot spuriously fails with "Type mismatch:
    // Cannot assign ARRAY to integer." RESET_LOCAL clears the slot to Nil
    // first so SET_LOCAL takes its untyped/general path instead.
    noteLocalSlotUse(current_function_compiler, slot);
    emitLocalOp(chunk, RESET_LOCAL, slot, line);

    // Store the backing array, its elements at their default values, into the
    // scratch local.
    int constIdx = addConstantToChunk(chunk, &arrVal);
    freeValue(&arrVal);
    emitConstant(chunk, constIdx, line);
    noteLocalSlotUse(current_function_compiler, slot);
    emitLocalOp(chunk, SET_LOCAL, slot, line);

    // Fill each element at runtime:  arr[i] := <element i>
    for (int i = 0; i < count; i++) {
        AST* element = arrayLiteral->children[i];
        int elem_line = element ? getLine(element) : line;

        // The array's address, then that of the i-th element it holds, in
        // whatever number of dimensions.
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, GET_LOCAL_ADDRESS, slot, elem_line);
        writeBytecodeChunk(chunk, GET_ELEMENT_ADDRESS_CONST, elem_line);
        emitInt32(chunk, (uint32_t)i, elem_line);

        // Evaluate the element with full r-value semantics and store it.
        compileRValue(element, chunk, elem_line);
        writeBytecodeChunk(chunk, SET_INDIRECT, elem_line);
    }

    // Leave the finished array on the stack as the literal's value.
    noteLocalSlotUse(current_function_compiler, slot);
    emitLocalOp(chunk, GET_LOCAL, slot, line);
    return true;
}

static bool emitArrayLiteralRuntime(AST* arrayLiteral, BytecodeChunk* chunk, int line) {
    AST* elemTypeNode = NULL;
    VarType elemType = resolveArrayLiteralElementType(arrayLiteral, &elemTypeNode);
    int lower = 0;
    int upper = arrayLiteral->child_count - 1;
    return emitArrayLiteralRuntimeInto(arrayLiteral, makeArrayND(1, &lower, &upper, elemType, elemTypeNode), chunk,
                                       line);
}

/* A global's array literal whose elements are not all compile-time values
 * (`let rs: R[] = [new R { v: 1 }];`, `[[1, 2], [3, 4]]`, `[two(), 3]`). At
 * global scope there is no function compiler, so compileRValue folded it into a
 * constant whose such elements were VOID: `rs[0].v` stopped with "Cannot access
 * field on a non-record/non-pointer type" and `grid[1][0]` with
 * INDEX-NOT-ARRAY (a model tester, 2026-12-02). Built the way
 * emitArrayLiteralRuntimeInto builds a local one, with the global's own
 * slot as the scratch: store the backing array, then write each element
 * through the global's element address. Leaves nothing on the stack. */
static void emitGlobalArrayLiteralRuntime(AST* arrayLiteral, int name_idx, BytecodeChunk* chunk,
                                          int line) {
    AST* elemTypeNode = NULL;
    VarType elemType = resolveArrayLiteralElementType(arrayLiteral, &elemTypeNode);
    int lower = 0;
    int upper = arrayLiteral->child_count - 1;
    fillGlobalArray(arrayLiteral, makeArrayND(1, &lower, &upper, elemType, elemTypeNode), name_idx, chunk, line);
}

/* The global gets `array`, and then each value of the literal in its place. */
static void fillGlobalArray(AST* arrayLiteral, Value array, int name_idx, BytecodeChunk* chunk, int line) {
    int constIdx = addConstantToChunk(chunk, &array);
    freeValue(&array);
    emitConstant(chunk, constIdx, line);
    emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, name_idx, line);
    for (int i = 0; i < arrayLiteral->child_count; i++) {
        AST* element = arrayLiteral->children[i];
        int elem_line = element ? getLine(element) : line;
        emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS, name_idx, elem_line);
        writeBytecodeChunk(chunk, GET_ELEMENT_ADDRESS_CONST, elem_line);
        emitInt32(chunk, (uint32_t)i, elem_line);
        compileRValue(element, chunk, elem_line);
        writeBytecodeChunk(chunk, SET_INDIRECT, elem_line);
    }
}

/* The same literal as a value at global scope, not a global's initializer (`f([n])`,
 * `[n] == [4]` in a top-level `fx`): folded into a constant its elements were VOID, so
 * `f([n])` printed <VOID_TYPE> and `f([new K { n: 4 }])` stopped. The scratch is a
 * hidden global, named by its place in the code. */
static bool emitTopLevelArrayLiteral(AST* arrayLiteral, BytecodeChunk* chunk, int line) {
    AST* elemTypeNode = NULL;
    VarType elemType = resolveArrayLiteralElementType(arrayLiteral, &elemTypeNode);
    char name[64];
    snprintf(name, sizeof(name), "__array_literal_%d", chunk->count);
    int name_idx = addStringConstant(chunk, name);
    emitDefineGlobal(chunk, name_idx, line);
    writeBytecodeChunk(chunk, (uint8_t)TYPE_ARRAY, line);
    writeBytecodeChunk(chunk, 0, line); /* a list: no fixed bounds */
    writeBytecodeChunk(chunk, (uint8_t)elemType, line);
    emitConstantIndex16(chunk, addStringConstant(chunk, ensureSerializableTypeName(elemTypeNode)), line);
    emitGlobalArrayLiteralRuntime(arrayLiteral, name_idx, chunk, line);
    emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT, name_idx, line);
    return true;
}

static bool emitArrayLiteralConstant(AST* arrayLiteral, BytecodeChunk* chunk, int line) {
    if (!arrayLiteral || arrayLiteral->type != AST_ARRAY_LITERAL) {
        return false;
    }

    if (arrayLiteral->child_count == 0) {
        Value emptyArray = makeEmptyArray(TYPE_UNKNOWN, NULL);
        int constIdx = addConstantToChunk(chunk, &emptyArray);
        freeValue(&emptyArray);
        emitConstant(chunk, constIdx, line);
        return true;
    }

    // Arrays of heap objects/records must be constructed at runtime so the
    // elements retain their pointer-to-record nature (the compile-time constant
    // path can only hold values it can evaluate now, which objects are not).
    if (current_function_compiler && arrayLiteralRequiresRuntimeInit(arrayLiteral)) {
        return emitArrayLiteralRuntime(arrayLiteral, chunk, line);
    }
    /* Max([x, 7]) in the main program has a variable in it. */
    if (!current_function_compiler && arrayLiteralRequiresRuntimeInit(arrayLiteral)) {
        return emitTopLevelArrayLiteral(arrayLiteral, chunk, line);
    }

    int lower = 0;
    int upper = arrayLiteral->child_count - 1;
    Value first = evaluateCompileTimeValue(arrayLiteral->children[0]);
    VarType elementType = first.type;
    if (frontendIsAether() && isPascalCharType(elementType)) elementType = TYPE_UNICODE_STRING;
    Value arrVal = makeArrayND(1, &lower, &upper, elementType, NULL);

    if (!populateCompileTimeArrayLiteral(&arrVal, arrayLiteral, line)) {
        freeValue(&first);
        freeValue(&arrVal);
        return false;
    }

    freeValue(&first);
    int constIdx = addConstantToChunk(chunk, &arrVal);
    freeValue(&arrVal);
    emitConstant(chunk, constIdx, line);
    return true;
}

static int getLocalRecordFieldCount(AST* recordType) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType || recordType->type != AST_RECORD_TYPE) return 0;

    if (recordUsesExplicitFieldSlots(recordType)) {
        return recordType->i_val;
    }

    int count = 0;
    for (int i = 0; i < recordType->child_count; i++) {
        AST* decl = recordType->children[i];
        if (!decl) continue;
        if (decl->type == AST_VAR_DECL) {
            count += decl->child_count; // each child is a field name
        } else if (decl->token && decl->type != AST_PROCEDURE_DECL && decl->type != AST_FUNCTION_DECL) {
            // Some passes may have flattened fields directly into the record.
            count++;
        }
    }

    return count;
}

// Recursively count physical storage slots in a record, including inherited ones.
static int getRecordFieldCount(AST* recordType) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType || recordType->type != AST_RECORD_TYPE) return 0;

    int count = getLocalRecordFieldCount(recordType);
    if (recordType->extra && recordType->extra->token && recordType->extra->token->value) {
        AST* parent = lookupType(recordType->extra->token->value);
        count += getRecordFieldCount(parent);
    }
    return count;
}

/* The front ends whose names don't differ by case fold them while they read a program; Rea keeps them as written. */
static bool sameFieldName(const char* a, const char* b) {
    return (frontendIsRea() ? strcasecmp(a, b) : strcmp(a, b)) == 0;
}

// Retrieve zero-based offset of a field within a record hierarchy.
static int getRecordFieldOffset(AST* recordType, const char* fieldName) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType || astNoRoomFor(recordType) || recordType->type != AST_RECORD_TYPE || !fieldName) return -1;

    int parentCount = 0;
    if (recordType->extra && recordType->extra->token && recordType->extra->token->value) {
        AST* parent = lookupType(recordType->extra->token->value);
        int parentOffset = getRecordFieldOffset(parent, fieldName);
        if (parentOffset != -1) return parentOffset;
        parentCount = getRecordFieldCount(parent);
    }

    int offset = parentCount;
    bool useExplicitSlots = recordUsesExplicitFieldSlots(recordType);
    for (int i = 0; i < recordType->child_count; i++) {
        AST* decl = recordType->children[i];
        if (!decl) continue;
        if (decl->type == AST_VAR_DECL) {
            for (int j = 0; j < decl->child_count; j++) {
                AST* var = decl->children[j];
                if (var && var->token && sameFieldName(var->token->value, fieldName)) {
                    return useExplicitSlots ? (parentCount + var->i_val) : offset;
                }
                if (!useExplicitSlots) {
                    offset++;
                }
            }
        } else if (decl->token && decl->type != AST_PROCEDURE_DECL && decl->type != AST_FUNCTION_DECL) {
            if (sameFieldName(decl->token->value, fieldName)) {
                return offset;
            }
            offset++;
        }
    }
    return -1;
}

// Find a record type in the global type table that defines the given field.
static AST* findRecordTypeByFieldName(const char* fieldName) {
    if (!fieldName) return NULL;
    for (TypeEntry* entry = type_table; entry; entry = entry->next) {
        AST* rec = resolveTypeAlias(entry->typeAST);
        if (!rec || rec->type != AST_RECORD_TYPE) continue;
        int offset = getRecordFieldOffset(rec, fieldName);
        if (offset >= 0) return rec;
        // Case-insensitive scan
        for (int i = 0; i < rec->child_count; i++) {
            AST* decl = rec->children[i];
            if (!decl) continue;
            if (decl->type == AST_VAR_DECL) {
                for (int j = 0; j < decl->child_count; j++) {
                    AST* var = decl->children[j];
                    if (var && var->token && strcasecmp(var->token->value, fieldName) == 0) {
                        return rec;
                    }
                }
            } else if (decl->token && decl->type != AST_PROCEDURE_DECL && decl->type != AST_FUNCTION_DECL) {
                if (strcasecmp(decl->token->value, fieldName) == 0) return rec;
            }
        }
    }
    return NULL;
}

// Emit initialization code for array fields within a record/class.
// Assumes the object instance is on top of the VM stack.
static void emitArrayFieldInitializers(AST* recordType, BytecodeChunk* chunk, int line) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType || astNoRoomFor(recordType) || recordType->type != AST_RECORD_TYPE) return;
    int hidden = slotsBeforeFields(recordType);

    if (recordType->extra && recordType->extra->token && recordType->extra->token->value) {
        AST* parent = lookupType(recordType->extra->token->value);
        emitArrayFieldInitializers(parent, chunk, line);
    }

    for (int i = 0; i < recordType->child_count; i++) {
        AST* decl = recordType->children[i];
        if (!decl || decl->type != AST_VAR_DECL) continue;

        AST* type_node = decl->right;
        AST* actual_type = type_node;
        if (actual_type && actual_type->type == AST_TYPE_REFERENCE) {
            AST* resolved = lookupType(actual_type->token->value);
            if (resolved) actual_type = resolved;
        }

        if (actual_type && actual_type->type == AST_ARRAY_TYPE) {
            int dim_count = actual_type->child_count;
            for (int j = 0; j < decl->child_count; j++) {
                AST* varNode = decl->children[j];
                if (!varNode || !varNode->token) continue;
                int offset = getRecordFieldOffset(recordType, varNode->token->value);
                if (offset < 0) continue;
                offset += hidden;
                writeBytecodeChunk(chunk, offset > 0xFF ? INIT_FIELD_ARRAY16 : INIT_FIELD_ARRAY, line);
                if (offset > 0xFF) emitShort(chunk, (uint16_t)offset, line);
                else writeBytecodeChunk(chunk, (uint8_t)offset, line);
                writeBytecodeChunk(chunk, (uint8_t)dim_count, line);
                for (int d = 0; d < dim_count; d++) {
                    AST* sub = actual_type->children[d];
                    if (sub && sub->type == AST_SUBRANGE) {
                        Value low_v = evaluateCompileTimeValue(sub->left);
                        Value high_v = evaluateCompileTimeValue(sub->right);
                        int lb = isIntlikeType(low_v.type) ? (int)AS_INTEGER(low_v) : 0;
                        int ub = isIntlikeType(high_v.type) ? (int)AS_INTEGER(high_v) : -1;
                        emitConstantIndex16(chunk, addIntConstant(chunk, lb), line);
                        emitConstantIndex16(chunk, addIntConstant(chunk, ub), line);
                        freeValue(&low_v); freeValue(&high_v);
                    } else {
                        emitShort(chunk, 0, line);
                        emitShort(chunk, 0, line);
                    }
                }
                AST* elem_type = actual_type->right;
                VarType elem_var_type = elem_type->var_type;
                writeBytecodeChunk(chunk, (uint8_t)elem_var_type, line);
                emitConstantIndex16(chunk, addArrayElemTypeNameConstant(chunk, actual_type, elem_type), line);
            }
        }
    }
}

// Emit default initialization code for non-array fields within a record/class.
// Assumes the object instance is on top of the VM stack.
static void emitDefaultFieldInitializers(AST* recordType, BytecodeChunk* chunk, int line) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType || astNoRoomFor(recordType) || recordType->type != AST_RECORD_TYPE) return;
    int hidden = slotsBeforeFields(recordType);

    if (recordType->extra && recordType->extra->token && recordType->extra->token->value) {
        AST* parent = lookupType(recordType->extra->token->value);
        emitDefaultFieldInitializers(parent, chunk, line);
    }

    for (int i = 0; i < recordType->child_count; i++) {
        AST* decl = recordType->children[i];
        if (!decl || decl->type != AST_VAR_DECL) continue;
        if (decl->var_type == TYPE_ARRAY) continue;

        AST* type_node = decl->right;
        AST* actual_type = type_node ? resolveTypeAlias(type_node) : NULL;
        if (!actual_type) {
            actual_type = type_node;
        }

        for (int j = 0; j < decl->child_count; j++) {
            AST* varNode = decl->children[j];
            int offset;

            if (!varNode || !varNode->token || !varNode->token->value) continue;
            /* The place of the class's table, which AST_NEW has filled in. */
            if (frontendIsRea() && strcmp(varNode->token->value, "__vtable") == 0) continue;

            offset = getRecordFieldOffset(recordType, varNode->token->value);
            if (offset < 0) continue;
            offset += hidden;

            // Type-zero the field from its declared type. This establishes the field's
            // runtime type and (for strings) its dynamic capacity, which the stores
            // below rely on for correct coercion.
            writeBytecodeChunk(chunk, DUP, line);
            if (offset <= UINT8_MAX) {
                writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                writeBytecodeChunk(chunk, (uint8_t)offset, line);
            } else {
                writeBytecodeChunk(chunk, GET_FIELD_OFFSET16, line);
                emitShort(chunk, (uint16_t)offset, line);
            }
            emitDefaultValue(chunk, decl->var_type, actual_type ? actual_type : type_node, line);
            writeBytecodeChunk(chunk, SET_INDIRECT, line);

            // Apply a declared constant default (`field: Type = <const>`) on top of the
            // type-zero, exactly as a `new T { field: value }` initializer does (see
            // emitNewFieldInitializers). Storing onto the already type-correct field lets
            // SET_INDIRECT coerce the constant to the field's type and capacity (int->real
            // widening; dynamic string capacity) rather than overwriting the slot with the
            // literal's own representation. This runs for every `new T()` and for the unset
            // fields of `new T { ... }` (the record-literal inits are emitted afterwards and
            // cleanly override the fields they set). The frontend attaches the default to
            // the field VAR_DECL's `left` and has verified it is a compile-time constant of
            // a matching type.
            if (decl->left) {
                if (frontendIsRea() && decl->var_type == TYPE_LONG_DOUBLE) becomeExtended(decl->left);
                writeBytecodeChunk(chunk, DUP, line);
                if (offset <= UINT8_MAX) {
                    writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                    writeBytecodeChunk(chunk, (uint8_t)offset, line);
                } else {
                    writeBytecodeChunk(chunk, GET_FIELD_OFFSET16, line);
                    emitShort(chunk, (uint16_t)offset, line);
                }
                compileRValue(decl->left, chunk, getLine(decl->left));
                writeBytecodeChunk(chunk, SET_INDIRECT, line);
            }
        }
    }
}

// True when `sym` is the constructor of the class `lowerClassName` names.
//
// A constructor is a *method* whose simple name repeats its class's -- `Widget.Widget`,
// or `Mod.Widget.Widget` when module-qualified. That is exactly the shape
// restoreConstructorAliasesImpl() (core/cache.c) matches when it publishes a
// constructor under its bare class name, so this is the same rule read backwards.
//
// The distinction matters because the bare name is a shared namespace. Aether and Rea
// identifiers are case-insensitive (PSCAL heritage), so a free function `fn widget`
// occupies the very slot `type Widget`'s constructor would be published under. Treating
// whatever sits there as the constructor made `new Widget()` call that free function
// with the raw object as its first argument: a crash when the arities disagreed
// ("Local slot index N out of range"), and silent execution of unrelated user code when
// they happened to agree. An undotted name is a free function, never a constructor.
static bool symbolIsConstructorFor(const Symbol* sym, const char* lowerClassName) {
    if (!sym || !sym->name || !lowerClassName || !*lowerClassName) return false;

    const char* last_dot = strrchr(sym->name, '.');
    if (!last_dot || last_dot == sym->name) return false;  // undotted => a free function
    const char* method_name = last_dot + 1;
    if (*method_name == '\0') return false;

    size_t prefix_len = (size_t)(last_dot - sym->name);
    char class_buf[MAX_SYMBOL_LENGTH];
    if (prefix_len == 0 || prefix_len >= sizeof(class_buf)) return false;
    memcpy(class_buf, sym->name, prefix_len);
    class_buf[prefix_len] = '\0';

    // Compare on simple names so a module-qualified constructor still matches.
    const char* class_simple = strrchr(class_buf, '.');
    class_simple = class_simple ? class_simple + 1 : class_buf;
    const char* want_simple = strrchr(lowerClassName, '.');
    want_simple = want_simple ? want_simple + 1 : lowerClassName;
    if (!*class_simple || !*want_simple) return false;

    return strcasecmp(method_name, class_simple) == 0 &&
           strcasecmp(class_simple, want_simple) == 0;
}

// Resolve the procedure name `new <lowerClassName>(...)` should call, or NULL when the
// class has no constructor. Shared by the AST_NEW cases in compileLValue() and
// compileRValue() so the two cannot drift apart.
static const char* resolveConstructorCallName(const char* lowerClassName) {
    if (!lowerClassName || !*lowerClassName) return NULL;

    Symbol* ctorSymbol = lookupProcedure(lowerClassName);
    Symbol* resolvedCtor = resolveSymbolAlias(ctorSymbol);
    if (symbolIsConstructorFor(resolvedCtor, lowerClassName)) return resolvedCtor->name;
    if (symbolIsConstructorFor(ctorSymbol, lowerClassName)) return ctorSymbol->name;

    // The bare name is either free or taken by something that is not this class's
    // constructor. ensureProcedureAlias() declines to overwrite a non-alias, so when a
    // free function got there first a real constructor is still reachable under its own
    // dotted name -- look there before concluding the class has none.
    const char* want_simple = strrchr(lowerClassName, '.');
    want_simple = want_simple ? want_simple + 1 : lowerClassName;
    char dotted[MAX_SYMBOL_LENGTH];
    if (snprintf(dotted, sizeof(dotted), "%s.%s", lowerClassName, want_simple) >=
        (int)sizeof(dotted)) {
        return NULL;
    }
    Symbol* dottedSym = resolveSymbolAlias(lookupProcedure(dotted));
    if (symbolIsConstructorFor(dottedSym, lowerClassName)) return dottedSym->name;

    return NULL;
}

// Call the constructor of the object on top of the stack, if its class has one. The object stays
// there: what a constructor returns doesn't count.
static void emitConstructorCall(AST* node, const char* lowerClassName, BytecodeChunk* chunk, int line) {
    const char* name = resolveConstructorCallName(lowerClassName);
    if (!name && node->child_count == 0) return;
    // No constructor but arguments were supplied: keep emitting a call so the
    // "no such procedure" diagnostic still fires, but name the constructor we
    // wanted rather than the bare class name, which a same-named free function
    // would otherwise answer.
    char missing[MAX_SYMBOL_LENGTH];
    if (!name) {
        const char* simple = strrchr(lowerClassName, '.');
        simple = simple ? simple + 1 : lowerClassName;
        snprintf(missing, sizeof(missing), "%s.%s", lowerClassName, simple);
        name = missing;
    }
    writeBytecodeChunk(chunk, DUP, line);
    for (int i = 0; i < node->child_count; i++) {
        compileRValue(node->children[i], chunk, getLine(node->children[i]));
    }
    writeBytecodeChunk(chunk, CALL_USER_PROC, line);
    emitShort(chunk, (uint16_t)addStringConstant(chunk, name), line);
    writeBytecodeChunk(chunk, (uint8_t)(node->child_count + 1), line);
    Symbol* constructor = resolveSymbolAlias(lookupProcedure(name));
    if (constructor && constructor->type != TYPE_VOID) writeBytecodeChunk(chunk, POP, line);
}

// Emit the field-setting bytecode for a record-literal initializer attached to an
// AST_NEW node (`new T { field: value, ... }`). The freshly constructed object is
// already on top of the stack when this is called; for each named field we emit
// DUP (object stays beneath), GET_FIELD_OFFSET <offset> (push the field address),
// compile the value, and SET_INDIRECT, leaving the object on the stack. This mirrors
// exactly how the Rea compiler lowers `obj.field = value;` -- field access on a
// heap object created by `new` resolves to a numeric slot offset (the runtime record
// is not keyed by field name), so partial sets simply leave the remaining slots at
// their default-constructed values. Offsets are taken from `classType` by field name
// and shifted past a hidden slot for the class's table (slotsBeforeFields). The
// initializers live on the node's `extra` slot as an AST_COMPOUND of
// AST_ASSIGN(left = bare field-name AST_VARIABLE, right = value).
static void emitNewFieldInitializers(AST* node, AST* classType, BytecodeChunk* chunk, int line) {
    if (!node || !node->extra) return;
    AST* inits = node->extra;
    if (inits->type != AST_COMPOUND) return;
    int hidden = slotsBeforeFields(classType);
    for (int i = 0; i < inits->child_count; i++) {
        AST* fieldAssign = inits->children[i];
        if (!fieldAssign || fieldAssign->type != AST_ASSIGN ||
            !fieldAssign->left || !fieldAssign->right ||
            !fieldAssign->left->token || !fieldAssign->left->token->value) {
            fprintf(stderr, "%s: Compiler error: malformed field initializer in 'new' record literal.\n", pscalLineName(line));
            compiler_had_error = true;
            continue;
        }
        const char* fieldName = fieldAssign->left->token->value;
        int offset = getRecordFieldOffset(classType, fieldName);
        if (offset < 0) {
            fprintf(stderr, "%s: Compiler error: field '%s' not found in record initializer for '%s'.\n",
                    pscalLineName(line), pscalPlainName(fieldName), pscalPlainName((node->token && node->token->value) ? node->token->value : "?"));
            compiler_had_error = true;
            continue;
        }
        offset += hidden;
        writeBytecodeChunk(chunk, DUP, line);
        if (offset <= UINT8_MAX) {
            writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
            writeBytecodeChunk(chunk, (uint8_t)offset, line);
        } else {
            writeBytecodeChunk(chunk, GET_FIELD_OFFSET16, line);
            emitShort(chunk, (uint16_t)offset, line);
        }
        compileRValue(fieldAssign->right, chunk, getLine(fieldAssign->right));
        writeBytecodeChunk(chunk, SET_INDIRECT, line);
    }
}

// Determine the record type for an expression used as an object base.
static AST* argumentDeclaredType(AST* arg_node);

static AST* getRecordTypeFromExpr(AST* expr) {
    if (!expr || astNoRoomFor(expr)) return NULL;
    if (expr->type == AST_VARIABLE && expr->token && expr->token->value &&
        (strcasecmp(expr->token->value, "myself") == 0 ||
         strcasecmp(expr->token->value, "my") == 0) &&
        current_class_record_type && current_class_record_type->type == AST_RECORD_TYPE) {
        return current_class_record_type;
    }
    if (expr->type == AST_NEW && !expr->type_def && expr->token && expr->token->value) {
        return resolveTypeAlias(lookupType(expr->token->value)); /* new A().x */
    }
    if (frontendIsClike() && expr->type_def) {
        /* CLike's translator gives every expression its type. */
        AST* own = resolveTypeAlias(expr->type_def);
        return own && own->type == AST_POINTER_TYPE ? resolveTypeAlias(own->right) : own;
    }
    if (expr->type == AST_ARRAY_ACCESS) {
        AST* baseType = getRecordTypeFromExpr(expr->left);
        if (!baseType) return NULL;
        baseType = resolveTypeAlias(baseType);
        if (baseType && baseType->type == AST_ARRAY_TYPE) {
            AST* elem = resolveTypeAlias(baseType->right);
            if (elem && elem->type == AST_POINTER_TYPE) {
                return resolveTypeAlias(elem->right);
            }
            return elem;
        }
        if (baseType && baseType->type == AST_POINTER_TYPE) {
            AST* arr = resolveTypeAlias(baseType->right);
            if (arr && arr->type == AST_ARRAY_TYPE) {
                AST* elem = resolveTypeAlias(arr->right);
                if (elem && elem->type == AST_POINTER_TYPE) {
                    return resolveTypeAlias(elem->right);
                }
                return elem;
            }
        }
        /* p[i] for a pointer to a record: the base came back as the record
         * p points to, and the element is one of those. */
        if (frontendIsPascal() && baseType && baseType->type == AST_RECORD_TYPE) return baseType;
        return NULL;
    }
    if (expr->type == AST_DEREFERENCE) {
        AST* ptr_type = resolveTypeAlias(expr->left->type_def);
        /* F()^.x: the pointer is a call's result. */
        if (!ptr_type && expr->left->type == AST_PROCEDURE_CALL) {
            ptr_type = resolveTypeAlias(argumentDeclaredType(expr->left));
        }
        if (ptr_type && ptr_type->type == AST_POINTER_TYPE) {
            return resolveTypeAlias(ptr_type->right);
        }
        if (expr->left) {
            AST* inferred = getRecordTypeFromExpr(expr->left);
            if (inferred) {
                return inferred;
            }
        }
        return NULL;
    }
    AST* t = resolveTypeAlias(expr->type_def);
    if (!t && current_function_compiler && current_function_compiler->returns_value &&
        expr->type == AST_VARIABLE && expr->token && expr->token->value) {
        const char* varName = expr->token->value;
        if (isCurrentFunctionResultIdentifier(current_function_compiler, varName) &&
            current_function_compiler->function_symbol &&
            current_function_compiler->function_symbol->type_def &&
            current_function_compiler->function_symbol->type_def->type == AST_FUNCTION_DECL) {
            AST* returnDecl = current_function_compiler->function_symbol->type_def->right;
            if (returnDecl) {
                t = resolveTypeAlias(returnDecl);
            }
        }
    }
    if (!t && expr->token && expr->token->value && gCurrentProgramRoot) {
        AST* decl = findStaticDeclarationInAST(expr->token->value, expr, gCurrentProgramRoot);
        if (decl && decl->right) {
            t = resolveTypeAlias(decl->right);
        } else if (current_function_compiler && current_function_compiler->function_symbol &&
                   current_function_compiler->function_symbol->name) {
            const char* fname = current_function_compiler->function_symbol->name;
            const char* dot = strchr(fname, '.');
            if (dot) {
                size_t len = (size_t)(dot - fname);
                char cls[MAX_SYMBOL_LENGTH];
                if (len >= sizeof(cls)) len = sizeof(cls) - 1;
                memcpy(cls, fname, len);
                cls[len] = '\0';
                AST* classType = lookupType(cls);
                classType = resolveTypeAlias(classType);
                if (classType && classType->type == AST_RECORD_TYPE) {
                    for (int i = 0; i < classType->child_count && !t; i++) {
                        AST* f = classType->children[i];
                        if (!f || f->type != AST_VAR_DECL) continue;
                        for (int j = 0; j < f->child_count; j++) {
                            AST* v = f->children[j];
                            if (v && v->token && strcmp(v->token->value, expr->token->value) == 0) {
                                if (f->right) t = resolveTypeAlias(f->right);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    if (t && t->type == AST_POINTER_TYPE) {
        return resolveTypeAlias(t->right);
    }
    return t;
}

// Find the canonical name for a type AST node.
static const char* getTypeNameFromAST(AST* typeAst) {
    const TypeEntry* entry = typeEntryOf(typeAst);
    return entry ? entry->name : NULL;
}

static bool buildReceiverMethodName(AST* receiverExpr, const char* memberName,
                                    char* outName, size_t outSize) {
    const char* effectiveMemberName = memberName;
    const char* dot;

    if (!receiverExpr || !memberName || !outName || outSize == 0) {
        return false;
    }

    dot = strrchr(memberName, '.');
    if (dot && dot[1] != '\0') {
        effectiveMemberName = dot + 1;
    }

    AST* recordType = getRecordTypeFromExpr(receiverExpr);
    recordType = resolveRecordAST(recordType);
    if (!recordType || recordType->type != AST_RECORD_TYPE) {
        return false;
    }

    AST* definingRecord = findRecordTypeDefiningMethod(recordType, effectiveMemberName);
    if (definingRecord && definingRecord->type == AST_RECORD_TYPE) {
        recordType = definingRecord;
    }

    const char* typeName = getTypeNameFromAST(recordType);
    if (!typeName || !typeName[0]) {
        return false;
    }

    int written = snprintf(outName, outSize, "%s.%s", typeName, effectiveMemberName);
    if (written < 0 || written >= (int)outSize) {
        return false;
    }

    toLowerString(outName);
    return true;
}

// A receiver call places the receiver both as node->left and as children[0].
// In rea, when the receiver is `self`, semantic analysis stores a *copy* of the
// receiver in children[0] (to avoid a double-free), so the pointer no longer
// equals node->left. Treat children[0] as the receiver when it is pointer-equal
// OR a structurally-equivalent receiver variable (same identifier token).
static bool firstChildIsReceiver(AST* callNode, AST* callReceiver) {
    if (!callReceiver || !callNode || callNode->child_count == 0) return false;
    AST* first = callNode->children[0];
    if (!first) return false;
    if (first == callReceiver) return true;
    /* Pascal never repeats the receiver among the arguments, so an argument
     * spelled like it is a real argument (`a.Mul(a)`). */
    if (frontendIsPascal()) return false;
    if (first->type == AST_VARIABLE && callReceiver->type == AST_VARIABLE &&
        first->token && first->token->value &&
        callReceiver->token && callReceiver->token->value &&
        strcasecmp(first->token->value, callReceiver->token->value) == 0) {
        return true;
    }
    return false;
}

// Distinguish a receiver-style helper from a true class method at a qualified
// call site. A receiver-style helper (for example an Aether `fn m(self: T, ...)`
// invoked as `obj.m(...)`) carries the receiver as an explicit leading
// parameter, so the receiver must flow through the normal argument list. A true
// Pascal class method (`procedure T.M(...)`) instead reads the hidden `myself`
// global and does NOT list the receiver among its parameters. The two are told
// apart by arity: a helper declares exactly one more parameter than the call
// supplies as value arguments, and that surplus leading parameter is the
// receiver. Returns true when the receiver is an explicit parameter (helper).
static bool receiverIsExplicitMethodParam(Symbol* methodSym, AST* callNode, AST* callReceiver) {
    if (!methodSym || !methodSym->type_def || !callNode) {
        return false;
    }
    int declared_params = methodSym->type_def->child_count;
    bool receiver_is_child = firstChildIsReceiver(callNode, callReceiver);
    int supplied_value_args = callNode->child_count - (receiver_is_child ? 1 : 0);
    if (supplied_value_args < 0) {
        supplied_value_args = 0;
    }
    return declared_params == supplied_value_args + 1;
}

static void compileMethodReceiverReference(AST* receiverExpr, BytecodeChunk* chunk, int line) {
    if (!receiverExpr || !chunk) {
        return;
    }

    AST* receiverType = resolveTypeAlias(receiverExpr->type_def);
    if (receiverType && receiverType->type == AST_TYPE_DECL && receiverType->left) {
        receiverType = resolveTypeAlias(receiverType->left);
    }

    if (receiverExpr->var_type == TYPE_POINTER ||
        (receiverType && receiverType->type == AST_POINTER_TYPE)) {
        compileRValue(receiverExpr, chunk, getLine(receiverExpr) > 0 ? getLine(receiverExpr) : line);
    } else {
        compileLValue(receiverExpr, chunk, getLine(receiverExpr) > 0 ? getLine(receiverExpr) : line);
    }
}

// The virtual methods in the procedure table by the name before each dot of theirs, as the table was at
// virtual_methods_generation. Every insertion into a table moves that on.
static PSCAL_THREAD_LOCAL NameIndex virtual_method_classes;
static PSCAL_THREAD_LOCAL Symbol** virtual_methods = NULL;
static PSCAL_THREAD_LOCAL int virtual_method_capacity = 0;
static PSCAL_THREAD_LOCAL HashTable* virtual_methods_table = NULL;
static PSCAL_THREAD_LOCAL uint64_t virtual_methods_generation = 0;

static void forgetVirtualMethods(void) {
    nameIndexFree(&virtual_method_classes);
    free(virtual_methods);
    virtual_methods = NULL;
    virtual_method_capacity = 0;
    virtual_methods_table = NULL;
}

static void noteVirtualMethods(void) {
    uint64_t generation = pscalTypeTablesGeneration();
    if (virtual_methods_table == procedure_table && virtual_methods_generation == generation) return;
    nameIndexCut(&virtual_method_classes, 0);
    for (int b = 0; b < HASHTABLE_SIZE; b++) {
        for (Symbol* sym = procedure_table->buckets[b]; sym; sym = sym->next) {
            Symbol* base = sym->is_alias ? sym->real_symbol : sym;
            if (!base || !base->name || !base->type_def || !base->type_def->is_virtual) continue;
            for (const char* dot = strchr(base->name, '.'); dot; dot = strchr(dot + 1, '.')) {
                int at = virtual_method_classes.count;
                if (at == virtual_method_capacity) {
                    int capacity = at ? at * 2 : 64;
                    Symbol** grown = realloc(virtual_methods, sizeof(Symbol*) * (size_t)capacity);
                    if (!grown) EXIT_FAILURE_HANDLER();
                    virtual_methods = grown;
                    virtual_method_capacity = capacity;
                }
                virtual_methods[at] = base;
                if (!nameIndexAdd(&virtual_method_classes, base->name, (size_t)(dot - base->name))) EXIT_FAILURE_HANDLER();
            }
        }
    }
    virtual_methods_table = procedure_table;
    virtual_methods_generation = generation;
}

static bool isMethodOfRecord(Symbol* method, const char* name, size_t len) {
    if (!method || !method->name || !method->type_def || !method->type_def->is_virtual ||
        strncasecmp(method->name, name, len) != 0 || method->name[len] != '.' || method->type_def->child_count <= 0) {
        return false;
    }
    AST* firstParam = method->type_def->children[0];
    AST* paramType = resolveTypeAlias(firstParam ? firstParam->right : NULL);
    if (!paramType || paramType->type != AST_POINTER_TYPE) return false;
    const char* targetName = getTypeNameFromAST(resolveTypeAlias(paramType->right));
    return targetName && strcasecmp(targetName, name) == 0;
}

// Check if a record type defines methods and therefore reserves a vtable slot.
static bool recordTypeHasVTable(AST* recordType) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType) return false;

    if (recordType->type == AST_TYPE_DECL && recordType->left) {
        recordType = resolveTypeAlias(recordType->left);
    }

    if (!recordType || recordType->type != AST_RECORD_TYPE) return false;

    if (frontendIsClike() || !ensureProcedureTableInitialized()) { // CLike's records have no methods
        return false;
    }

    for (int i = 0; i < recordType->child_count; i++) {
        AST* member = recordType->children[i];
        if (!member) continue;
        if ((member->type == AST_PROCEDURE_DECL || member->type == AST_FUNCTION_DECL) &&
            member->is_virtual) {
            return true;
        }
    }

    const char* name = getTypeNameFromAST(recordType);
    if (!name) return false;
    size_t len = strlen(name);
    noteVirtualMethods();
    bool found = false;
    for (int i = nameIndexNewest(&virtual_method_classes, name, len); i >= 0 && !found;
         i = nameIndexOlder(&virtual_method_classes, i)) {
        found = isMethodOfRecord(virtual_methods[i], name, len);
    }
#ifdef PSCAL_CHECK_DECL_INDEX
    for (int b = 0; b < HASHTABLE_SIZE && !found; b++) {
        for (Symbol* sym = procedure_table->buckets[b]; sym; sym = sym->next) {
            if (!isMethodOfRecord(sym->is_alias ? sym->real_symbol : sym, name, len)) continue;
            fprintf(stderr, "the index of virtual methods misses one of '%s'\n", name);
            abort();
        }
    }
#endif
    if (found) return true;
    // A record that `inherit`s one with virtual methods has them too, even
    // when it declares none of its own.
    AST* parent = recordType->extra;
    if (parent && parent->type == AST_TYPE_REFERENCE && parent->token && parent->token->value) {
        AST* looked = lookupType(parent->token->value);
        if (looked && looked != recordType) {
            return recordTypeHasVTable(looked);
        }
    }
    return false;
}

/* How many slots of an object stand before its fields: one for the table of its
 * methods, if it has any. A class of Rea declares that slot as its first field,
 * with methods or without them, so a field has the same place in a class and in
 * those that extend it. (A class without methods had no slot and one that extended
 * it had, so what the first one's code wrote stood one place off in the second.) */
static int slotsBeforeFields(AST* recordType) {
    return !frontendIsRea() && recordTypeHasVTable(recordType) ? 1 : 0;
}

static bool emitImplicitMyselfFieldValue(BytecodeChunk* chunk, int line, const char* fieldName) {
    if (!chunk || !fieldName || !current_class_record_type) {
        return false;
    }

    AST* recordType = resolveTypeAlias(current_class_record_type);
    if (!recordType || recordType->type != AST_RECORD_TYPE) {
        return false;
    }

    int fieldOffset = getRecordFieldOffset(recordType, fieldName);
    if (fieldOffset < 0) {
        return false;
    }
    fieldOffset += slotsBeforeFields(recordType);

    int myself_idx = ensureMyselfGlobalNameIndex(chunk);
    emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT, myself_idx, line);
    if (fieldOffset <= UINT8_MAX) {
        writeBytecodeChunk(chunk, LOAD_FIELD_VALUE, line);
        writeBytecodeChunk(chunk, (uint8_t)fieldOffset, line);
    } else {
        writeBytecodeChunk(chunk, LOAD_FIELD_VALUE16, line);
        emitShort(chunk, (uint16_t)fieldOffset, line);
    }
    return true;
}

// The address of the receiver's field `fieldName`, for a bare field name used
// as a target inside a method (assignment, var argument, indexing).
static bool emitImplicitMyselfFieldAddress(BytecodeChunk* chunk, int line, const char* fieldName) {
    if (!chunk || !fieldName || !current_class_record_type) return false;
    AST* recordType = resolveTypeAlias(current_class_record_type);
    if (!recordType || recordType->type != AST_RECORD_TYPE) return false;
    int fieldOffset = getRecordFieldOffset(recordType, fieldName);
    if (fieldOffset < 0) return false;
    fieldOffset += slotsBeforeFields(recordType);
    int myself_idx = ensureMyselfGlobalNameIndex(chunk);
    emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT, myself_idx, line);
    if (fieldOffset <= UINT8_MAX) {
        writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
        writeBytecodeChunk(chunk, (uint8_t)fieldOffset, line);
    } else {
        writeBytecodeChunk(chunk, GET_FIELD_OFFSET16, line);
        emitShort(chunk, (uint16_t)fieldOffset, line);
    }
    return true;
}

// Compare two type AST nodes structurally.
static bool compareTypeNodes(AST* a, AST* b) {
    a = resolveTypeAlias(a);
    b = resolveTypeAlias(b);
    if (!a || astNoRoomFor(a) || !b) return a == b;
    if (a == b) return true;
    if (a->var_type != b->var_type) return false;
    switch (a->var_type) {
        case TYPE_ARRAY:
            // If the parameter's array has unspecified bounds (no children),
            // skip comparing bounds and only ensure the element types match.
            if (a->child_count == 0 || !a->children) {
                return compareTypeNodes(a->right, b->right);
            }

            if (a->child_count != b->child_count) return false;
            for (int i = 0; i < a->child_count; i++) {
                AST* ar = a->children[i];
                AST* br = b->children[i];
                if (!ar || !br || !ar->left || !br->left || !ar->right || !br->right) return false;
                if (ar->left->i_val != br->left->i_val || ar->right->i_val != br->right->i_val) return false;
            }
            return compareTypeNodes(a->right, b->right);
        case TYPE_RECORD:
            if (a->child_count != b->child_count) return false;
            for (int i = 0; i < a->child_count; i++) {
                AST* af = a->children[i];
                AST* bf = b->children[i];
                if (!af || !bf || af->child_count == 0 || bf->child_count == 0) return false;
                const char* an = af->children[0]->token ? af->children[0]->token->value : NULL;
                const char* bn = bf->children[0]->token ? bf->children[0]->token->value : NULL;
                if ((an && bn && strcasecmp(an, bn) != 0) || (an && !bn) || (!an && bn)) return false;
                if (!compareTypeNodes(af->right, bf->right)) return false;
            }
            return true;
        case TYPE_POINTER:
            return compareTypeNodes(a->right, b->right);
        default:
            return true;
    }
}

// Return true if `sub` record type inherits from `base` record type.
static bool isSubclassOf(AST* sub, AST* base) {
    sub = resolveTypeAlias(sub);
    base = resolveTypeAlias(base);
    while (sub) {
        if (compareTypeNodes(sub, base)) return true;
        if (sub->extra) {
            sub = resolveTypeAlias(sub->extra);
        } else {
            break;
        }
    }
    return false;
}

// Determine if an argument node's type matches the full parameter type node.
//
// Both sides may reference type aliases, so we resolve them before comparison.
// `arg_node->type_def` provides the full type of the argument (including any
// array structure) which allows for structural comparisons, especially when
// checking VAR parameters that are themselves arrays.
/* Bit-width of an integer-family VarType, for SAFE (widening-only) argument
 * coercion: a narrower int may flow into a wider param (no information lost), but
 * never a wider int into a narrower param (that would silently truncate high bits).
 * Returns 0 for non-integer-family types. */
static int pscalIntWidthRank(VarType t) {
    switch (t) {
        case TYPE_INT8:  case TYPE_UINT8:  case TYPE_BYTE: return 8;
        case TYPE_INT16: case TYPE_UINT16: case TYPE_WORD: return 16;
        case TYPE_INT32: case TYPE_UINT32: return 32; /* TYPE_INTEGER == TYPE_INT32 */
        case TYPE_INT64: case TYPE_UINT64: return 64;
        default: return 0;
    }
}

/* Pascal passes any integer value to a narrower integer (Byte, Word, a
 * subrange) value parameter, as Free Pascal does: a variable's value wraps to
 * the parameter's type, and a constant out of range draws Free Pascal's
 * warning. */
static bool pascalOrdinalParamRange(AST* param_type, VarType* out_vt, long long* lo, long long* hi) {
    AST* actual = resolveTypeAlias(param_type);
    if (!actual) return false;
    if (actual->type == AST_SUBRANGE && actual->left && actual->right) {
        Value l = evaluateCompileTimeValue(actual->left);
        Value r = evaluateCompileTimeValue(actual->right);
        bool ok = isIntlikeType(VALUE_TYPE(l)) && isIntlikeType(VALUE_TYPE(r));
        if (ok) { *lo = VAL_INT(l); *hi = VAL_INT(r); *out_vt = actual->var_type; }
        freeValue(&l);
        freeValue(&r);
        return ok;
    }
    *out_vt = actual->var_type;
    switch (actual->var_type) {
        case TYPE_BYTE: case TYPE_UINT8:  *lo = 0; *hi = UINT8_MAX; return true;
        case TYPE_WORD: case TYPE_UINT16: *lo = 0; *hi = UINT16_MAX; return true;
        case TYPE_INT8:   *lo = INT8_MIN;  *hi = INT8_MAX;  return true;
        case TYPE_INT16:  *lo = INT16_MIN; *hi = INT16_MAX; return true;
        case TYPE_INT32:  *lo = INT32_MIN; *hi = INT32_MAX; return true;
        case TYPE_UINT32: *lo = 0; *hi = UINT32_MAX; return true;
        default: return false;
    }
}

static void pascalWarnConstantArgRange(AST* param_type, AST* arg, int line) {
    if (!frontendIsPascal() || !arg) return;
    VarType vt = TYPE_VOID;
    long long lo = 0, hi = 0;
    if (!pascalOrdinalParamRange(param_type, &vt, &lo, &hi)) return;
    Value c = evaluateCompileTimeValue(arg);
    if (isIntlikeType(VALUE_TYPE(c)) && VALUE_TYPE(c) != TYPE_BOOLEAN && VALUE_TYPE(c) != TYPE_CHAR) {
        long long v = VAL_INT(c);
        if (v < lo || v > hi) {
            fprintf(stderr, "%s: Compiler warning: range check error while evaluating constants (%lld must be between %lld and %lld)\n",
                    pscalLineName(line), v, lo, hi);
        }
    }
    freeValue(&c);
}

/* The type a value argument must be converted to on the way into a narrower
 * integer parameter, or TYPE_VOID when it passes as it is (the same type). */
static VarType pascalNarrowedArgType(AST* param_type, AST* arg) {
    if (!frontendIsPascal() || !param_type || !arg) return TYPE_VOID;
    AST* actual = resolveTypeAlias(param_type);
    VarType pvt = actual ? actual->var_type : param_type->var_type;
    AST* arg_actual = resolveTypeAlias(arg->type_def);
    VarType avt = arg_actual ? arg_actual->var_type : arg->var_type;
    int pr = pscalIntWidthRank(pvt), ar = pscalIntWidthRank(avt);
    /* A constant out of the parameter's range wraps to it, after Free
     * Pascal's warning, whatever type the constant was given:
     * f(999999999999) for f(v: Integer) passes -727379969. */
    if (pr != 0 && pr != 64) {
        Value c = evaluateCompileTimeValue(arg);
        bool wraps = isIntlikeType(VALUE_TYPE(c)) && VALUE_TYPE(c) != TYPE_BOOLEAN &&
                     VALUE_TYPE(c) != TYPE_CHAR && !constantFitsInIntType(arg, pvt);
        freeValue(&c);
        if (wraps) return pvt;
    }
    if (pr == 0 || ar == 0 || pvt == avt) return TYPE_VOID;
    /* A wider parameter takes the argument's value in its own type: a Byte
     * passed for a QWord or an Integer parameter is not a Byte inside the
     * routine, so `a := a * a` does not wrap at 8 bits. */
    if (ar < pr) return pvt;
    if (pr == 64) return TYPE_VOID;
    /* A constant that fits is converted as well: the parameter is a variable
     * of its own type inside the routine, so after P(5) for P(D: DWord),
     * `D := D + 4000000000` is 4000000005 and not a wrapped Integer. */
    bool narrowing = ar > pr || (ar == pr && isUnsignedIntVarType(pvt) != isUnsignedIntVarType(avt));
    return narrowing ? pvt : TYPE_VOID;
}

/* Aether: an argument of a call that stands alone as a statement, whose annotation
 * says nothing about its type: an element of a Text, of a call's result or of a
 * literal (`put(t[i]);` was refused, "expects type UNICODESTRING but got POINTER"),
 * an if-expression of such elements, and a builtin with no declared result
 * (`put(parse_float(s));`, "expects type REAL but got VOID"). The same call was
 * accepted wherever its value was used: the front end's typed pass has judged the
 * argument, and it refuses a Void one. */
static bool aetherArgTypeIsUnknown(AST* node) {
    if (!node || astNoRoomFor(node)) return false;
    if (node->type == AST_ARRAY_ACCESS && node->left) {
        /* A character of a Text: annotated as a pointer to a class named `str`. */
        AST* base = resolveTypeAlias(node->left->type_def);
        if (isPascalStringType(base ? base->var_type : node->left->var_type)) return true;
    }
    /* An if-expression takes one branch's annotation. */
    if (node->type == AST_TERNARY && (aetherArgTypeIsUnknown(node->right) || aetherArgTypeIsUnknown(node->extra)))
        return true;
    /* t[0] + t[1], two characters joined: annotated INTEGER. */
    if (node->type == AST_BINARY_OP && (aetherArgTypeIsUnknown(node->left) || aetherArgTypeIsUnknown(node->right)))
        return true;
    if (resolveTypeAlias(node->type_def)) return false;
    bool untyped = node->var_type == TYPE_VOID || node->var_type == TYPE_UNKNOWN;
    switch (node->type) {
        case AST_ARRAY_ACCESS:
            return untyped || node->var_type == TYPE_POINTER;
        case AST_TERNARY:
        case AST_PROCEDURE_CALL:
            return untyped;
        default:
            return false;
    }
}

/* A Real for an Int parameter is cut to its whole part, which NARROW-001 warns of and
 * nothing refuses; `max`, `min` and `clamp` of Ints are annotated REAL as well. */
static bool aetherStatementArgPasses(AST* param_actual, AST* arg_node) {
    if (!param_actual || !arg_node) return false;
    if (aetherArgTypeIsUnknown(arg_node)) return true;
    AST* arg_actual = resolveTypeAlias(arg_node->type_def);
    return isIntlikeType(param_actual->var_type) &&
           isRealType(arg_actual ? arg_actual->var_type : arg_node->var_type);
}

/* The name a record type is written with, for a message: the type
 * reference's own token, else the declared name. */
static const char* recordTypeDisplayName(AST* typeNode) {
    if (!typeNode) return NULL;
    if ((typeNode->type == AST_TYPE_REFERENCE || typeNode->type == AST_VARIABLE ||
         typeNode->type == AST_TYPE_IDENTIFIER) && typeNode->token && typeNode->token->value) {
        return typeNode->token->value;
    }
    return getTypeNameFromAST(typeNode);
}

/* The written type of an argument for a message: its own type, or a called
 * function's declared result type. */
static AST* argumentDeclaredType(AST* arg_node) {
    if (!arg_node) return NULL;
    if (arg_node->type_def) return arg_node->type_def;
    if (arg_node->type == AST_PROCEDURE_CALL && arg_node->token && arg_node->token->value) {
        Symbol* callee = resolveSymbolAlias(lookupProcedure(arg_node->token->value));
        AST* decl = callee ? callee->type_def : NULL;
        if (decl && decl->type == AST_FUNCTION_DECL) return decl->right;
    }
    return NULL;
}

/* "argument 1 to 'take' expects type RECORD but got RECORD" says nothing;
 * name both record types when the two sides are records. Returns true when
 * it printed. */
static bool reportRecordArgumentMismatch(int line, long long argNo, const char* callee,
                                         AST* param_type, AST* arg_node) {
    AST* pa = resolveTypeAlias(param_type);
    AST* argType = argumentDeclaredType(arg_node);
    AST* aa = resolveTypeAlias(argType);
    VarType avt = aa ? aa->var_type : (arg_node ? arg_node->var_type : TYPE_UNKNOWN);
    if (!pa || pa->var_type != TYPE_RECORD || avt != TYPE_RECORD) return false;
    const char* pn = recordTypeDisplayName(param_type);
    const char* an = recordTypeDisplayName(argType);
    fprintf(stderr, "%s: Compiler Error: argument %lld to '%s' expects record type %s but got %s.\n",
            pscalLineName(line), argNo, pscalPlainName(callee), pscalPlainName(pn ? pn : "RECORD"), pscalPlainName(an ? an : "a different record type"));
    return true;
}

static bool typesMatch(AST* param_type, AST* arg_node, bool allow_coercion) {
    if (!param_type || astNoRoomFor(param_type) || !arg_node) return false;

    if (param_type->var_type == TYPE_INTERFACE) {
        return true;
    }

    AST* param_actual = resolveTypeAlias(param_type);
    if (!param_actual) return false;

    bool interfaceParam = false;
    AST* param_interface_candidate = param_actual;
    if ((!param_interface_candidate || param_interface_candidate->type == AST_VAR_DECL) &&
        param_type->type == AST_VAR_DECL && param_type->right) {
        param_interface_candidate = resolveTypeAlias(param_type->right);
    }
    if (resolveInterfaceAST(param_interface_candidate)) {
        interfaceParam = true;
    } else if (param_type->var_type == TYPE_INTERFACE) {
        interfaceParam = true;
    } else if (param_type->type == AST_TYPE_REFERENCE) {
        AST* alias = resolveTypeAlias(param_type);
        if (resolveInterfaceAST(alias)) {
            interfaceParam = true;
        }
    }
    if (interfaceParam) {
        if (arg_node->var_type == TYPE_INTERFACE) {
            return true;
        }
        if (arg_node->var_type == TYPE_RECORD) {
            return true;
        }
        AST* recordType = getRecordTypeFromExpr(arg_node);
        if (recordType && resolveRecordAST(recordType)) {
            return true;
        }
    }

    // Resolve the argument's actual type as well.  The argument node carries a
    // full type definition in `type_def`, which may itself be a type alias.
    AST* arg_actual = resolveTypeAlias(arg_node->type_def);
    VarType arg_vt = arg_actual ? arg_actual->var_type : arg_node->var_type;

    if (!arg_actual && arg_node->type == AST_VARIABLE && arg_node->token && arg_node->token->value &&
        gCurrentProgramRoot) {
        AST* decl = findStaticDeclarationInAST(arg_node->token->value, arg_node, gCurrentProgramRoot);
        if (decl) {
            AST* decl_type = NULL;
            if (decl->type == AST_ENUM_TYPE) {
                decl_type = resolveTypeAlias(decl);
            } else if (decl->type == AST_FUNCTION_DECL && decl->right) {
                decl_type = resolveTypeAlias(decl->right);
            } else if (decl->type == AST_VAR_DECL && decl->right) {
                decl_type = resolveTypeAlias(decl->right);
            } else if (decl->type_def) {
                decl_type = resolveTypeAlias(decl->type_def);
            }
            if (decl_type) {
                arg_actual = decl_type;
                arg_vt = decl_type->var_type;
            }
        }
    }

    if (arg_node->type == AST_PROCEDURE_CALL && arg_node->token && arg_node->token->value) {
        const char* callee = arg_node->token->value;
        if (strcasecmp(callee, "low") == 0 || strcasecmp(callee, "high") == 0) {
            AST* value_node = (arg_node->child_count > 0) ? arg_node->children[0] : NULL;
            AST* value_type = value_node ? resolveTypeAlias(value_node->type_def) : NULL;
            VarType source_vt = value_type ? value_type->var_type
                                           : (value_node ? value_node->var_type : TYPE_UNKNOWN);

            if (source_vt == TYPE_POINTER && value_type && value_type->right) {
                AST* pointed = resolveTypeAlias(value_type->right);
                if (pointed && pointed->var_type == TYPE_ARRAY) {
                    source_vt = TYPE_ARRAY;
                }
            }

            if (source_vt == TYPE_ENUM) {
                if (value_type) {
                    arg_actual = value_type;
                }
                arg_vt = TYPE_ENUM;
            } else if (source_vt == TYPE_ARRAY || source_vt == TYPE_STRING ||
                       source_vt == TYPE_UNKNOWN || source_vt == TYPE_VOID) {
                arg_vt = TYPE_INTEGER;
            } else {
                arg_vt = source_vt;
            }

            if (arg_node->var_type == TYPE_UNKNOWN || arg_node->var_type == TYPE_ARRAY ||
                arg_node->var_type == TYPE_VOID) {
                arg_node->var_type = arg_vt;
            }
        }
    }

    // If the argument still has no concrete type (VOID), attempt to resolve it
    // via a static declaration lookup rooted at the current program AST. This
    // helps when declarations and statements are interleaved (e.g., Rea) and
    // the annotation pass has not yet attributed the identifier use.
    if ((arg_vt == TYPE_VOID || arg_vt == TYPE_UNKNOWN) && arg_node->type == AST_VARIABLE && arg_node->token && arg_node->token->value) {
        if (gCurrentProgramRoot) {
            AST* decl = findStaticDeclarationInAST(arg_node->token->value, arg_node, gCurrentProgramRoot);
            if (decl) {
                AST* t = decl->right ? resolveTypeAlias(decl->right) : NULL;
                if (t) {
                    arg_actual = t;
                    arg_vt = t->var_type;
                }
            }
        }
    }

    // When coercion is not allowed, require an exact match of the base types
    // before proceeding with any structural comparisons. Allow NIL for pointer
    // parameters as a special case.
    if (!allow_coercion) {
        if (param_actual->var_type != arg_vt) {
            if (param_actual->var_type == TYPE_POINTER && arg_vt == TYPE_NIL) {
                return true;
            }
            if (isPascalStringType(param_actual->var_type) && isPascalStringType(arg_vt)) {
                return true;
            }
            // Treat unresolved identifiers (VOID) as compatible when the
            // parameter expects an integer. This aligns with frontends where
            // declaration attribution may occur later in the pipeline.
            if ((param_actual->var_type == TYPE_INT64 || param_actual->var_type == TYPE_INT32) &&
                (arg_vt == TYPE_VOID || arg_vt == TYPE_UNKNOWN)) {
                return true;
            }
            // Treat CHAR and STRING as interchangeable without requiring
            // coercion.  A CHAR is effectively a single-character STRING.
            if ((isPascalStringType(param_actual->var_type) && isPascalCharType(arg_vt)) ||
                (isPascalCharType(param_actual->var_type)   && isPascalStringType(arg_vt))) {
                return true;
            }
            // Allow implicit narrowing from wider ordinal types to BYTE.
            if (param_actual->var_type == TYPE_BYTE &&
                (arg_vt == TYPE_INTEGER || arg_vt == TYPE_WORD ||
                 arg_vt == TYPE_ENUM    || arg_vt == TYPE_CHAR)) {
                return true;
            }
            // Permit ordinal arguments to satisfy INTEGER parameters.  This
            // keeps BYTE/WORD and the extended integer family compatible with
            // routines that declare INTEGER parameters, mirroring traditional
            // Pascal's treatment of these types as interchangeable integer
            // values.
            if (param_actual->var_type == TYPE_INTEGER &&
                isIntegerFamilyType(arg_vt)) {
                return true;
            }
            if (isRealType(param_actual->var_type) && isIntlikeType(arg_vt)) {
                return true;
            }
            /* A real of another width (a Single literal such as 1.0 for a
             * Double parameter) converts on the way in, as in Free Pascal. */
            if (isRealType(param_actual->var_type) && isRealType(arg_vt)) {
                return true;
            }
            return false;
        }
    } else if (!arg_actual) {
        /*
         * Many argument nodes – particularly literals and computed
         * expressions like `n + 1` – do not carry a full type
         * definition in `type_def`.  In those cases we can fall back to
         * the simple `var_type` annotation that `annotateTypes` already
         * provides.  This is sufficient for primitive types such as
         * integers, reals, booleans, chars and strings.  Reject more
         * complex types (arrays, records, pointers, sets) if we lack a
         * structural type definition to compare against.
         */
        switch (param_actual->var_type) {
            case TYPE_INTEGER:
                return arg_vt == TYPE_INTEGER || arg_vt == TYPE_BYTE ||
                       arg_vt == TYPE_WORD    || arg_vt == TYPE_ENUM ||
                       isPascalCharType(arg_vt);
            case TYPE_REAL:
                return arg_vt == TYPE_REAL   || arg_vt == TYPE_INTEGER ||
                       arg_vt == TYPE_BYTE   || arg_vt == TYPE_WORD    ||
                       arg_vt == TYPE_ENUM   || isPascalCharType(arg_vt);
            case TYPE_CHAR:
            case TYPE_WIDECHAR:
                return isPascalCharType(arg_vt) || arg_vt == TYPE_INTEGER ||
                       arg_vt == TYPE_BYTE   || arg_vt == TYPE_WORD;
            case TYPE_POINTER:
                if (arg_vt != TYPE_POINTER && arg_vt != TYPE_NIL) return false;
                // If the parameter specifies no referenced subtype, accept any pointer.
                return param_actual->right == NULL;
            case TYPE_STRING:
            case TYPE_UNICODE_STRING:
                return isPascalStringType(arg_vt) || isPascalCharType(arg_vt);
            case TYPE_BOOLEAN:
            case TYPE_BYTE:
            case TYPE_ENUM:
            case TYPE_FILE:
            case TYPE_MEMORYSTREAM:
            case TYPE_NIL:
                return param_actual->var_type == arg_vt;
            case TYPE_WORD:
                return arg_vt == TYPE_WORD || arg_vt == TYPE_INTEGER ||
                       arg_vt == TYPE_BYTE  || arg_vt == TYPE_ENUM   || isPascalCharType(arg_vt);
            default:
                return false; // Need structural info for arrays/records/etc.
        }
    }

    // Arrays require structural comparison via compareTypeNodes. This allows
    // open-array parameters (with unspecified bounds) to accept arrays of any
    // bound as long as the element types match.
    if (param_actual->var_type == TYPE_ARRAY) {
        if (arg_vt != TYPE_ARRAY) return false;
        if (!arg_actual && arg_node->type == AST_ARRAY_LITERAL) {
            // Inline array-literal arguments (e.g. f(["x", "y"])) never get a
            // structural type_def annotated onto the AST_ARRAY_LITERAL node
            // itself, so compareTypeNodes has nothing to compare against here.
            // Fall back to checking each element against the parameter's
            // declared element type instead of rejecting the call outright.
            AST* param_elem = resolveTypeAlias(param_actual->right);
            if (!param_elem) return false;
            for (int i = 0; i < arg_node->child_count; i++) {
                AST* elem = arg_node->children[i];
                if (!elem || !typesMatch(param_elem, elem, allow_coercion)) return false;
            }
            return true;
        }
        if (!arg_actual && arg_node->type == AST_PROCEDURE_CALL && arg_node->token &&
            arg_node->token->value) {
            /* A function's array result, `Show(Inverse(M))`: the declared
             * result type is the argument's type, as for records below. */
            arg_actual = resolveTypeAlias(argumentDeclaredType(arg_node));
        }
        return compareTypeNodes(param_actual, arg_actual);
    }

    if (param_actual->var_type == TYPE_RECORD) {
        if (arg_vt != TYPE_RECORD) return false;
        if (!arg_actual && arg_node->type == AST_PROCEDURE_CALL && arg_node->token &&
            arg_node->token->value) {
            /* A function's record result, `Show(Make(1));`. A call statement's
             * arguments reach here before anything has put the result type on
             * the call node, so every record parameter refused it ("expects
             * type RECORD but got RECORD"); the declared result type is the
             * argument's type. */
            arg_actual = resolveTypeAlias(argumentDeclaredType(arg_node));
        }
        return compareTypeNodes(param_actual, arg_actual);
    }

    if (param_actual->var_type == TYPE_POINTER) {
        if (arg_vt != TYPE_POINTER && arg_vt != TYPE_NIL) return false;
        if (!param_actual->right) return true; // Generic pointer accepts any pointer
        if (!arg_actual) return true;          // Unknown pointer treated as compatible
        if (!compareTypeNodes(param_actual, arg_actual)) {
            AST* pa = resolveTypeAlias(param_actual->right);
            AST* aa = resolveTypeAlias(arg_actual->right);
            const char* pn = getTypeNameFromAST(pa);
            const char* an = getTypeNameFromAST(aa);
            if (!pn && pa && pa->token) pn = pa->token->value;
            if (!an && aa && aa->token) an = aa->token->value;
            if (pn && an && strcasecmp(pn, an) == 0) return true;
            if (isSubclassOf(aa, pa)) return true;
            return false;
        }
        return true;
    }

    if (param_actual->var_type == TYPE_ENUM && arg_vt == TYPE_ENUM) {
        /*
         * Both sides are enums.  Ensure they refer to the same declared
         * enumeration type.  `resolveTypeAlias` gives us the underlying
         * AST node for each enum definition, so pointer comparison (or
         * name comparison as a fallback) suffices.
         */
        AST* param_enum = resolveTypeAlias(param_actual);
        AST* arg_enum   = resolveTypeAlias(arg_actual);
        if (param_enum && arg_enum) {
            if (param_enum == arg_enum) return true;
            const char* pname = param_enum->token ? param_enum->token->value : NULL;
            const char* aname = arg_enum->token ? arg_enum->token->value : NULL;
            if (pname && aname && strcasecmp(pname, aname) == 0) return true;
            return false;
        }
        return true; // If we lack type defs, fall back to base match
    }

    if (allow_coercion) {
        // Apply basic promotion rules when both sides have concrete types.
        switch (param_actual->var_type) {
            case TYPE_INTEGER:
                if (arg_vt == TYPE_BYTE || arg_vt == TYPE_WORD ||
                    arg_vt == TYPE_ENUM || isPascalCharType(arg_vt))
                    return true;
                break;
            case TYPE_REAL:
                if (arg_vt == TYPE_INTEGER || arg_vt == TYPE_BYTE ||
                    arg_vt == TYPE_WORD || arg_vt == TYPE_ENUM ||
                    isPascalCharType(arg_vt))
                    return true;
                break;
            case TYPE_CHAR:
            case TYPE_WIDECHAR:
                if (arg_vt == TYPE_BYTE || arg_vt == TYPE_WORD)
                    return true;
                break;
            case TYPE_STRING:
            case TYPE_UNICODE_STRING:
                if (isPascalCharType(arg_vt))
                    return true;
                break;
            default:
                break;
        }
    }

    return param_actual->var_type == arg_vt;
}

static VarType compilerProcPointerParamType(AST* param) {
    if (!param) {
        return TYPE_VOID;
    }
    if (param->type == AST_VAR_DECL) {
        if (param->type_def && param->type_def->var_type != TYPE_VOID) {
            return param->type_def->var_type;
        }
        if (param->right && param->right->var_type != TYPE_VOID) {
            return param->right->var_type;
        }
    }
    return param->var_type;
}

static bool compilerProcPointerParamByRef(AST* param) {
    return param ? (param->by_ref != 0) : false;
}

static void compileVarArgument(AST* arg, BytecodeChunk* chunk, int line, bool user_routine);
/* Pascal: the parameter at `index` of the procedure type of the variable or
 * parameter a call names (g(st) for g: TGen), or NULL when the call does not
 * name such a variable. */
static AST* pascalProcVarCallParam(AST* call, int index) {
    if (!frontendIsPascal() || !call || !call->token || !call->token->value || call->left) return NULL;
    AST* decl = findStaticDeclarationInAST(call->token->value, call, gCurrentProgramRoot);
    if (!decl || decl->type != AST_VAR_DECL) return NULL;
    AST* t = decl->right ? resolveTypeAlias(decl->right) : NULL;
    if (t && t->type == AST_TYPE_DECL && t->left) t = resolveTypeAlias(t->left);
    if (!t || t->type != AST_PROC_PTR_TYPE) return NULL;
    AST* params = t->child_count > 0 ? t->children[0] : NULL;
    if (!params || index < 0 || index >= params->child_count) return NULL;
    return params->children[index];
}

/* Pascal: Ops[i](a, b) or P^(x), a call whose callee is an expression that
 * holds a routine (node->left; the call has no name). The arguments go on
 * the stack, then the routine, then an indirect call. False when node is not
 * such a call. */
static bool compilePascalExpressionCall(AST* node, BytecodeChunk* chunk, int line, bool want_value) {
    bool checked = frontendIsClike(); /* its front end has compared the arguments with the parameters */
    if (!(frontendIsPascal() || checked) || !node || node->token || !node->left) return false;
    AST* ptype = node->left->type_def ? resolveTypeAlias(node->left->type_def) : NULL;
    if (!checked && (!ptype || ptype->type != AST_PROC_PTR_TYPE)) {
        fprintf(stderr, "%s: Compiler error: only a routine can be called.\n", pscalLineName(line));
        compiler_had_error = true;
        if (want_value) emitConstant(chunk, addNilConstant(chunk), line);
        return true;
    }
    AST* params = !checked && ptype->child_count > 0 ? ptype->children[0] : NULL;
    int expected = params ? params->child_count : 0;
    if (!checked && expected != node->child_count) {
        fprintf(stderr, "%s: Compiler error: the routine takes %d argument(s), got %d.\n",
                pscalLineName(line), expected, node->child_count);
        compiler_had_error = true;
        if (want_value) emitConstant(chunk, addNilConstant(chunk), line);
        return true;
    }
    for (int i = 0; i < node->child_count; i++) {
        AST* param = params ? params->children[i] : NULL;
        AST* arg = node->children[i];
        if (param && param->by_ref) compileVarArgument(arg, chunk, getLine(arg), true);
        else compileRValue(arg, chunk, getLine(arg));
    }
    compileRValue(node->left, chunk, line);
    writeBytecodeChunk(chunk, want_value ? CALL_INDIRECT : PROC_CALL_INDIRECT, line);
    writeBytecodeChunk(chunk, (uint8_t)node->child_count, line);
    return true;
}

/* A call of a function whose result is a routine of `procType`'s shape. */
static bool pascalCallReturnsRoutineFor(AST* call, AST* procType) {
    if (!frontendIsPascal() || !call || call->type != AST_PROCEDURE_CALL) return false;
    AST* rt = resolveTypeAlias(call->type_def);
    if ((!rt || rt->type != AST_PROC_PTR_TYPE) && call->token && call->token->value && !call->left) {
        Symbol* fs = resolveProcedureSymbolInScope(call->token->value, call, gCurrentProgramRoot);
        if (fs && fs->type_def && fs->type_def->type == AST_FUNCTION_DECL && fs->type_def->right) {
            rt = resolveTypeAlias(fs->type_def->right);
        }
    }
    return rt && rt->type == AST_PROC_PTR_TYPE &&
           (rt == procType || procPtrTypesHaveSameShape(rt, procType));
}

static bool validateCompilerProcPointerArgument(AST* expectedProcPtr, AST* arg_node) {
    if (!expectedProcPtr || expectedProcPtr->type != AST_PROC_PTR_TYPE || !arg_node) {
        return true;
    }

    const char* aname = NULL;
    if (arg_node->type == AST_ADDR_OF && arg_node->left && arg_node->left->token && arg_node->left->token->value) {
        aname = arg_node->left->token->value;
    } else if (arg_node->type == AST_PROCEDURE_CALL &&
               arg_node->child_count == 0 &&
               arg_node->token && arg_node->token->value &&
               arg_node->type_def &&
               arg_node->type_def->type == AST_PROC_PTR_TYPE) {
        aname = arg_node->token->value;
    } else if (frontendIsPascal() &&
               ((arg_node->type_def && resolveTypeAlias(arg_node->type_def) &&
                 resolveTypeAlias(arg_node->type_def)->type == AST_PROC_PTR_TYPE) ||
                arg_node->type == AST_NIL)) {
        /* A variable, field or element holding a routine (Funcs[i].F), or nil,
         * when its procedure type has the parameter's shape. */
        AST* atype = arg_node->type == AST_NIL ? NULL : resolveTypeAlias(arg_node->type_def);
        if (atype && atype != expectedProcPtr && !procPtrTypesHaveSameShape(atype, expectedProcPtr)) {
            fprintf(stderr, "Type error: the argument's procedure type does not match the parameter's.\n");
            compiler_had_error = true;
            return false;
        }
        return true;
    } else if (arg_node->type == AST_PROCEDURE_CALL && arg_node->child_count == 0 &&
               pascalCallReturnsRoutineFor(arg_node, expectedProcPtr)) {
        return true;   /* MakeAcc: called, its result passed */
    } else {
        fprintf(stderr, "Type error: expected '@proc' or anonymous routine literal for procedure pointer argument.\n");
        compiler_had_error = true;
        return false;
    }

    Symbol* as = resolveProcedureSymbolInScope(aname, arg_node, gCurrentProgramRoot);
    if (!as || !as->type_def) {
        fprintf(stderr, "Type error: '@%s' does not name a known procedure or function.\n", pscalPlainName(aname));
        compiler_had_error = true;
        return false;
    }

    AST* actualDecl = as->type_def;
    AST* expectedParams = (expectedProcPtr->child_count > 0) ? expectedProcPtr->children[0] : NULL;
    int expectedCount = expectedParams ? expectedParams->child_count : 0;
    int actualCount = actualDecl->child_count;
    if (arg_node->type == AST_PROCEDURE_CALL && expectedCount != actualCount &&
        pascalCallReturnsRoutineFor(arg_node, expectedProcPtr)) {
        return true;   /* MakeAcc(): called, its result passed */
    }
    if (expectedCount != actualCount) {
        fprintf(stderr, "Type error: proc pointer arity mismatch for '%s' (expected %d, got %d).\n",
                pscalPlainName(aname), expectedCount, actualCount);
        compiler_had_error = true;
        return false;
    }

    for (int j = 0; j < expectedCount; ++j) {
        AST* expectedParam = expectedParams->children[j];
        AST* actualParam = actualDecl->children[j];
        if (!expectedParam || !actualParam) {
            continue;
        }
        bool expectedByRef = compilerProcPointerParamByRef(expectedParam);
        bool actualByRef = compilerProcPointerParamByRef(actualParam);
        if (expectedByRef != actualByRef) {
            fprintf(stderr,
                    "Type error: proc pointer param %lld passing convention mismatch for '%s' (expected %s, got %s).\n",
                    (long long)j + 1, pscalPlainName(aname),
                    expectedByRef ? "VAR/OUT" : "value",
                    actualByRef ? "VAR/OUT" : "value");
            compiler_had_error = true;
            return false;
        }
        VarType expectedType = compilerProcPointerParamType(expectedParam);
        VarType actualType = compilerProcPointerParamType(actualParam);
        if (expectedType != actualType) {
            fprintf(stderr,
                    "Type error: proc pointer param %lld type mismatch for '%s' (expected %s, got %s).\n",
                    (long long)j + 1, pscalPlainName(aname),
                    varTypeToString(expectedType),
                    varTypeToString(actualType));
            compiler_had_error = true;
            return false;
        }
    }

    AST* expectedRet = expectedProcPtr->right;
    AST* actualRet = actualDecl->right;
    VarType expectedRetType = expectedRet ? expectedRet->var_type : TYPE_VOID;
    VarType actualRetType = actualRet ? actualRet->var_type : TYPE_VOID;
    if (expectedRetType != actualRetType) {
        fprintf(stderr,
                "Type error: proc pointer return type mismatch for '%s' (expected %s, got %s).\n",
                pscalPlainName(aname),
                varTypeToString(expectedRetType),
                varTypeToString(actualRetType));
        compiler_had_error = true;
        return false;
    }

    return true;
}

static void compileProcedureReferenceArgument(AST* arg_node, BytecodeChunk* chunk, int line) {
    if (!arg_node) {
        emitConstant(chunk, addIntConstant(chunk, 0), line);
        return;
    }

    if (arg_node->type == AST_ADDR_OF &&
        arg_node->left &&
        arg_node->left->token &&
        arg_node->left->token->value) {
        Symbol* psym = resolveProcedureSymbolInScope(arg_node->left->token->value, arg_node, gCurrentProgramRoot);
        if (psym && psym->bytecode_address < 0 && !procedureSymbolNeedsClosureLiteral(psym)) {
            emitConstant(chunk, addStringConstant(chunk, psym->name ? psym->name : arg_node->left->token->value), line);
            return;
        }
        if (psym && emitProcedureReferenceLiteral(psym, chunk, line, arg_node)) {
            return;
        }
    }

    if (arg_node->type == AST_PROCEDURE_CALL &&
        arg_node->child_count == 0 &&
        arg_node->token &&
        arg_node->token->value) {
        Symbol* psym = resolveProcedureSymbolInScope(arg_node->token->value, arg_node, gCurrentProgramRoot);
        if (psym && psym->bytecode_address < 0 && !procedureSymbolNeedsClosureLiteral(psym)) {
            emitConstant(chunk, addStringConstant(chunk, psym->name ? psym->name : arg_node->token->value), line);
            return;
        }
        if (psym && emitProcedureReferenceLiteral(psym, chunk, line, arg_node)) {
            return;
        }
    }

    compileRValue(arg_node, chunk, getLine(arg_node));
}

static bool fieldBaseIsValueOnly(AST* base);
static void compileArrayReadBase(AST* base, BytecodeChunk* chunk, int line) {
    if (!base) {
        fprintf(stderr, "%s: Compiler error: Array access missing base expression.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }

    switch (base->type) {
        case AST_VARIABLE: {
            bool emitted_base = false;
            if (base->token && base->token->value) {
                const char* base_name = base->token->value;
                Symbol* local_const = lookupLocalSymbol(base_name);
                if (local_const && local_const->is_const && local_const->value) {
                    emitConstant(chunk, addConstantToChunk(chunk, local_const->value), line);
                    emitted_base = true;
                } else {
                    Symbol* global_const = lookupGlobalSymbol(base_name);
                    if (global_const && global_const->is_const && global_const->value) {
                        emitConstant(chunk, addConstantToChunk(chunk, global_const->value), line);
                        emitted_base = true;
                    } else {
                        Value* const_val_ptr = findCompilerConstant(base_name);
                        if (const_val_ptr) {
                            emitConstant(chunk, addConstantToChunk(chunk, const_val_ptr), line);
                            emitted_base = true;
                        }
                    }
                }
            }
            if (!emitted_base) {
                compileLValue(base, chunk, getLine(base));
            }
            break;
        }
        case AST_FIELD_ACCESS:
            if (fieldBaseIsValueOnly(base)) {   /* F(x).arr[i] */
                compileRValue(base, chunk, getLine(base));
            } else {
                compileLValue(base, chunk, getLine(base));
            }
            break;
        case AST_DEREFERENCE:
            compileLValue(base, chunk, getLine(base));
            break;
        case AST_ARRAY_ACCESS:
        case AST_PROCEDURE_CALL:
            compileRValue(base, chunk, getLine(base));
            break;
        default:
            compileRValue(base, chunk, getLine(base));
            break;
    }
}

// --- Forward Declarations for Recursive Compilation ---
static void compileNode(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileRValue(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileStatement(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileLValue(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileDefinedFunction(AST* func_decl_node, BytecodeChunk* chunk, int line);
static void compileInlineRoutine(Symbol* proc_symbol, AST* call_node, BytecodeChunk* chunk, int line, bool push_result);
static void compilePrintf(AST* node, BytecodeChunk* chunk, int line);
static void compileArrayReadBase(AST* base, BytecodeChunk* chunk, int line);

// --- Global/Module State for Compiler ---
// The names of the globals declared so far in this compile: an open hash table, at most half full.
static PSCAL_THREAD_LOCAL char** declared_globals = NULL;
static PSCAL_THREAD_LOCAL size_t declared_global_count = 0;
static PSCAL_THREAD_LOCAL size_t declared_global_capacity = 0; // a power of two

static PSCAL_THREAD_LOCAL CompilerConstant* compilerConstants = NULL;
static PSCAL_THREAD_LOCAL int compilerConstantCount = 0;
static PSCAL_THREAD_LOCAL NameIndex compilerConstantIndex;
static PSCAL_THREAD_LOCAL int compilerConstantCapacity = 0;

/* The source file whose constants are being declared or read. Two modules, or a
 * module and the main program, may each have a constant of one name: they were
 * one constant, so `K + 1` in one file read the other's K (D107). A front end
 * that never names a file keeps one set of names. */
static PSCAL_THREAD_LOCAL char* compilerConstantScope = NULL;

void compilerSetConstantScope(const char* scope) {
    char* copy = scope ? strdup(scope) : NULL;
    bytecodeSetEmitFile(copy);
    free(compilerConstantScope);
    compilerConstantScope = copy;
}

const char* compilerGetConstantScope(void) {
    return compilerConstantScope;
}

static bool sameConstantScope(const char* a, const char* b) {
    return (!a && !b) || (a && b && strcmp(a, b) == 0);
}

/* A routine's constants are seen from their declaration to the routine's end,
 * and hide one of the same name outside it. The entries from this index on
 * belong to the routine being parsed or compiled; it is 0 outside routines. */
static PSCAL_THREAD_LOCAL int compilerConstantRoutineBase = 0;

int compilerConstantsEnterRoutine(void) {
    int outer = compilerConstantRoutineBase;
    compilerConstantRoutineBase = compilerConstantCount;
    return outer;
}

void compilerConstantsLeaveRoutine(int outer) {
    while (compilerConstantCount > compilerConstantRoutineBase) {
        compilerConstantCount--;
        free(compilerConstants[compilerConstantCount].name);
        compilerConstants[compilerConstantCount].name = NULL;
        free(compilerConstants[compilerConstantCount].scope);
        compilerConstants[compilerConstantCount].scope = NULL;
        freeValue(&compilerConstants[compilerConstantCount].value);
        freeAST(compilerConstants[compilerConstantCount].text);
    }
    nameIndexCut(&compilerConstantIndex, compilerConstantCount);
    compilerConstantRoutineBase = outer < compilerConstantCount ? outer : compilerConstantCount;
}

/* An instruction on a local slot. Behind slot 255 WIDE_LOCAL and the slot's high byte come before it. */
static void emitLocalOp(BytecodeChunk* chunk, uint8_t opcode, int slot, int line) {
    if (slot > UINT8_MAX) {
        writeBytecodeChunk(chunk, WIDE_LOCAL, line);
        writeBytecodeChunk(chunk, (uint8_t)(slot >> 8), line);
    }
    writeBytecodeChunk(chunk, opcode, line);
    writeBytecodeChunk(chunk, (uint8_t)slot, line);
}

static void freeFunctionCompiler(FunctionCompilerState* fc) {
    for (int i = 0; i < fc->local_count; i++) free(fc->locals[i].name);
    free(fc->locals);
    fc->locals = NULL;
    fc->local_count = fc->local_capacity = 0;
    nameIndexFree(&fc->local_names);
}

/* The newest local that may have this name, and the next older one; -1 at the end. */
static int newestLocalLike(FunctionCompilerState* fc, const char* name) {
    nameIndexCut(&fc->local_names, fc->local_count);
    return nameIndexNewest(&fc->local_names, name, strlen(name));
}

static void initFunctionCompiler(FunctionCompilerState* fc) {
    fc->locals = NULL;
    fc->local_capacity = 0;
    memset(&fc->local_names, 0, sizeof(fc->local_names));
    fc->local_count = 0;
    fc->max_local_count = 0;
    fc->max_slot_used = 0;
    fc->scope_depth = 0;
    fc->name = NULL;
    fc->enclosing = NULL;
    fc->function_symbol = NULL;
    fc->upvalue_count = 0;
    fc->returns_value = false;
    fc->locals_full = false;
    fc->box_block = NULL;
}

static void compilerBeginScope(FunctionCompilerState* fc) {
    if (!fc) return;
    fc->scope_depth++;
}

static void compilerEndScope(FunctionCompilerState* fc) {
    if (!fc) return;
    if (fc->scope_depth > 0) {
        fc->scope_depth--;
    }
}

static int findLocalByName(FunctionCompilerState* fc, const char* name) {
    if (!fc || !name) return -1;
    for (int i = newestLocalLike(fc, name); i >= 0; i = nameIndexOlder(&fc->local_names, i)) {
        CompilerLocal* local = &fc->locals[i];
        if (local->name && strcasecmp(local->name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void addLocal(FunctionCompilerState* fc, const char* name, int line, bool is_ref);

static void registerVarDeclLocals(AST* varDecl, bool emitError) {
    if (!current_function_compiler || !varDecl) return;
    for (int i = 0; i < varDecl->child_count; i++) {
        AST* varNameNode = varDecl->children[i];
        if (!varNameNode || !varNameNode->token || !varNameNode->token->value) continue;
        const char* name = varNameNode->token->value;
        int idx = findLocalByName(current_function_compiler, name);
        if (idx >= 0) {
        CompilerLocal* existing = &current_function_compiler->locals[idx];
        if (existing->depth < 0) {
            existing->depth = current_function_compiler->scope_depth;
            existing->is_ref = false;
            existing->is_captured = false;
            existing->decl_node = varDecl;
            continue;
        }
        if (existing->depth == current_function_compiler->scope_depth) {
            if (existing->decl_node == varDecl) {
                continue;
            }
            if (emitError && !(frontendIsAether() && current_function_compiler->locals_full)) {
                fprintf(stderr, "%s: duplicate variable '%s' in this scope.\n",
                        pscalLineName(getLine(varNameNode)), pscalPlainName(name));
                compiler_had_error = true;
            }
        } else {
            addLocal(current_function_compiler, name, getLine(varNameNode), false);
            CompilerLocal* fresh = &current_function_compiler->locals[current_function_compiler->local_count - 1];
            fresh->decl_node = varDecl;
        }
    } else {
        addLocal(current_function_compiler, name, getLine(varNameNode), false);
        CompilerLocal* fresh = &current_function_compiler->locals[current_function_compiler->local_count - 1];
        fresh->decl_node = varDecl;
    }
}
}


static bool startLoop(int start_address) {
    if (loop_depth + 1 >= loop_capacity) {
        int capacity = loop_capacity ? loop_capacity * 2 : 16;
        Loop* grown = realloc(loop_stack, sizeof(Loop) * (size_t)capacity);
        if (!grown) {
            fprintf(stderr, "Compiler error: out of memory.\n");
            compiler_had_error = true;
            return false;
        }
        loop_stack = grown;
        loop_capacity = capacity;
    }
    loop_depth++;
    loop_stack[loop_depth].start = start_address;
    loop_stack[loop_depth].break_jumps = NULL;
    loop_stack[loop_depth].break_count = 0;
    loop_stack[loop_depth].continue_jumps = NULL;
    loop_stack[loop_depth].continue_count = 0;
    loop_stack[loop_depth].continue_target = -1;
    loop_stack[loop_depth].scope_depth = current_function_compiler ? current_function_compiler->scope_depth : 0;
    loop_stack[loop_depth].is_switch = false;
    return true;
}

static void addBreakJump(BytecodeChunk* chunk, int line) {
    if (loop_depth < 0) {
        fprintf(stderr, "%s: Compiler error: 'break' statement outside of a loop.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    Loop* current_loop = &loop_stack[loop_depth];
    current_loop->break_count++;
    int* temp = realloc(current_loop->break_jumps, sizeof(int) * current_loop->break_count);
    if (!temp) {
        fprintf(stderr, "%s: Compiler error: memory allocation failed for break jumps.\\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    current_loop->break_jumps = temp;

    writeBytecodeChunk(chunk, JUMP, line);
    current_loop->break_jumps[current_loop->break_count - 1] = chunk->count; // Store offset of the operand
    emitInt32(chunk, 0xFFFFFFFF, line); // Placeholder
}

static void patchBreaks(BytecodeChunk* chunk) {
    if (loop_depth < 0) return;
    Loop* current_loop = &loop_stack[loop_depth];
    int jump_target = chunk->count;

    for (int i = 0; i < current_loop->break_count; i++) {
        int jump_offset = current_loop->break_jumps[i];
        patchInt32(chunk, jump_offset, (uint32_t)(jump_target - (jump_offset + 4)));
    }

    if (current_loop->break_jumps) {
        free(current_loop->break_jumps);
        
        current_loop->break_jumps = NULL;
    }
}

static void addContinueJump(BytecodeChunk* chunk, int line) {
    int depth = loop_depth;
    while (depth >= 0 && loop_stack[depth].is_switch) depth--;
    if (depth < 0) {
        fprintf(stderr, "%s: Compiler error: 'continue' statement outside of a loop.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    Loop* current_loop = &loop_stack[depth];
    writeBytecodeChunk(chunk, JUMP, line);
    if (current_loop->continue_target >= 0) {
        int from = chunk->count + 4; // after operand
        int to = current_loop->continue_target;
        int32_t rel = (int32_t)(to - from);
        emitInt32(chunk, (uint32_t)rel, line);
    } else {
        current_loop->continue_count++;
        int* temp = realloc(current_loop->continue_jumps, sizeof(int) * current_loop->continue_count);
        if (!temp) {
            fprintf(stderr, "%s: Compiler error: memory allocation failed for continue jumps.\\n", pscalLineName(line));
            compiler_had_error = true;
            return;
        }
        current_loop->continue_jumps = temp;
        current_loop->continue_jumps[current_loop->continue_count - 1] = chunk->count; // operand offset
        emitInt32(chunk, 0xFFFFFFFF, line);
    }
}

static void patchContinuesTo(BytecodeChunk* chunk, int targetAddress) {
    if (loop_depth < 0) return;
    Loop* current_loop = &loop_stack[loop_depth];
    for (int i = 0; i < current_loop->continue_count; i++) {
        int jump_offset = current_loop->continue_jumps[i];
        patchInt32(chunk, jump_offset, (uint32_t)(targetAddress - (jump_offset + 4)));
    }
    if (current_loop->continue_jumps) {
        free(current_loop->continue_jumps);
        current_loop->continue_jumps = NULL;
    }
    current_loop->continue_count = 0;
}

static void endLoop(void) {
    if (loop_depth < 0) return;

    // This function now only manages the loop depth.
    // The patching and freeing of break_jumps is handled entirely by patchBreaks().
    // A check has been added to catch logic errors where endLoop is called
    // without a preceding patchBreaks() call.
    if (loop_stack[loop_depth].break_jumps != NULL || loop_stack[loop_depth].continue_jumps != NULL) {
        fprintf(stderr, "Compiler internal warning: endLoop called but break_jumps was not freed. Indicates missing patchBreaks() call.\n");
        // Safeguard free, though the call site is the real issue.
        free(loop_stack[loop_depth].break_jumps);
        loop_stack[loop_depth].break_jumps = NULL;
        if (loop_stack[loop_depth].continue_jumps) {
            free(loop_stack[loop_depth].continue_jumps);
            loop_stack[loop_depth].continue_jumps = NULL;
        }
    }

    loop_depth--;
}

static bool isOrdinalLoopControlType(AST* node) {
    if (!node) {
        return false;
    }

    AST* actual_type = resolveTypeAlias(node->type_def);
    if (actual_type && actual_type->type == AST_SUBRANGE) {
        return true;
    }

    if (node->var_type == TYPE_ENUM) {
        return true;
    }

    return isIntlikeType(node->var_type) || isPascalCharType(node->var_type);
}

static bool describeLoopControlTarget(AST* node, char* buffer, size_t buffer_size) {
    if (!buffer || buffer_size == 0 || !node) {
        return false;
    }

    buffer[0] = '\0';
    if (node->type == AST_VARIABLE && node->token && node->token->value) {
        snprintf(buffer, buffer_size, "%s", node->token->value);
        return true;
    }

    if (node->type == AST_FIELD_ACCESS &&
        node->left && node->left->type == AST_VARIABLE &&
        node->left->token && node->left->token->value &&
        node->token && node->token->value) {
        snprintf(buffer, buffer_size, "%s.%s",
                 node->left->token->value, node->token->value);
        return true;
    }

    return false;
}

static bool initLoopControlTargetFromAST(AST* node, LoopControlTarget* out) {
    if (!node || !out) {
        return false;
    }

    memset(out, 0, sizeof(*out));

    if (node->type == AST_VARIABLE && node->token && node->token->value) {
        strncpy(out->base_name, node->token->value, sizeof(out->base_name) - 1);
        out->base_name[sizeof(out->base_name) - 1] = '\0';
        out->is_field = false;
        return true;
    }

    if (node->type != AST_FIELD_ACCESS ||
        !node->left || node->left->type != AST_VARIABLE ||
        !node->left->token || !node->left->token->value ||
        !node->token || !node->token->value) {
        return false;
    }

    char qualified_name[MAX_SYMBOL_LENGTH * 2 + 2];
    Symbol* resolved_symbol = NULL;
    if (resolveUnitQualifiedGlobal(node, qualified_name, sizeof(qualified_name), &resolved_symbol)) {
        return false;
    }

    strncpy(out->base_name, node->left->token->value, sizeof(out->base_name) - 1);
    out->base_name[sizeof(out->base_name) - 1] = '\0';
    strncpy(out->field_name, node->token->value, sizeof(out->field_name) - 1);
    out->field_name[sizeof(out->field_name) - 1] = '\0';
    out->is_field = true;
    return true;
}

static bool pushLoopControlTarget(AST* node) {
    LoopControlTarget target;
    if (!initLoopControlTargetFromAST(node, &target)) {
        return false;
    }

    if (loop_control_depth >= loop_control_capacity) {
        int capacity = loop_control_capacity ? loop_control_capacity * 2 : 16;
        LoopControlTarget* grown = realloc(loop_control_stack, sizeof(LoopControlTarget) * (size_t)capacity);
        if (!grown) {
            fprintf(stderr, "Compiler error: Out of memory for loop control targets.\n");
            compiler_had_error = true;
            return false;
        }
        loop_control_stack = grown;
        loop_control_capacity = capacity;
    }

    loop_control_stack[loop_control_depth++] = target;
    return true;
}

static void popLoopControlTarget(void) {
    if (loop_control_depth > 0) {
        loop_control_depth--;
    }
}

static bool loopControlTargetMatchesAST(const LoopControlTarget* target, AST* node) {
    if (!target || !node) {
        return false;
    }

    if (!target->is_field) {
        return node->type == AST_VARIABLE &&
               node->token && node->token->value &&
               strcasecmp(target->base_name, node->token->value) == 0;
    }

    return node->type == AST_FIELD_ACCESS &&
           node->left && node->left->type == AST_VARIABLE &&
           node->left->token && node->left->token->value &&
           node->token && node->token->value &&
           strcasecmp(target->base_name, node->left->token->value) == 0 &&
           strcasecmp(target->field_name, node->token->value) == 0;
}

static const LoopControlTarget* findReadOnlyLoopControlTarget(AST* node) {
    for (int i = loop_control_depth - 1; i >= 0; i--) {
        if (loopControlTargetMatchesAST(&loop_control_stack[i], node)) {
            return &loop_control_stack[i];
        }
    }
    return NULL;
}

static void reportReadOnlyLoopControlError(int line, const LoopControlTarget* target, const char* action) {
    if (!target) {
        return;
    }

    if (target->is_field) {
        fprintf(stderr,
                "%s: Compiler error: cannot %s FOR loop control variable '%s.%s' inside the loop body.\n",
                pscalLineName(line), action, pscalPlainName(target->base_name), pscalPlainName(target->field_name));
    } else {
        fprintf(stderr,
                "%s: Compiler error: cannot %s FOR loop control variable '%s' inside the loop body.\n",
                pscalLineName(line), action, pscalPlainName(target->base_name));
    }
    compiler_had_error = true;
}

/* The first and last value of an integer type; false for a QWord, whose last
 * an Int64 can't hold, and for any other type. */
static bool integerTypeRange(VarType vt, long long* lo, long long* hi) {
    switch (vt) {
        case TYPE_INT8:   *lo = INT8_MIN;  *hi = INT8_MAX;   return true;
        case TYPE_UINT8:
        case TYPE_BYTE:   *lo = 0;         *hi = UINT8_MAX;  return true;
        case TYPE_INT16:  *lo = INT16_MIN; *hi = INT16_MAX;  return true;
        case TYPE_UINT16:
        case TYPE_WORD:   *lo = 0;         *hi = UINT16_MAX; return true;
        case TYPE_INT32:  *lo = INT32_MIN; *hi = INT32_MAX;  return true;
        case TYPE_UINT32: *lo = 0;         *hi = UINT32_MAX; return true;
        case TYPE_INT64:  *lo = LLONG_MIN; *hi = LLONG_MAX;  return true;
        default: return false;
    }
}

// Pushes the last value a for-loop control variable can take in the loop's
// direction: its type's high (low for downto), or an enum's last (first)
// member. Returns false, pushing nothing, when the range is not known here;
// with no chunk it only answers whether it is.
static bool emitForLoopTypeLimit(AST* var_node, bool is_downto, BytecodeChunk* chunk, int line) {
    long long lo = 0, hi = 0;
    VarType vt = var_node ? var_node->var_type : TYPE_UNKNOWN;
    if (!integerTypeRange(vt, &lo, &hi)) switch (vt) {
        case TYPE_CHAR:   lo = 0;         hi = 255;        break;
        case TYPE_UINT64:
            if (!is_downto) {
                if (chunk) {
                    Value top = makeUInt64(ULLONG_MAX);
                    emitConstant(chunk, addConstantToChunk(chunk, &top), line);
                }
                return true;
            }
            break;
        case TYPE_BOOLEAN:
            if (chunk) {
                writeBytecodeChunk(chunk, is_downto ? CONST_FALSE : CONST_TRUE, line);
            }
            return true;
        case TYPE_ENUM: {
            AST* enum_type = resolveTypeAlias(var_node->type_def);
            if (!enum_type || enum_type->type != AST_ENUM_TYPE || enum_type->child_count == 0) {
                return false;
            }
            AST* member = enum_type->children[is_downto ? 0 : enum_type->child_count - 1];
            if (!member || !member->token) {
                return false;
            }
            if (!chunk) {
                return true;
            }
            AST member_ref;
            memset(&member_ref, 0, sizeof(AST));
            member_ref.type = AST_VARIABLE;
            member_ref.token = member->token;
            member_ref.var_type = TYPE_ENUM;
            member_ref.type_def = enum_type;
            member_ref.parent = var_node;
            compileRValue(&member_ref, chunk, line);
            return true;
        }
        default:
            return false;
    }
    if (chunk) {
        emitConstant(chunk, addIntConstant(chunk, is_downto ? lo : hi), line);
    }
    return true;
}

static bool validateForLoopControlTarget(AST* node, int line) {
    if (!node) {
        fprintf(stderr, "%s: Compiler error: missing FOR loop control variable.\n", pscalLineName(line));
        compiler_had_error = true;
        return false;
    }

    LoopControlTarget target;
    if (!initLoopControlTargetFromAST(node, &target)) {
        fprintf(stderr,
                "%s: Compiler error: FOR loop control variable must be a simple variable or a single record field selector.\n",
                pscalLineName(line));
        compiler_had_error = true;
        return false;
    }

    if (!isOrdinalLoopControlType(node)) {
        char target_desc[MAX_SYMBOL_LENGTH * 2 + 2];
        if (!describeLoopControlTarget(node, target_desc, sizeof(target_desc))) {
            strncpy(target_desc, "<unknown>", sizeof(target_desc) - 1);
            target_desc[sizeof(target_desc) - 1] = '\0';
        }
        fprintf(stderr,
                "%s: Compiler error: FOR loop control variable '%s' must have an ordinal type.\n",
                pscalLineName(line), pscalPlainName(target_desc));
        compiler_had_error = true;
        return false;
    }

    return true;
}

static void compileLoopControlStore(AST* target, BytecodeChunk* chunk, int line) {
    int store_line = getLine(target);
    if (store_line <= 0) {
        store_line = line;
    }

    if (!emitDirectStoreForVariable(target, chunk, store_line)) {
        compileLValue(target, chunk, store_line);
        writeBytecodeChunk(chunk, SWAP, line);
        writeBytecodeChunk(chunk, SET_INDIRECT, line);
    }
}

// Where a Pascal `for` keeps its bound, evaluated once as Free Pascal does:
// a literal is read again, anything else is stored before the loop in a
// scratch local (in a routine) or a hidden global (at program level).
typedef struct {
    int mode;      // 0 the literal itself, 1 a local slot, 2 a global
    int slot;      // mode 1
    int name_idx;  // mode 2
    AST* end_node;
} ForBound;

static bool forBoundIsLiteral(AST* e) {
    if (!e || !e->token || !e->token->value) return false;
    if (e->type == AST_NUMBER) return true;
    return e->type == AST_STRING && e->token->value[0] && !e->token->value[1];
}

static bool pascalHasQWord(AST* e) {
    if (!e || astNoRoomFor(e)) return e != NULL;
    AST* type = resolveTypeAlias(e->type_def);
    if ((type ? type->var_type : e->var_type) == TYPE_UINT64 || e->var_type == TYPE_UINT64) return true;
    if (pascalHasQWord(e->left) || pascalHasQWord(e->right)) return true;
    for (int i = 0; i < e->child_count; i++) {
        if (pascalHasQWord(e->children[i])) return true;
    }
    Value c = evaluateCompileTimeValue(e);
    bool is = VALUE_TYPE(c) == TYPE_UINT64;
    freeValue(&c);
    return is;
}

/* The least and the greatest value the integer expression can have, as far as
 * its form tells: a constant's own, a variable's type's, and those of a sum or
 * a difference of such. */
static bool pascalValueBounds(AST* e, long long* lo, long long* hi, int depth) {
    if (!e || depth > 8) return false;
    if (e->type == AST_BINARY_OP && e->token && (e->token->type == TOKEN_PLUS || e->token->type == TOKEN_MINUS)) {
        long long a = 0, b = 0, c = 0, d = 0;
        if (!pascalValueBounds(e->left, &a, &b, depth + 1) || !pascalValueBounds(e->right, &c, &d, depth + 1)) return false;
        if (e->token->type == TOKEN_PLUS) return !__builtin_add_overflow(a, c, lo) && !__builtin_add_overflow(b, d, hi);
        return !__builtin_sub_overflow(a, d, lo) && !__builtin_sub_overflow(b, c, hi);
    }
    Value c = evaluateCompileTimeValue(e);
    VarType vt = VALUE_TYPE(c);
    bool constant = isIntlikeType(vt) && vt != TYPE_UINT64;
    if (constant) *lo = *hi = VAL_INT(c);
    freeValue(&c);
    if (constant) return true;
    if (e->type != AST_VARIABLE && e->type != AST_FIELD_ACCESS && e->type != AST_ARRAY_ACCESS && e->type != AST_DEREFERENCE) return false;
    AST* type = resolveTypeAlias(e->type_def);
    return integerTypeRange(type && type->var_type != TYPE_VOID && type->var_type != TYPE_UNKNOWN ? type->var_type : e->var_type, lo, hi);
}

/* A FOR loop takes those values of its variable's type that lie between its
 * bounds. Where `bound`, its upper or its lower one, can be outside the type,
 * the variable would never come to it. Says so, and puts the type's last or
 * first value in the place of such a bound on the stack. */
static bool forBoundInType(AST* var_node, AST* bound, bool upper, BytecodeChunk* chunk, int line) {
    long long lo = 0, hi = 0, least = 0, greatest = 0;
    VarType vt = var_node ? var_node->var_type : TYPE_UNKNOWN;
    if (vt == TYPE_UINT64) {
        if (upper || pascalHasQWord(bound)) return false;
    } else if (!integerTypeRange(vt, &lo, &hi) || (vt == TYPE_INT64 && !(upper && pascalHasQWord(bound)))) {
        return false;
    }
    if (pascalValueBounds(bound, &least, &greatest, 0) && (upper ? greatest <= hi : least >= lo)) return false;
    if (!chunk) return true;
    int limit = addIntConstant(chunk, upper ? hi : lo);
    writeBytecodeChunk(chunk, DUP, line);
    emitConstant(chunk, limit, line);
    writeBytecodeChunk(chunk, upper ? GREATER : LESS, line);
    writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
    int inside = chunk->count;
    emitInt32(chunk, 0xFFFFFFFF, line);
    writeBytecodeChunk(chunk, POP, line);
    emitConstant(chunk, limit, line);
    patchInt32(chunk, inside, (uint32_t)(chunk->count - (inside + 4)));
    return true;
}

// The hidden global's declared type: one that holds every value the bound
// can have (a Pascal bound is assignment-compatible with the variable).
static bool forBoundGlobalType(AST* var_node, AST* end_node, VarType* type, const char** name) {
    VarType vt = var_node ? var_node->var_type : TYPE_UNKNOWN;
    switch (vt) {
        case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: case TYPE_INT16: case TYPE_UINT16:
        case TYPE_WORD: case TYPE_INT32: case TYPE_UINT32: case TYPE_INT64:
            *type = TYPE_INT64; *name = "int64"; return true;
        case TYPE_UINT64:
            *type = pascalHasQWord(end_node) ? TYPE_UINT64 : TYPE_INT64;
            *name = *type == TYPE_UINT64 ? "uint64" : "int64";
            return true;
        case TYPE_CHAR: *type = TYPE_CHAR; *name = "char"; return true;
        case TYPE_BOOLEAN: *type = TYPE_BOOLEAN; *name = "boolean"; return true;
        case TYPE_ENUM: {
            // The enum type's registered name: the node itself, the type it
            // names, or the declaration it resolves to.
            AST* td = var_node->type_def;
            const char* n = td ? getTypeNameFromAST(td) : NULL;
            if ((!n || !*n) && td && td->token && td->token->value &&
                (td->type == AST_TYPE_REFERENCE || td->type == AST_VARIABLE || td->type == AST_TYPE_DECL)) {
                n = td->token->value;
            }
            if ((!n || !*n) && td) n = getTypeNameFromAST(resolveTypeAlias(td));
            if (!n || !*n) return false;
            *type = TYPE_ENUM; *name = n; return true;
        }
        default: return false;
    }
}

// Evaluates the bound once into its place (nothing for a literal); returns
// false when there is no place for it, and the loop then reads it each time.
// `checked`: a bound outside the variable's type is to be an error.
static bool forBoundSetup(ForBound* b, AST* var_node, AST* end_node, bool is_downto, bool checked, BytecodeChunk* chunk, int line) {
    b->mode = 0;
    b->end_node = end_node;
    if (forBoundIsLiteral(end_node) && (checked || !forBoundInType(var_node, end_node, !is_downto, NULL, line))) return true;
    if (current_function_compiler) {
        int slot = current_function_compiler->local_count;
        addLocal(current_function_compiler, "__for_bound", line, false);
        if (current_function_compiler->local_count <= slot) return false;
        // A recycled slot keeps its old type tag; RESET_LOCAL clears it so
        // SET_LOCAL takes the bound's own type (see __array_literal_tmp).
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, RESET_LOCAL, slot, line);
        compileRValue(end_node, chunk, getLine(end_node));
        if (!checked) forBoundInType(var_node, end_node, !is_downto, chunk, line);
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, SET_LOCAL, slot, line);
        b->mode = 1;
        b->slot = slot;
        return true;
    }
    VarType gt;
    const char* gname;
    if (!forBoundGlobalType(var_node, end_node, &gt, &gname)) return false;
    char name[64];
    snprintf(name, sizeof(name), "__for_bound_%d", chunk->count);
    int name_idx = addStringConstant(chunk, name);
    emitDefineGlobal(chunk, name_idx, line);
    writeBytecodeChunk(chunk, (uint8_t)gt, line);
    emitConstantIndex16(chunk, addStringConstant(chunk, gname), line);
    compileRValue(end_node, chunk, getLine(end_node));
    if (!checked) forBoundInType(var_node, end_node, !is_downto, chunk, line);
    emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, name_idx, line);
    b->mode = 2;
    b->name_idx = name_idx;
    return true;
}

static void forBoundLoad(const ForBound* b, BytecodeChunk* chunk, int line) {
    if (b->mode == 1) {
        noteLocalSlotUse(current_function_compiler, b->slot);
        emitLocalOp(chunk, GET_LOCAL, b->slot, line);
    } else if (b->mode == 2) {
        emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT, b->name_idx, line);
    } else {
        compileRValue(b->end_node, chunk, getLine(b->end_node));
    }
}

static void forBoundRelease(const ForBound* b) {
    if (b->mode != 1 || !current_function_compiler) return;
    // The scratch local is the last one added; give its slot back.
    FunctionCompilerState* fc = current_function_compiler;
    if (fc->local_count == b->slot + 1) {
        free(fc->locals[b->slot].name);
        fc->locals[b->slot].name = NULL;
        fc->local_count = b->slot;
    }
}

static bool astMatchesLoopControlTarget(AST* candidate, AST* target) {
    LoopControlTarget parsed_target;
    if (!candidate || !target || !initLoopControlTargetFromAST(target, &parsed_target)) {
        return false;
    }
    return loopControlTargetMatchesAST(&parsed_target, candidate);
}

static bool validateLoopBodyReadOnlyWrites(AST* node, AST* target) {
    if (!node || !target || astNoRoomFor(node)) {
        return true;
    }

    int line = getLine(node);
    LoopControlTarget parsed_target;
    if (!initLoopControlTargetFromAST(target, &parsed_target)) {
        return true;
    }

    if (node->type == AST_ASSIGN && node->left && astMatchesLoopControlTarget(node->left, target)) {
        reportReadOnlyLoopControlError(line, &parsed_target, "assign to");
        return false;
    }

    if (node->type == AST_PROCEDURE_CALL && node->token && node->token->value) {
        const char* callee = node->token->value;
        if ((strcasecmp(callee, "inc") == 0 || strcasecmp(callee, "dec") == 0) &&
            node->child_count > 0 &&
            astMatchesLoopControlTarget(node->children[0], target)) {
            reportReadOnlyLoopControlError(line, &parsed_target, "modify with Inc/Dec");
            return false;
        }
    }

    if (node->left && !validateLoopBodyReadOnlyWrites(astOwnLeft(node), target)) {
        return false;
    }
    if (node->right && !validateLoopBodyReadOnlyWrites(node->right, target)) {
        return false;
    }
    if (node->extra && !validateLoopBodyReadOnlyWrites(node->extra, target)) {
        return false;
    }
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i] && !validateLoopBodyReadOnlyWrites(node->children[i], target)) {
            return false;
        }
    }

    return true;
}

static void addLocal(FunctionCompilerState* fc, const char* name, int line, bool is_ref) {
    if (fc->local_count >= MAX_LOCALS) {
        /* Every further variable would say the same, and a variable of the
         * routine's own block is added twice, so Aether says it once. */
        if (!frontendIsAether()) {
            fprintf(stderr, "%s: Compiler error: Too many local variables in one function.\n", pscalLineName(line));
        } else if (!fc->locals_full) {
            fprintf(stderr, "%s: Compiler error: Too many variables in one function: it can hold about %d.\n"
                            "hint: move a part of its work into a function of its own, or keep the values in a list\n",
                    pscalLineName(line), MAX_LOCALS / 2);
        }
        fc->locals_full = true;
        compiler_had_error = true;
        return;
    }
    if (fc->local_count == fc->local_capacity) {
        int capacity = fc->local_capacity ? fc->local_capacity * 2 : 32;
        CompilerLocal* grown = realloc(fc->locals, sizeof(CompilerLocal) * (size_t)capacity);
        if (!grown) EXIT_FAILURE_HANDLER();
        fc->locals = grown;
        fc->local_capacity = capacity;
    }
    nameIndexCut(&fc->local_names, fc->local_count);
    if (!nameIndexAdd(&fc->local_names, name, strlen(name))) EXIT_FAILURE_HANDLER();
    CompilerLocal* local = &fc->locals[fc->local_count++];
    if (fc->local_count > fc->max_local_count) {
        fc->max_local_count = fc->local_count;
    }
    if (fc->local_count > fc->max_slot_used) {
        fc->max_slot_used = fc->local_count;
    }
    local->name = strdup(name);
    local->depth = fc->scope_depth;
    local->is_ref = is_ref;
    local->is_captured = false;
    local->boxed = false;
    local->decl_node = NULL;
    if (fc->function_symbol) pscalExploreLocal(fc->function_symbol->bytecode_address, fc->local_count - 1, name, line);
}

static int resolveLocal(FunctionCompilerState* fc, const char* name) {
    if (!fc) return -1;
    for (int i = newestLocalLike(fc, name); i >= 0; i = nameIndexOlder(&fc->local_names, i)) {
        CompilerLocal* local = &fc->locals[i];
        if (local->depth < 0) continue;
        if (strcasecmp(name, local->name) == 0) {
            return i;
        }
    }
    return -1;
}

/* A Pascal function whose parameter has the function's own name
 * (`function test(var test: longint): longint`): the name means the
 * parameter inside the body, as in Free Pascal and Turbo Pascal, and the
 * result slot is kept under this hidden name (Result still reaches it). */

static int resolveFunctionResultLocal(FunctionCompilerState* fc) {
    if (!fc) return -1;
    int slot = resolveLocal(fc, PASCAL_SHADOWED_RESULT_LOCAL);
    return slot >= 0 ? slot : resolveLocal(fc, fc->name);
}

static void noteLocalSlotUse(FunctionCompilerState* fc, int slot) {
    if (!fc || slot < 0) return;
    int needed = slot + 1;
    if (needed > fc->max_slot_used) {
        fc->max_slot_used = needed;
    }
}

static void updateMaxSlotFromBytecode(FunctionCompilerState* fc, BytecodeChunk* chunk,
                                      int start_offset, int end_offset) {
    if (!fc || !chunk) return;
    int offset = start_offset;
    while (offset < end_offset) {
        uint8_t opcode = chunk->code[offset];
        int slot = -1;
        switch (opcode) {
            case WIDE_LOCAL:
                if (offset + 3 < end_offset) {
                    slot = chunk->code[offset + 1] << 8 | chunk->code[offset + 3];
                }
                break;
            case GET_LOCAL:
            case SET_LOCAL:
            case GET_LOCAL_ADDRESS:
            case INC_LOCAL:
            case DEC_LOCAL:
            case INIT_LOCAL_ARRAY:
            case INIT_LOCAL_FILE:
            case INIT_LOCAL_POINTER:
            case INIT_LOCAL_STRING:
                if (offset + 1 < end_offset) {
                    slot = chunk->code[offset + 1];
                }
                break;
            default:
                break;
        }
        if (slot >= 0) {
            if (slot + 1 > fc->max_slot_used) {
                fc->max_slot_used = slot + 1;
            }
        }
        int instr_len = getInstructionLength(chunk, offset);
        if (instr_len <= 0) {
            instr_len = 1;
        }
        offset += instr_len;
    }
}

static int addUpvalue(FunctionCompilerState* fc, uint16_t index, bool isLocal, bool is_ref, bool source_is_ref) {
    // A boxed local of the enclosing routine: its slot holds the address of
    // the cell, which the upvalue is bound to (is_ref marks the descriptor
    // for the VM), so the routine reads it like any other upvalue.
    if (isLocal && fc->enclosing && index < fc->enclosing->local_count &&
        fc->enclosing->locals[index].boxed) {
        is_ref = true;
        source_is_ref = false;
    }
    for (int i = 0; i < fc->upvalue_count; i++) {
        CompilerUpvalue* up = &fc->upvalues[i];
        if (up->index == index && up->isLocal == isLocal) {
            return i;
        }
    }
    if (fc->upvalue_count >= MAX_UPVALUES) {
        if (!compiler_had_error) {
            fprintf(stderr, "Compiler error: '%s' uses more than %d variables of the routines around it.\n",
                    fc->name ? pscalPlainName(fc->name) : "a routine", MAX_UPVALUES);
        }
        compiler_had_error = true;
        return 0;
    }
    fc->upvalues[fc->upvalue_count].index = index;
    fc->upvalues[fc->upvalue_count].isLocal = isLocal;
    fc->upvalues[fc->upvalue_count].is_ref = is_ref;
    fc->upvalues[fc->upvalue_count].source_is_ref = source_is_ref;
    return fc->upvalue_count++;
}

static int resolveUpvalue(FunctionCompilerState* fc, const char* name) {
    if (!fc->enclosing) return -1;

    /* An enclosing function's `Result` lives in its name's slot; the
     * `result` local is only an alias that is never written. */
    int localIndex = (strcasecmp(name, "result") == 0 &&
                      isCurrentFunctionResultIdentifier(fc->enclosing, name) && fc->enclosing->name)
        ? resolveLocal(fc->enclosing, fc->enclosing->name)
        : resolveLocal(fc->enclosing, name);
    if (localIndex != -1) {
        fc->enclosing->locals[localIndex].is_captured = true;
        bool source_is_ref = fc->enclosing->locals[localIndex].is_ref;
        return addUpvalue(fc, (uint16_t)localIndex, true, false, source_is_ref);
    }

    int upvalueIndex = resolveUpvalue(fc->enclosing, name);
    if (upvalueIndex != -1) {
        // Carry the by-ref-ness of the original VAR parameter down the capture
        // chain so a transitively captured VAR parameter is still addressed
        // through its reference rather than the upvalue cell.
        bool source_is_ref = fc->enclosing->upvalues[upvalueIndex].source_is_ref;
        return addUpvalue(fc, (uint8_t)upvalueIndex, false, false, source_is_ref);
    }

    return -1;
}

/* Gives a constant of Rea what a variable of `type` would hold after an assignment, where kinds may be mixed: a
 * character is a number too, any number but 0 is true. False if there is nothing to do, or no such value. */
static bool reaConvertConstant(Value* value, VarType type) {
    VarType have = VALUE_TYPE(*value);
    bool text = isPascalStringType(have), letter = have == TYPE_CHAR || have == TYPE_WIDECHAR;
    bool number = isIntegerFamilyType(have);
    Value typed;
    if (isIntegerFamilyType(type) && (letter || have == TYPE_BOOLEAN)) {
        typed = makeInt64(letter ? (long long)AS_CHAR(*value) : VAL_INT(*value) != 0);
    } else if (type == TYPE_BOOLEAN && (number || letter)) {
        typed = makeBoolean(letter ? AS_CHAR(*value) != 0 : AS_INTEGER(*value) != 0);
    } else if (isPascalCharType(type) && number && AS_INTEGER(*value) >= 0 && AS_INTEGER(*value) <= 0x10FFFF) {
        typed = AS_INTEGER(*value) > 127 ? makeWideChar((int)AS_INTEGER(*value)) : makeChar((char)AS_INTEGER(*value));
    } else if (isPascalCharType(type) && text && AS_STRING(*value)) {
        uint32_t codepoint = 0;
        size_t length = strlen(AS_STRING(*value)), taken = 0;
        if (length == 1) typed = makeChar(AS_STRING(*value)[0]);
        else if (length > 1 && decodeUtf8Codepoint(AS_STRING(*value), length, &codepoint, &taken) && taken == length) typed = makeWideChar((int)codepoint);
        else return false;
    } else if (isPascalStringType(type) && letter) {
        char bytes[5] = {(char)AS_CHAR(*value)};
        if (have == TYPE_WIDECHAR) bytes[encodeUtf8Codepoint((uint32_t)AS_CHAR(*value), bytes)] = '\0';
        typed = makeString(bytes);
    } else {
        return false;
    }
    freeValue(value);
    *value = typed;
    return true;
}

/* `expr` is the constant's expression: a Currency takes a literal's digits exactly. */
static void constantTakesType(Value* value, VarType type, const AST* expr) {
    VarType have = VALUE_TYPE(*value);
    if (frontendIsRea() && have != type && reaConvertConstant(value, type)) return;
    /* What an Aether constant's declared type does is part of the language's decisions (D140). */
    if (have == type || frontendIsAether()) return;
    Value typed;
    bool number = isRealType(have) || isIntegerFamilyType(have);
    if (isRealType(type) && (frontendIsPascal() ? number : IS_NUMERIC(*value))) {
        memset(&typed, 0, sizeof(typed));
        SET_VALUE_TYPE(&typed, type);
        bool negative = false;
        if (expr && expr->type == AST_UNARY_OP && expr->token && expr->left &&
            (expr->token->type == TOKEN_MINUS || expr->token->type == TOKEN_PLUS)) {
            negative = expr->token->type == TOKEN_MINUS;
            expr = expr->left;
        }
        int64_t raw = 0;
        if (type == TYPE_CURRENCY && expr && expr->type == AST_NUMBER && expr->token &&
            pscalCurrencyFromDecimalText(expr->token->value, negative, &raw)) {
            typed.bits = (uint64_t)raw;
        } else if (type == TYPE_CURRENCY && !isRealType(have)) {
            SET_INT_VALUE(&typed, AS_INTEGER(*value));
        } else {
            setRealFrom(&typed, *value);
        }
    } else if (IS_INTLIKE(*value) && have != TYPE_BOOLEAN && have != TYPE_CHAR && have != TYPE_ENUM &&
               (type == TYPE_UINT64 || (type == TYPE_INT64 && have != TYPE_UINT64))) {
        typed = type == TYPE_UINT64 ? makeUInt64((unsigned long long)AS_INTEGER(*value)) : makeInt64(AS_INTEGER(*value));
    } else {
        return;
    }
    freeValue(value);
    *value = typed;
}

/* Rea's / is real division, in a constant too: `const float DT = 1 / 60;` was 0. An integer constant and an
 * array's bound keep the whole part. */
static PSCAL_THREAD_LOCAL bool gSlashIsReal = false;

Value evaluateConstantDeclaration(AST* expr, VarType type) {
    if (type == TYPE_LONG_DOUBLE && (frontendIsPascal() || frontendIsRea())) becomeExtended(expr);
    bool outer = gSlashIsReal;
    gSlashIsReal = frontendIsRea() && !isIntlikeType(type);
    Value value = evaluateCompileTimeValue(expr);
    gSlashIsReal = outer;
    constantTakesType(&value, type, expr);
    return value;
}

/* What Pascal declares as a string is one: 'x' alone is a character, and a string[3] keeps three. */
static void pascalConstantTakesString(Value* value, AST* type) {
    AST* actual = frontendIsPascal() && type ? resolveTypeAlias(type) : NULL;
    if (!actual || actual->var_type != TYPE_STRING) return;
    char letter[2] = {VALUE_TYPE(*value) == TYPE_CHAR ? (char)AS_CHAR(*value) : '\0', '\0'};
    const char* text = letter[0] ? letter : VALUE_TYPE(*value) == TYPE_STRING ? AS_STRING(*value) : NULL;
    long long room = pascalShortStringCap(type);
    if (!text || (text != letter && (room <= 0 || strlen(text) <= (size_t)room))) return;
    Value typed = makeStringLen(text, room > 0 && strlen(text) > (size_t)room ? (size_t)room : strlen(text));
    freeValue(value);
    *value = typed;
}

/* An array's element also keeps its length: the program may write a longer text there. */
static void pascalElementTakesString(Value* value, AST* type) {
    pascalConstantTakesString(value, type);
    long long room = frontendIsPascal() && VALUE_TYPE(*value) == TYPE_STRING ? pascalShortStringCap(type) : 0;
    StringObj* string = room > 0 ? PSCAL_VALUE_PTR(*value, StringObj) : NULL;
    char* wider = string ? realloc(string->buffer, (size_t)room + 1) : NULL;
    if (!wider) return;
    string->buffer = wider;
    string->max_length = (int)room;
}

/* A whole number that its type has no room for wraps, as Free Pascal stores it. */
static void pascalConstantWraps(Value* value, AST* type) {
    VarType kind = TYPE_VOID;
    long long low = 0, high = 0;
    if (!frontendIsPascal() || !type || !isIntegerFamilyType(VALUE_TYPE(*value)) || resolveTypeAlias(type)->type == AST_SUBRANGE ||
        !pascalOrdinalParamRange(type, &kind, &low, &high) || !isIntegerFamilyType(kind)) return;
    long long number = AS_INTEGER(*value);
    if (number >= low && number <= high) return;
    SET_VALUE_TYPE(value, kind);
    SET_INT_VALUE(value, number);
}

/* Pascal: whether a constant, or an element of one, is given a value of its type. If not, an error is printed. */
static bool pascalValueIsOfType(const char* what, const Value* value, AST* type, int line) {
    AST* wanted = frontendIsPascal() && type ? resolveTypeAlias(type) : NULL;
    if (!wanted) return true;
    VarType want = wanted->var_type, have = VALUE_TYPE(*value);
    const char* enumeration = want == TYPE_ENUM ? pascalEnumBaseName(type) : NULL;
    const char* found = have == TYPE_ENUM ? AS_ENUM(*value).enum_name : NULL;
    bool fits = true;
    if (want == TYPE_ENUM) fits = have == want && (!enumeration || !found || strcasecmp(enumeration, found) == 0);
    else if (want == TYPE_BOOLEAN || want == TYPE_CHAR) fits = have == want;
    else if (isIntegerFamilyType(want)) fits = isIntegerFamilyType(have);
    else if (isRealType(want)) fits = isRealType(have) || isIntegerFamilyType(have);
    else if (isPascalStringType(want)) fits = isPascalStringType(have) || isPascalCharType(have);
    if (fits) return true;
    fprintf(stderr, "%s: Compiler Error: %s expects type %s but got %s.\n", pscalLineName(line), what,
            enumeration ? pscalPlainName(enumeration) : varTypeToString(want), found ? pscalPlainName(found) : varTypeToString(have));
    compiler_had_error = true;
    return false;
}

/* Whether a variable of the type `want` takes a value of the type `have` in Pascal: true where either is one this
 * doesn't look at. A number is no Boolean and no Char, and only a real takes a real. */
static bool pascalScalarTakes(VarType want, VarType have) {
    bool plain = isIntegerFamilyType(have) || isRealType(have) || have == TYPE_BOOLEAN || isPascalCharType(have) ||
                 isPascalStringType(have) || have == TYPE_ENUM || have == TYPE_SET || have == TYPE_RECORD || have == TYPE_ARRAY ||
                 have == TYPE_NIL;
    if (!plain) return true;
    if (want == TYPE_BOOLEAN) return have == want;
    if (isPascalCharType(want)) return isPascalCharType(have) || isPascalStringType(have);   /* 'x' may be either */
    if (want == TYPE_ENUM) return have == want;
    if (isIntegerFamilyType(want)) return isIntegerFamilyType(have);
    if (isRealType(want)) return isRealType(have) || isIntegerFamilyType(have);
    return true;
}

/* Reports a value in a place where Pascal takes another type; false then. */
static bool pascalTakesValue(const char* what, VarType want, AST* value, int line) {
    if (!frontendIsPascal() || !value || pascalScalarTakes(want, value->var_type)) return true;
    fprintf(stderr, "%s: Compiler Error: %s expects type %s but got %s.\n", pscalLineName(line > 0 ? line : getLine(value)),
            what, varTypeToString(want), varTypeToString(value->var_type));
    compiler_had_error = true;
    return false;
}

/* An index is a whole number, a Char, a Boolean or a value of an enumeration. */
static void pascalCheckIndex(AST* index, int line) {
    if (index && (isRealType(index->var_type) || index->var_type == TYPE_STRING || index->var_type == TYPE_UNICODE_STRING))
        pascalTakesValue("the index", TYPE_INTEGER, index, line);
}

/* The same for the type as the declaration has it, which may be an alias or missing. */
Value evaluateTypedConstant(AST* expr, AST* type) {
    Value value = evaluateConstantDeclaration(expr, type ? resolveTypeAlias(type)->var_type : TYPE_UNKNOWN);
    pascalConstantTakesString(&value, type);
    pascalConstantWraps(&value, type);
    return value;
}

/* Turns `node` into the literal that stands for `value` in a program's text. For a value that has none, as an
 * array, nothing is done and the result is false. */
bool becomeLiteral(AST* node, const Value* value) {
    char number[64];
    char bytes[5] = {0};
    Token literal = {.type = TOKEN_INTEGER_CONST, .value = number, .line = node->token ? node->token->line : getLine(node)};
    ASTNodeType kind = AST_NUMBER;
    VarType type = VALUE_TYPE(*value);
    int i_val = 0;
    if (isRealType(type)) {
        literal.type = TOKEN_REAL_CONST;
        snprintf(number, sizeof(number), "%.*Lg", type == TYPE_LONG_DOUBLE ? LDBL_DECIMAL_DIG : 17, VAL_REAL_LD(*value));
    } else if (type == TYPE_BOOLEAN) {
        kind = AST_BOOLEAN;
        i_val = VAL_INT(*value) != 0;
        literal.type = i_val ? TOKEN_TRUE : TOKEN_FALSE;
        literal.value = i_val ? "true" : "false";
    } else if (type == TYPE_CHAR || type == TYPE_WIDECHAR) {
        kind = AST_STRING;
        literal.type = TOKEN_STRING_CONST;
        literal.value = bytes;
        if (type == TYPE_CHAR) bytes[0] = (char)AS_CHAR(*value);
        i_val = type == TYPE_CHAR ? 1 : (int)encodeUtf8Codepoint((uint32_t)AS_CHAR(*value), bytes);
        literal.length = (size_t)i_val;
    } else if (isPascalStringType(type)) {
        const StringObj* string = PSCAL_VALUE_PTR(*value, StringObj);
        kind = AST_STRING;
        literal.type = TOKEN_STRING_CONST;
        literal.value = string && string->buffer ? string->buffer : "";
        i_val = (int)strlen(literal.value);
    } else if (type == TYPE_ENUM) {
        const EnumObj* choice = PSCAL_VALUE_PTR(*value, EnumObj);
        if (!choice || !choice->enum_name) return false;
        kind = AST_ENUM_VALUE;
        literal.type = TOKEN_IDENTIFIER;
        literal.value = (char*)choice->enum_name;
        i_val = choice->ordinal;
    } else if (type == TYPE_NIL) {
        kind = AST_NIL;
        literal.type = TOKEN_NIL;
        literal.value = "nil";
    } else if (isIntlikeType(type)) {
        if (type == TYPE_UINT64) snprintf(number, sizeof(number), "%llu", (unsigned long long)VAL_UINT(*value));
        else snprintf(number, sizeof(number), "%lld", (long long)VAL_INT(*value));
    } else {
        return false;
    }
    if (!literal.length) literal.length = strlen(literal.value);
    Token* token = copyToken(&literal);
    freeAST(astOwnLeft(node));
    freeAST(node->right);
    freeAST(node->extra);
    for (int i = 0; i < node->child_count; i++) freeAST(node->children[i]);
    free(node->children);
    freeToken(node->token);
    node->left = node->right = node->extra = node->type_def = NULL;
    node->children = NULL;
    node->child_count = node->child_capacity = 0;
    node->token = token;
    node->type = kind;
    node->i_val = i_val;
    setTypeAST(node, type);
    return true;
}

static Value constDeclValue(AST* node) {
    return evaluateTypedConstant(node->left, node->right);
}

/* False, with an error printed, when a declaration gives its constant no value, or in Pascal one of another type.
 * `mistakes` is what gConstantMistakes was before its value was worked out: a mistake has been told already. */
static bool constantHasValue(AST* node, const Value* value, unsigned mistakes) {
    const char* name = pscalPlainName(node->token->value);
    if (VALUE_TYPE(*value) == TYPE_VOID || VALUE_TYPE(*value) == TYPE_UNKNOWN) {
        if (gConstantMistakes == mistakes) {
            fprintf(stderr, "%s: Constant '%s' must be compile-time evaluable.\n", pscalLineName(getLine(node)), name);
        }
        compiler_had_error = true;
        return false;
    }
    char what[MAX_SYMBOL_LENGTH + 16];
    snprintf(what, sizeof(what), "constant '%s'", name);
    if (!pascalValueIsOfType(what, value, node->right, getLine(node))) return false;
    pascalWarnConstantArgRange(node->right, node->left, getLine(node));
    return true;
}

// Helper to add a constant during compilation
void addCompilerConstant(const char* name_original_case, const Value* value, int line) {
    if (compilerConstantCount >= compilerConstantCapacity) {
        int capacity = compilerConstantCapacity ? compilerConstantCapacity * 2 : 64;
        CompilerConstant* grown = realloc(compilerConstants, sizeof(CompilerConstant) * (size_t)capacity);
        if (!grown) {
            fprintf(stderr, "%s: Compiler error: Out of memory for a constant.\n", pscalLineName(line));
            // Do not free value; caller is responsible.
            compiler_had_error = true;
            return;
        }
        compilerConstants = grown;
        compilerConstantCapacity = capacity;
    }
    char canonical_name[MAX_SYMBOL_LENGTH];
    strncpy(canonical_name, name_original_case, sizeof(canonical_name) - 1);
    canonical_name[sizeof(canonical_name) - 1] = '\0';
    toLowerString(canonical_name);

    /* `shapes.UNIT` is one constant, whichever file reads it. */
    const char* scope = strchr(canonical_name, '.') ? NULL : compilerConstantScope;
    /* In a routine, only its own constants can be redefined; one outside it
     * is hidden by a new entry. */
    for (int i = nameIndexNewest(&compilerConstantIndex, canonical_name, strlen(canonical_name));
         i >= compilerConstantRoutineBase; i = nameIndexOlder(&compilerConstantIndex, i)) {
        if (compilerConstants[i].name && strcmp(compilerConstants[i].name, canonical_name) == 0 &&
            sameConstantScope(compilerConstants[i].scope, scope)) {
            /* Aether reports a const declared twice itself (NAME-001); two
             * modules each exporting `shared` is legal, used qualified, and
             * this uncoded line printed on that valid program, with an `L2`
             * from neither file (a model tester, 2026-11-30). Rea reports it, too. */
            if (!frontendIsAether() && !frontendIsRea())
                fprintf(stderr, "%s: Compiler warning: Constant '%s' redefined.\n", pscalLineName(line), pscalPlainName(name_original_case));
            freeValue(&compilerConstants[i].value);
            
            // <<<< FIX: Pass 'value' directly, not its address. >>>>
            compilerConstants[i].value = makeCopyOfValue(value);
            freeAST(compilerConstants[i].text);
            compilerConstants[i].text = NULL;

            // <<<< FIX: Remove this free. Caller is responsible. >>>>
            // freeValue(&value);
            return;
        }
    }

    // This block handles adding a NEW constant.
    char* name = strdup(canonical_name);
    if (!name || !nameIndexAdd(&compilerConstantIndex, name, strlen(name))) {
        free(name);
        fprintf(stderr, "%s: Compiler error: Out of memory for a constant.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    compilerConstants[compilerConstantCount].name = name;
    compilerConstants[compilerConstantCount].scope = scope ? strdup(scope) : NULL;
    
    // <<<< FIX: Pass 'value' directly, not its address. >>>>
    compilerConstants[compilerConstantCount].value = makeCopyOfValue(value);
    compilerConstants[compilerConstantCount].text = NULL;
    
    compilerConstantCount++;
    
    // <<<< FIX: Remove this free. Caller is responsible. >>>>
    // freeValue(&value);
}

static void constantKey(const char* name, char key[MAX_SYMBOL_LENGTH]) {
    snprintf(key, MAX_SYMBOL_LENGTH, "%s", name);
    toLowerString(key);
}

/* This file's own, then one that belongs to every file, then any file's: the
 * last keeps what a name meant before constants had a file. */
static CompilerConstant* findConstantEntry(const char* name) {
    char key[MAX_SYMBOL_LENGTH];
    constantKey(name, key);
    CompilerConstant *any = NULL, *shared = NULL;
    /* Newest first: a routine's constant hides an outer one. */
    for (int i = nameIndexNewest(&compilerConstantIndex, key, strlen(key)); i >= 0; i = nameIndexOlder(&compilerConstantIndex, i)) {
        CompilerConstant* constant = &compilerConstants[i];
        if (!constant->name || strcmp(constant->name, key) != 0) continue;
        if (sameConstantScope(constant->scope, compilerConstantScope)) return constant;
        if (!constant->scope && !shared) shared = constant;
        if (!any) any = constant;
    }
    return shared ? shared : any;
}

// Helper to find a compile-time constant
Value* findCompilerConstant(const char* name_original_case) {
    if (current_class_const_table) {
        char key[MAX_SYMBOL_LENGTH];
        constantKey(name_original_case, key);
        Symbol* sym = hashTableLookup(current_class_const_table, key);
        if (sym && sym->value) return sym->value;
    }
    CompilerConstant* constant = findConstantEntry(name_original_case);
    return constant ? &constant->value : NULL;
}

void setCompilerConstantText(const char* name, AST* text) {
    CompilerConstant* constant = findConstantEntry(name);
    if (!constant) return;
    freeAST(constant->text);
    constant->text = copyAST(text);
}

AST* compilerConstantText(const char* name) {
    CompilerConstant* constant = findConstantEntry(name);
    return constant ? constant->text : NULL;
}

// New function for parser/compiler to evaluate simple constant expressions
static bool compileTimeValueToUtf8(const Value *value, const char **out_text, char encoded[5]) {
    if (!value || !out_text) {
        return false;
    }
    *out_text = NULL;
    if (isPascalStringType(value->type)) {
        *out_text = AS_STRING(*value) ? AS_STRING(*value) : "";
        return true;
    }
    if (VALUE_TYPE(*value) == TYPE_CHAR) {
        encoded[0] = (char)AS_CHAR(*value);
        encoded[1] = '\0';
        *out_text = encoded;
        return true;
    }
    if (VALUE_TYPE(*value) == TYPE_WIDECHAR) {
        encodeUtf8Codepoint((uint32_t)AS_CHAR(*value), encoded);
        *out_text = encoded;
        return true;
    }
    return false;
}

static Value foldCompileTimeStringConcat(const Value *left_val, const Value *right_val) {
    char left_encoded[5] = {0};
    char right_encoded[5] = {0};
    const char *left_text = NULL;
    const char *right_text = NULL;

    if (!compileTimeValueToUtf8(left_val, &left_text, left_encoded) ||
        !compileTimeValueToUtf8(right_val, &right_text, right_encoded)) {
        return makeVoid();
    }

    size_t left_len = strlen(left_text);
    size_t right_len = strlen(right_text);
    char *combined = (char *)malloc(left_len + right_len + 1);
    if (!combined) {
        fprintf(stderr, "Compile-time Error: Out of memory folding string concatenation.\n");
        return makeVoid();
    }

    memcpy(combined, left_text, left_len);
    memcpy(combined + left_len, right_text, right_len);
    combined[left_len + right_len] = '\0';

    bool result_unicode =
        VALUE_TYPE(*left_val) == TYPE_UNICODE_STRING || VALUE_TYPE(*right_val) == TYPE_UNICODE_STRING ||
        VALUE_TYPE(*left_val) == TYPE_WIDECHAR || VALUE_TYPE(*right_val) == TYPE_WIDECHAR;
    Value result = result_unicode
        ? makeUnicodeStringLen(combined, left_len + right_len)
        : makeStringLen(combined, left_len + right_len);
    free(combined);
    return result;
}

// A Pascal decimal integer literal past INT64_MAX that fits 64 bits
// unsigned (18446744073709551615, qword's high): its value as a UINT64.
// atoll() clamped it to INT64_MAX. Aether has no unsigned 64-bit type to hold
// one, and its parser refuses such a number.
static bool decimalLiteralAboveInt64(const char* text, unsigned long long* out) {
    if (frontendIsAether() || !text || !isdigit((unsigned char)text[0])) {
        return false;
    }
    errno = 0;
    char* end = NULL;
    unsigned long long v = strtoull(text, &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || v <= (unsigned long long)LLONG_MAX) {
        return false;
    }
    if (out) {
        *out = v;
    }
    return true;
}

/* A mistake in a constant expression is told once: the parser works the expression out, and the compiler again. */
static void reportConstantMistake(const AST* node, const char* format, const char* what) {
    int line = node->token ? node->token->line : 0;
    int column = node->token ? node->token->column : 0;
    gConstantMistakes++;
    for (unsigned i = 0; i < gToldCount && i < MISTAKES_KEPT; i++) {
        if (gTold[i].line == line && gTold[i].column == column && gTold[i].format == format) return;
    }
    gTold[gToldCount % MISTAKES_KEPT].line = line;
    gTold[gToldCount % MISTAKES_KEPT].column = column;
    gTold[gToldCount++ % MISTAKES_KEPT].format = format;
    if (line > 0) fprintf(stderr, "%s: ", pscalLineName(line));
    fputs("Compile-time Error: ", stderr);
    fprintf(stderr, format, what);
    fputs(" in constant expression.\n", stderr);
}

/* Free Pascal's functions that fold in a constant expression: Sqr, Abs, Odd,
 * Succ, Pred, Trunc, Round, Frac, Int, Length of a string, Pi, and the real
 * functions Sqrt, Sin, Cos, Exp, Ln and ArcTan. True with *out set when the
 * call folds; false leaves the call for the other cases (and the run time). */
static bool pascalFoldConstantCall(const char* name, AST* node, Value* out) {
    int argc = node ? node->child_count : 0;
    if (strcasecmp(name, "pi") == 0 && argc == 0) {
        *out = makeDouble(3.14159265358979323846);
        return true;
    }
    if (argc != 1) return false;
    static const char* const kNames[] = {
        "sqr", "abs", "odd", "succ", "pred", "trunc", "round", "frac", "int", "length",
        "sqrt", "sin", "cos", "exp", "ln", "arctan",
    };
    bool known = false;
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        if (strcasecmp(name, kNames[i]) == 0) { known = true; break; }
    }
    if (!known) return false;
    Value arg = evaluateCompileTimeValue(node->children[0]);
    VarType t = VALUE_TYPE(arg);
    bool isInt = isIntlikeType(t) && t != TYPE_BOOLEAN && t != TYPE_CHAR && t != TYPE_ENUM;
    bool isReal = isRealType(t);
    bool ok = false;
    if (strcasecmp(name, "length") == 0) {
        if (t == TYPE_STRING && AS_STRING(arg)) {
            *out = makeInt((long long)strlen(AS_STRING(arg)));
            ok = true;
        } else if (t == TYPE_CHAR) {
            *out = makeInt(1);
            ok = true;
        }
    } else if (strcasecmp(name, "succ") == 0 || strcasecmp(name, "pred") == 0) {
        int step = (tolower((unsigned char)name[0]) == 's') ? 1 : -1;
        bool overflows;
        if (isInt) {
            ok = pscalFoldIntegers(TOKEN_PLUS, arg, makeInt(step), out, &overflows) && !overflows;
        } else if (t == TYPE_CHAR) {
            int c = AS_CHAR(arg) + step;
            if (c >= 0 && c <= 255) {
                *out = makeChar(c);
                ok = true;
            }
        } else if (t == TYPE_BOOLEAN) {
            ok = (VAL_INT(arg) != 0) == (step < 0);
            if (ok) *out = makeBoolean(step > 0);
        } else if (t == TYPE_ENUM) {
            *out = pscalEnumNeighbour(arg, step);
            ok = VALUE_TYPE(*out) == TYPE_ENUM;
        }
    } else if (strcasecmp(name, "odd") == 0) {
        if (isInt) {
            *out = makeBoolean((AS_INTEGER(arg) & 1) != 0);
            ok = true;
        }
    } else if (strcasecmp(name, "sqr") == 0 || strcasecmp(name, "abs") == 0) {
        bool sq = (tolower((unsigned char)name[0]) == 's');
        if (isInt) {
            bool overflows;
            if (sq) ok = pscalFoldIntegers(TOKEN_MUL, arg, arg, out, &overflows);
            else if (wideIntOf(arg).neg) ok = pscalFoldIntegers(TOKEN_MINUS, makeInt(0), arg, out, &overflows);
            else ok = pscalFoldIntegers(TOKEN_PLUS, makeInt(0), arg, out, &overflows);
        } else if (isReal) {
            long double v = AS_REAL(arg);
            *out = makeDouble((double)(sq ? v * v : fabsl(v)));
            ok = true;
        }
    } else if (isInt || isReal) {
        long double v = asLd(arg);
        if (strcasecmp(name, "trunc") == 0 || strcasecmp(name, "round") == 0) {
            /* Free Pascal rounds half to even, as the run time does. */
            v = tolower((unsigned char)name[0]) == 't' ? truncl(v) : nearbyintl(v);
            ok = v >= -9223372036854775808.0L && v < 9223372036854775808.0L;
            if (ok) *out = pscalIntResultNarrow((long long)v);
            else reportConstantMistake(node, "%s does not fit an Int64", pscalPlainName(name));
        } else if (strcasecmp(name, "frac") == 0) {
            *out = makeDouble((double)(v - truncl(v)));
            ok = true;
        } else if (strcasecmp(name, "int") == 0) {
            *out = makeDouble((double)truncl(v));
            ok = true;
        } else if (strcasecmp(name, "sqrt") == 0 && v >= 0) {
            *out = makeDouble(sqrt((double)v));
            ok = true;
        } else if (strcasecmp(name, "sin") == 0) {
            *out = makeDouble(sin((double)v));
            ok = true;
        } else if (strcasecmp(name, "cos") == 0) {
            *out = makeDouble(cos((double)v));
            ok = true;
        } else if (strcasecmp(name, "exp") == 0) {
            *out = makeDouble(exp((double)v));
            ok = true;
        } else if (strcasecmp(name, "ln") == 0 && v > 0) {
            *out = makeDouble(log((double)v));
            ok = true;
        } else if (strcasecmp(name, "arctan") == 0) {
            *out = makeDouble(atan((double)v));
            ok = true;
        }
    }
    freeValue(&arg);
    return ok;
}

// One member of a set literal written as a literal: an integer number or a
// one-character string (a Char). Names are left alone: a local can shadow a
// constant of the same name.
static bool setLiteralMemberOrdinal(AST* m, long long* out) {
    if (!m || !m->token || !m->token->value) return false;
    if (m->type == AST_NUMBER) {
        if (m->var_type == TYPE_REAL || m->var_type == TYPE_FLOAT || m->token->type == TOKEN_REAL_CONST) return false;
        Value v = evaluateCompileTimeValue(m);
        bool ok = isIntlikeType(VALUE_TYPE(v)) && VALUE_TYPE(v) != TYPE_UINT64;
        if (ok) *out = VAL_INT(v);
        freeValue(&v);
        return ok;
    }
    if (m->type == AST_STRING && m->token->value[0] && !m->token->value[1] &&
        (unsigned char)m->token->value[0] < 0x80) {
        *out = (unsigned char)m->token->value[0];
        return true;
    }
    /* Pascal: a named constant or an enumeration value ([pmRead, pmWrite]
     * in a typed constant). */
    if (frontendIsPascal() && (m->type == AST_VARIABLE || m->type == AST_PROCEDURE_CALL)) {
        Value v = evaluateCompileTimeValue(m);
        bool ok = true;
        if (VALUE_TYPE(v) == TYPE_ENUM) *out = AS_ENUM(v).ordinal;
        else if (VALUE_TYPE(v) == TYPE_CHAR) *out = (unsigned char)AS_CHAR(v);
        else if (VALUE_TYPE(v) == TYPE_BOOLEAN) *out = VAL_INT(v) ? 1 : 0;
        else if (isIntlikeType(VALUE_TYPE(v)) && VALUE_TYPE(v) != TYPE_UINT64) *out = VAL_INT(v);
        else ok = false;
        freeValue(&v);
        return ok;
    }
    return false;
}

// `[0, 1]`, `['a'..'f', 'x']`: a set literal whose members are all literals
// becomes one set constant, built as MAKE_SET_SINGLETON / MAKE_SET_RANGE and
// ADD would build it at run time (members in order, each once), instead of
// being built on the heap every time the expression runs. A wide range is
// left to run time, which reports one too large.
static bool foldConstantSetLiteral(AST* node, Value* out) {
    long long ords[256];
    int count = 0;
    for (int i = 0; i < node->child_count; i++) {
        AST* member = node->children[i];
        long long lo, hi;
        if (!member) return false;
        if (member->type == AST_SUBRANGE) {
            if (!setLiteralMemberOrdinal(member->left, &lo) || !setLiteralMemberOrdinal(member->right, &hi)) return false;
        } else {
            if (!setLiteralMemberOrdinal(member, &lo)) return false;
            hi = lo;
        }
        if (hi >= lo && hi - lo >= 256) return false;
        for (long long v = lo; v <= hi; v++) {
            bool seen = false;
            for (int k = 0; k < count; k++) {
                if (ords[k] == v) { seen = true; break; }
            }
            if (seen) continue;
            if (count >= 256) return false;
            ords[count++] = v;
        }
    }
    Value set = makeValueForType(TYPE_SET, NULL, NULL);
    SetObj* so = PSCAL_VALUE_PTR(set, SetObj);
    if (!so) {
        freeValue(&set);
        return false;
    }
    if (count > 0) {
        so->set_values = (long long*)malloc(sizeof(long long) * (size_t)count);
        if (!so->set_values) {
            freeValue(&set);
            return false;
        }
        memcpy(so->set_values, ords, sizeof(long long) * (size_t)count);
        so->set_size = count;
        so->capacity = count;
    }
    *out = set;
    return true;
}

/* Pascal: A + B, A - B and A * B of constant sets (const HexDigits =
 * Digits + ['a'..'f']). False when the operator is not one of those. */
static bool foldConstantSetOp(TokenType op, const Value* a, const Value* b, Value* out) {
    if (op != TOKEN_PLUS && op != TOKEN_MINUS && op != TOKEN_MUL) return false;
    SetObj* sa = PSCAL_VALUE_PTR(*a, SetObj);
    SetObj* sb = PSCAL_VALUE_PTR(*b, SetObj);
    int na = sa ? sa->set_size : 0, nb = sb ? sb->set_size : 0;
    long long* ords = (long long*)malloc(sizeof(long long) * (size_t)(na + nb + 1));
    if (!ords) return false;
    int count = 0;
    for (int i = 0; i < na; i++) {
        long long v = sa->set_values[i];
        bool inB = false;
        for (int k = 0; k < nb; k++) if (sb->set_values[k] == v) { inB = true; break; }
        if (op == TOKEN_PLUS || (op == TOKEN_MINUS && !inB) || (op == TOKEN_MUL && inB)) ords[count++] = v;
    }
    if (op == TOKEN_PLUS) {
        for (int k = 0; k < nb; k++) {
            long long v = sb->set_values[k];
            bool seen = false;
            for (int i = 0; i < count; i++) if (ords[i] == v) { seen = true; break; }
            if (!seen) ords[count++] = v;
        }
    }
    Value set = makeValueForType(TYPE_SET, NULL, NULL);
    SetObj* so = PSCAL_VALUE_PTR(set, SetObj);
    if (!so) { free(ords); freeValue(&set); return false; }
    if (count > 0) {
        so->set_values = ords;
        so->set_size = count;
        so->capacity = count;
    } else {
        free(ords);
    }
    *out = set;
    return true;
}

/* `and` / `or` work on bits when the node is not a truth value and its left
 * operand is an integer, and also, in Pascal, whenever the left operand is a
 * plain integer (not Boolean or Char) and the right one is not Boolean. */
/* The width of a not/and/or/xor operand as Free Pascal sees it: the widest
 * of its operands, so a QWord inside keeps the result 64 bits. */
static VarType pasBitOpWidth(AST *n) {
    if (!n || astNoRoomFor(n)) return TYPE_UNKNOWN;
    AST *td = resolveTypeAlias(n->type_def);
    VarType own = td ? td->var_type : n->var_type;
    TokenType op = n->token ? n->token->type : TOKEN_UNKNOWN;
    if (n->type == AST_UNARY_OP && op == TOKEN_NOT) {
        VarType t = pasBitOpWidth(n->left);
        return (t == TYPE_INT64 || t == TYPE_UINT64) ? t : own;
    }
    if (n->type == AST_BINARY_OP && (op == TOKEN_AND || op == TOKEN_OR || op == TOKEN_XOR)) {
        VarType a = pasBitOpWidth(n->left), b = pasBitOpWidth(n->right);
        if (a == TYPE_UINT64 || b == TYPE_UINT64) return TYPE_UINT64;
        if (a == TYPE_INT64 || b == TYPE_INT64) return TYPE_INT64;
    }
    return own;
}

/* The value of a literal between quotes. One letter is a char, of one byte or wide, unless the front end
 * says it is a string, as "x" is in Rea and CLike. */
static Value literalText(const AST* node) {
    const char* text = node->token->value;
    size_t length = node->i_val > 0 ? (size_t)node->i_val : strlen(text);
    if (node->i_val <= 0 && node->token->length > length) length = node->token->length; // it holds #0
    const bool string = isPascalStringType(node->var_type);
    uint32_t codepoint = 0;
    size_t taken = 0;
    if (!string && length == 1) return makeChar((unsigned char)text[0]);
    if (!string && length > 1 && decodeUtf8Codepoint(text, length, &codepoint, &taken) && taken == length) {
        return makeWideChar((int)codepoint);
    }
    if (node->var_type == TYPE_UNICODE_STRING ||
        (isValidUtf8Bytes(text, length) && utf8CodepointCount(text, length) < length)) {
        return makeUnicodeStringLen(text, length);
    }
    return makeStringLen(text, length);
}

static bool andOrIsBitwise(AST* node) {
    if (!node || !node->left) return false;
    const VarType l = node->left->var_type, r = node->right ? node->right->var_type : TYPE_VOID;
    if (node->var_type != TYPE_BOOLEAN && isIntlikeType(l)) return true;
    if (frontendIsPascal() && isIntegerFamilyType(l) && r != TYPE_BOOLEAN) return true;
    /* What a built-in function gives isn't always known here (getfattr(name) and 16). In Pascal the other
     * side tells. In Rea the operator does: & and | take whole numbers or two bools, && and || bools. */
    const bool l_unknown = l == TYPE_VOID || l == TYPE_UNKNOWN, r_unknown = r == TYPE_VOID || r == TYPE_UNKNOWN;
    if (frontendIsPascal()) return l_unknown && isIntegerFamilyType(r);
    const char* op = frontendIsRea() && node->token ? node->token->value : NULL;
    if (op && strcmp(op, "&&") != 0 && strcmp(op, "||") != 0) {
        return (l_unknown && r != TYPE_BOOLEAN) || (r_unknown && l != TYPE_BOOLEAN);
    }
    return false;
}

static bool pascalSizeOfTypeArgument(AST* call, const char** out_name);
/* A number literal, or one with a sign in front. */
static bool pascalIsNumberLiteral(AST* n) {
    while (n && n->type == AST_UNARY_OP && n->token &&
           (n->token->type == TOKEN_MINUS || n->token->type == TOKEN_PLUS)) {
        n = n->left;
    }
    return n && n->type == AST_NUMBER;
}

bool pscalFoldIntegers(TokenType op, Value left, Value right, Value* out, bool* overflows) {
    WideInt x = wideIntOf(left), y = wideIntOf(right), r;
    bool any_unsigned = VALUE_TYPE(left) == TYPE_UINT64 || VALUE_TYPE(right) == TYPE_UINT64, fits = true;
    unsigned long long bits;
    *overflows = false;
    switch (op) {
        case TOKEN_PLUS: fits = wideIntAdd(x, y, &r); break;
        case TOKEN_MINUS: fits = wideIntSubtract(x, y, &r); break;
        case TOKEN_MUL: fits = wideIntMultiply(x, y, &r); break;
        case TOKEN_INT_DIV:
        case TOKEN_SLASH:
            if (y.mag == 0) return false;
            r = wideIntDivide(x, y);
            break;
        case TOKEN_MOD:
            if (y.mag == 0) return false;
            r = wideIntModulo(x, y);
            break;
        default: return false;
    }
    if (!wideIntToBits(r, &bits)) fits = false;
    bool fits_signed = fits && (r.neg || r.mag <= (unsigned long long)LLONG_MAX);
    if (frontendIsPascal() && fits) {
        /* Free Pascal takes the type from the value: High(Int64) + 1 is a QWord, a QWord 1 - 2 is -1. */
        *out = !fits_signed ? makeUInt64(bits)
               : any_unsigned ? makeInt64((long long)bits)
                              : pscalIntResultLike2(left, right, (long long)bits);
        return true;
    }
    *overflows = !(any_unsigned ? fits : fits_signed);
    if (*overflows && !frontendHasMachineArithmetic()) return false;
    *out = pscalIntResultLike2(left, right, (long long)bits);
    return true;
}

/* Whether `var`'s name is that of a variable, parameter or constant where it stands. */
static bool nameIsDeclaredHere(AST* var) {
    return var && var->token && var->token->value &&
           findStaticDeclarationInAST(var->token->value, var, gCurrentProgramRoot) != NULL;
}

/* Whether it means a type there: a parameter `a` hides a type `A`. */
static bool nameMeansTypeHere(AST* var) {
    return var && var->token && var->token->value && lookupType(var->token->value) && !nameIsDeclaredHere(var);
}

Value evaluateCompileTimeValue(AST* node) {
    Value folded;
    /* Too deep to look into is not a constant. That is kept, so a parser doesn't blame the expression for it. */
    if (!node || astNoRoomFor(node)) return makeVoid();

    switch (node->type) {
        case AST_NUMBER:
            if (node->token) {
                if (node->var_type == TYPE_FLOAT && frontendHasMachineArithmetic()) {
                    /* A Single literal (Free Pascal types 1.0 and 0.5 Single, C 1.0f). */
                    return makeFloat((float)atof(node->token->value));
                } else if (node->var_type == TYPE_LONG_DOUBLE) {
                    return makeLongDouble(strtold(node->token->value, NULL));
                } else if (node->var_type == TYPE_REAL || (node->token->type == TOKEN_REAL_CONST)) {
                    return makeReal(atof(node->token->value));
                } else if (node->token->type == TOKEN_HEX_CONST) {
                    // Parse hex literal (value string contains only hex digits, no '$')
                    if (node->var_type == TYPE_INT64 || node->var_type == TYPE_UINT64) {
                        unsigned long long v = strtoull(node->token->value, NULL, 16);
                        return makeInt64((long long)v);
                    } else {
                        unsigned long long v = strtoull(node->token->value, NULL, 16);
                        return v > (unsigned long long)INT32_MAX ? makeInt64((long long)v)
                                                                : makeInt((long long)v);
                    }
                } else if (node->token->type == TOKEN_INTEGER_CONST &&
                           decimalLiteralAboveInt64(node->token->value, NULL)) {
                    unsigned long long big = strtoull(node->token->value, NULL, 10);
                    return makeUInt64(big);
                } else if (node->var_type == TYPE_UINT64 && (frontendIsClike() || frontendIsRea())) {
                    return makeUInt64(strtoull(node->token->value, NULL, 10));
                } else if (node->var_type == TYPE_INT64 || node->var_type == TYPE_UINT64) {
                    /*
                     * REA treats plain integer literals as 64-bit values.  The old
                     * implementation always produced a TYPE_INT32 Value which caused
                     * a runtime type mismatch when assigning to INT64 variables.
                     * Use makeInt64 so the literal's type matches the AST node.
                     */
                    return makeInt64(atoll(node->token->value));
                } else {
                    // A literal outside INT32 widens, as addIntConstant's do:
                    // makeInt() keeps 32 bits, so Pascal's `const X =
                    // 3000000000` was -1294967296 and an array bound of
                    // 4294967297 was 1.
                    long long v = atoll(node->token->value);
                    return (v > INT32_MAX || v < INT32_MIN) ? makeInt64(v) : makeInt(v);
                }
            }
            break;
        case AST_STRING:
            if (node->token && node->token->value) return literalText(node);
            break;
        case AST_BOOLEAN:
            return makeBoolean(node->i_val);
        case AST_NIL:
            return makeNil();
        case AST_VARIABLE: // Reference to another constant or an enum
            if (node->token && node->token->value) {
                /* A local or parameter of the routine being compiled (or of
                 * one it is nested in) hides a global constant of its name:
                 * a[n] in function F(n: Integer) is not a[N]. */
                if (frontendIsPascal() || frontendIsRea()) {
                    for (FunctionCompilerState* fc = current_function_compiler; fc; fc = fc->enclosing) {
                        if (resolveLocal(fc, node->token->value) >= 0) return makeVoid();
                    }
                }
                // First, check if it's a defined compile-time constant
                Value* const_val_ptr = findCompilerConstant(node->token->value);
                if (const_val_ptr) {
                    return makeCopyOfValue(const_val_ptr); // Return a copy
                }

                // If not, check the global symbol table for enums
                Symbol* sym = lookupGlobalSymbol(node->token->value);
                if (sym && sym->type == TYPE_ENUM && sym->value) {
                    return makeCopyOfValue(sym->value);
                }
                /* Free Pascal's Pi, written without parentheses. */
                if (!sym && frontendIsPascal() && strcasecmp(node->token->value, "pi") == 0) {
                    return makeDouble(3.14159265358979323846);
                }
                if (!sym && frontendIsPascal() && (strcasecmp(node->token->value, "maxint") == 0 ||
                                                   strcasecmp(node->token->value, "maxlongint") == 0)) {
                    return makeInt(2147483647);
                }
                
                return makeVoid();
            }
            break;
        case AST_SET:
            /* A set constructor of constants, in a typed constant. */
            if (frontendIsPascal() && foldConstantSetLiteral(node, &folded)) return folded;
            break;
        case AST_PROCEDURE_CALL: {
            /* Pascal: an integer type cast of a constant (QWord($FFFFFFFFF),
             * Byte(300 - 100)) wraps it to the type's width, as fpc does. */
            if (frontendIsPascal() && node->token && node->token->value && node->child_count == 1 &&
                !node->left && !lookupProcedure(node->token->value)) {
                static const struct { const char *name; int bits; bool is_signed; } kCasts[] = {
                    {"shortint", 8, true}, {"int8", 8, true}, {"byte", 8, false}, {"uint8", 8, false},
                    {"smallint", 16, true}, {"int16", 16, true}, {"word", 16, false}, {"uint16", 16, false},
                    {"integer", 32, true}, {"longint", 32, true}, {"int32", 32, true},
                    {"cardinal", 32, false}, {"longword", 32, false}, {"dword", 32, false}, {"uint32", 32, false},
                    {"int64", 64, true}, {"qword", 64, false}, {"uint64", 64, false},
                };
                for (size_t c = 0; c < sizeof(kCasts) / sizeof(kCasts[0]); c++) {
                    if (strcasecmp(node->token->value, kCasts[c].name) != 0) continue;
                    Value arg = evaluateCompileTimeValue(node->children[0]);
                    if (!IS_INTLIKE(arg)) { freeValue(&arg); break; }
                    unsigned long long u = (unsigned long long)AS_INTEGER(arg);
                    freeValue(&arg);
                    int bits = kCasts[c].bits;
                    if (bits < 64) u &= ((1ULL << bits) - 1);
                    long long v = (long long)u;
                    if (kCasts[c].is_signed && bits < 64 && (u & (1ULL << (bits - 1)))) v = (long long)(u | ~((1ULL << bits) - 1));
                    if (bits == 64 && !kCasts[c].is_signed) return makeUInt64(u);
                    if (bits == 64 || (bits == 32 && !kCasts[c].is_signed)) return makeInt64(v);
                    return makeInt(v);
                }
                /* Single(0.1), Double(3), Char(13), Boolean(1). */
                VarType target = pascalCastTargetType(node->token->value);
                bool to_real = target == TYPE_FLOAT || target == TYPE_DOUBLE || target == TYPE_LONG_DOUBLE;
                bool to_boolean = strcasecmp(node->token->value, "boolean") == 0 && target == TYPE_BOOLEAN;
                if (to_real || to_boolean || target == TYPE_CHAR) {
                    Value arg = evaluateCompileTimeValue(node->children[0]);
                    Value result = makeVoid();
                    if (to_real && (isRealType(VALUE_TYPE(arg)) || IS_INTLIKE(arg))) {
                        result = target == TYPE_FLOAT    ? makeFloat(asFlt(arg))
                                 : target == TYPE_DOUBLE ? makeReal(asDbl(arg))
                                                         : makeLongDouble(asLd(arg));
                    } else if (!to_real && IS_INTLIKE(arg)) {
                        unsigned char low = (unsigned char)asI64(arg);
                        result = to_boolean ? makeBoolean(low != 0) : makeChar((char)low);
                    }
                    freeValue(&arg);
                    if (VALUE_TYPE(result) != TYPE_VOID) return result;
                }
            }
            if (node->token) {
                char callee_lower[MAX_SYMBOL_LENGTH];
                strncpy(callee_lower, node->token->value, sizeof(callee_lower) - 1);
                callee_lower[sizeof(callee_lower) - 1] = '\0';
                toLowerString(callee_lower);
                if (!lookupProcedure(callee_lower) && isBuiltin(node->token->value)) {
                    const char* funcName = node->token->value;

                    if ((strcasecmp(funcName, "low") == 0 || strcasecmp(funcName, "high") == 0) &&
                        node->child_count == 1 && node->children[0] && node->children[0]->token &&
                        (node->children[0]->type == AST_VARIABLE ||
                         /* Byte, Char: a bare type name that is also a conversion builtin */
                         (node->children[0]->type == AST_PROCEDURE_CALL && node->children[0]->child_count == 0)) &&
                        !nameIsDeclaredHere(node->children[0])) {

                        const char* typeName = node->children[0]->token->value;
                        AST* typeDef = lookupType(typeName);

                        if (typeDef) {
                            if (typeDef->type == AST_TYPE_REFERENCE) typeDef = typeDef->right;

                            if (typeDef->type == AST_ENUM_TYPE) {
                                /* With its type, as a member constant has, so
                                 * Succ(High(T)) knows it is the last. */
                                Value ev = makeEnum(typeName, strcasecmp(funcName, "low") == 0 ? 0
                                                    : (typeDef->child_count > 0 ? typeDef->child_count - 1 : 0));
                                ENUM_TYPE_DEF(ev) = typeDef;
                                return ev;
                            }
                            /* Low/High of a subrange type (T = 3..6): its bounds. */
                            {
                                AST* sub = typeDef;
                                for (int guard = 0; sub && guard < 16; guard++) {
                                    if (sub->type == AST_TYPE_DECL && sub->left) { sub = sub->left; continue; }
                                    if (sub->type == AST_TYPE_REFERENCE && sub->right) { sub = sub->right; continue; }
                                    break;
                                }
                                if (sub && sub->type == AST_SUBRANGE && sub->left && sub->right) {
                                    return evaluateCompileTimeValue(strcasecmp(funcName, "low") == 0 ? sub->left
                                                                                                     : sub->right);
                                }
                            }
                        }
                        if (frontendIsPascal()) {
                            /* High(Integer) div 4 in a const: the standard
                             * ordinal types' bounds, as Free Pascal gives them. */
                            static const struct { const char *name; long long lo, hi; } kBounds[] = {
                                {"shortint", -128, 127}, {"int8", -128, 127},
                                {"smallint", -32768, 32767}, {"int16", -32768, 32767},
                                {"integer", -2147483648LL, 2147483647LL},
                                {"longint", -2147483648LL, 2147483647LL},
                                {"int32", -2147483648LL, 2147483647LL},
                                {"int64", (-9223372036854775807LL - 1), 9223372036854775807LL},
                                {"byte", 0, 255}, {"uint8", 0, 255},
                                {"word", 0, 65535}, {"uint16", 0, 65535},
                                {"cardinal", 0, 4294967295LL}, {"longword", 0, 4294967295LL},
                                {"dword", 0, 4294967295LL}, {"uint32", 0, 4294967295LL},
                            };
                            bool isLow = strcasecmp(funcName, "low") == 0;
                            for (size_t b = 0; b < sizeof(kBounds) / sizeof(kBounds[0]); b++) {
                                if (strcasecmp(typeName, kBounds[b].name) == 0) {
                                    /* makeInt keeps 32 bits: High(Int64) was -1 and
                                     * High(Cardinal) -1 in a constant. */
                                    long long v = isLow ? kBounds[b].lo : kBounds[b].hi;
                                    if (strcasecmp(typeName, "int64") == 0) return makeInt64(v);
                                    return (v > INT32_MAX || v < INT32_MIN) ? makeInt64(v) : makeInt(v);
                                }
                            }
                            if (strcasecmp(typeName, "qword") == 0 || strcasecmp(typeName, "uint64") == 0) {
                                return makeUInt64(isLow ? 0ULL : 18446744073709551615ULL);
                            }
                            if (strcasecmp(typeName, "char") == 0 || strcasecmp(typeName, "ansichar") == 0) {
                                return makeChar(isLow ? 0 : 255);
                            }
                            if (strcasecmp(typeName, "boolean") == 0) {
                                return makeBoolean(!isLow);
                            }
                        }
                    } else if (frontendIsPascal() && pascalFoldConstantCall(funcName, node, &folded)) {
                        return folded;
                    } else if (strcasecmp(funcName, "chr") == 0 && node->child_count == 1) {
                        Value arg = evaluateCompileTimeValue(node->children[0]);
                        if (VALUE_TYPE(arg) == TYPE_INTEGER) {
                            long long code = VAL_INT(arg);
                            // Aether's chr is a Unicode code point (vmBuiltinChr):
                            // fold only the ASCII range to a byte char.
                            long long foldMax = frontendIsAether() ? 127 : PASCAL_CHAR_MAX;
                            if (code >= 0 && code <= foldMax) {
                                Value result = makeChar((int)code);
                                freeValue(&arg);
                                return result;
                            }
                        }
                        freeValue(&arg);
                    } else if (strcasecmp(funcName, "sizeof") == 0 && node->child_count == 1) {
                        /* SizeOf(T) in a constant: `IntBytes = SizeOf(LongInt)`. */
                        const char* type_name = NULL;
                        long long bytes = 0;
                        if (frontendIsPascal() && pascalSizeOfTypeArgument(node, &type_name) &&
                            pscalSizeOfTypeName(type_name, &bytes)) {
                            return makeInt64(bytes);
                        }
                    } else if (strcasecmp(funcName, "ord") == 0 && node->child_count == 1) {
                        Value arg = evaluateCompileTimeValue(node->children[0]);
                        Value result = makeVoid();
                        if (VALUE_TYPE(arg) == TYPE_CHAR || VALUE_TYPE(arg) == TYPE_WIDECHAR) {
                            result = makeInt(AS_CHAR(arg));
                        } else if (VALUE_TYPE(arg) == TYPE_BOOLEAN) {
                            result = makeInt(VAL_INT(arg) ? 1 : 0);
                        } else if (VALUE_TYPE(arg) == TYPE_ENUM) {
                            result = makeInt(AS_ENUM(arg).ordinal);
                        }
                        freeValue(&arg);
                        if (VALUE_TYPE(result) != TYPE_VOID) return result;
                    }
                }
            }
            break; // Fall through to makeVoid if not a recognized compile-time function
        }
        case AST_BINARY_OP:
            if (node->left && node->right && node->token) {
                Value left_val = evaluateCompileTimeValue(node->left);
                Value right_val = evaluateCompileTimeValue(node->right);

                if (VALUE_TYPE(left_val) == TYPE_VOID || VALUE_TYPE(left_val) == TYPE_UNKNOWN ||
                    VALUE_TYPE(right_val) == TYPE_VOID || VALUE_TYPE(right_val) == TYPE_UNKNOWN) {
                    freeValue(&left_val);
                    freeValue(&right_val);
                    return makeVoid();
                }

                Value result = makeVoid();

                bool left_is_real = isRealType(left_val.type);
                bool right_is_real = isRealType(right_val.type);

                bool op_is_int_div = (node->token->type == TOKEN_INT_DIV);
                bool op_is_mod = (node->token->type == TOKEN_MOD);
                bool op_requires_int = op_is_int_div || op_is_mod;

                if (frontendIsPascal() && left_val.type == TYPE_SET && right_val.type == TYPE_SET &&
                    foldConstantSetOp(node->token->type, &left_val, &right_val, &result)) {
                    /* a constant set expression */
                } else if (node->token->type == TOKEN_PLUS &&
                    (isPascalStringType(left_val.type) || isPascalStringType(right_val.type) ||
                     isPascalCharType(left_val.type) || isPascalCharType(right_val.type))) {
                    result = foldCompileTimeStringConcat(&left_val, &right_val);
                } else if (op_requires_int && (left_is_real || right_is_real)) {
                    reportConstantMistake(node, "'%s' needs integers", op_is_int_div ? "div" : "mod");
                } else if ((left_is_real && right_is_real) ||
                           ((left_is_real || right_is_real) &&
                            (left_is_real || (IS_INTLIKE(left_val) && left_val.type != TYPE_BOOLEAN &&
                                              left_val.type != TYPE_CHAR)) &&
                            (right_is_real || (IS_INTLIKE(right_val) && right_val.type != TYPE_BOOLEAN &&
                                               right_val.type != TYPE_CHAR)))) {
                    /* An integer beside a real is taken as a real, as at run time
                     * (4 * Sqr(Pi)). */
                    double a = asDbl(left_val), b = asDbl(right_val);
                    long double wide_a = asLd(left_val), wide_b = asLd(right_val);
                    bool wide = left_val.type == TYPE_LONG_DOUBLE || right_val.type == TYPE_LONG_DOUBLE;
                    /* Free Pascal: Single with Single or an integer is Single. */
                    bool single = frontendIsPascal() &&
                                  (left_val.type == TYPE_FLOAT || right_val.type == TYPE_FLOAT) &&
                                  (left_val.type == TYPE_FLOAT || !left_is_real) &&
                                  (right_val.type == TYPE_FLOAT || !right_is_real);
                    float fa = asFlt(left_val), fb = asFlt(right_val);
                    switch (node->token->type) {
                        case TOKEN_PLUS:
                            result = wide ? makeLongDouble(wide_a + wide_b) : single ? makeFloat(fa + fb) : makeReal(a + b);
                            break;
                        case TOKEN_MINUS:
                            result = wide ? makeLongDouble(wide_a - wide_b) : single ? makeFloat(fa - fb) : makeReal(a - b);
                            break;
                        case TOKEN_MUL:
                            result = wide ? makeLongDouble(wide_a * wide_b) : single ? makeFloat(fa * fb) : makeReal(a * b);
                            break;
                        case TOKEN_SLASH:
                            /* A real divided by zero is the IEEE value in
                             * Free Pascal (Math's NaN = 0.0/0.0, Infinity =
                             * 1.0/0.0); other front ends refuse it. */
                            if (b == 0.0 && !frontendIsPascal()) {
                                /* Aether names it, with a code, at the const (an Aether test campaign, 2026-12-16). */
                                if (!frontendIsAether()) reportConstantMistake(node, "%s", "Division by zero");
                            } else {
                                result = wide ? makeLongDouble(wide_a / wide_b) : single ? makeFloat(fa / fb) : makeReal(a / b);
                            }
                            break;
                        default:
                            break;
                    }
                } else if (left_is_real || right_is_real) {
                    reportConstantMistake(node, "%s", "Mixing real and integer");
                } else { // Both operands are integers
                    long long a = VAL_INT(left_val);
                    long long b = VAL_INT(right_val);
                    bool overflows = false;
                    switch (node->token->type) {
                        case TOKEN_SLASH:
                            if (b != 0 && (frontendIsPascal() || frontendIsAether() || gSlashIsReal)) {
                                /* Pascal's / is real division: const Half = 1 / 2 is 0.5.
                                 * So is Aether's (D4), in a const too since D140: it
                                 * kept the Int part, `const H: Real = 10 / 4;` was 2. */
                                result = makeReal(asDbl(left_val) / asDbl(right_val));
                                break;
                            }
                            /* fall through */
                        case TOKEN_PLUS:
                        case TOKEN_MINUS:
                        case TOKEN_MUL:
                        case TOKEN_INT_DIV:
                        case TOKEN_MOD:
                            /* Aether names what is wrong, with a code, at the const (an Aether test campaign, 2026-12-16). */
                            if (!pscalFoldIntegers(node->token->type, left_val, right_val, &result, &overflows) &&
                                !frontendIsAether()) {
                                reportConstantMistake(node, "%s", overflows ? "Integer overflow" : "Division by zero");
                            }
                            break;
                        /* const Mask = (1 shl 1) or (1 shl 3): bitwise on two
                         * integers (two Booleans are not folded here). */
                        case TOKEN_SHL:
                        case TOKEN_SHR:
                        case TOKEN_AND:
                        case TOKEN_OR:
                        case TOKEN_XOR:
                            /* Aether: `const S: Int = 1 << 3;` and `6 & 3` were
                             * SYN-001 "cannot call a function or read a variable"
                             * (an Aether test campaign, 2026-12-16). As at run time:
                             * `<<` drops bits past 63, `>>` keeps the sign, and a
                             * negative count is left to stop when it runs. */
                            if (frontendIsAether() && left_val.type != TYPE_BOOLEAN &&
                                right_val.type != TYPE_BOOLEAN && left_val.type != TYPE_CHAR &&
                                right_val.type != TYPE_CHAR) {
                                unsigned long long ua = (unsigned long long)a;
                                long long r = 0;
                                bool folded = true;
                                switch (node->token->type) {
                                    case TOKEN_SHL:
                                        if (b < 0) folded = false;
                                        else r = b > 63 ? 0 : (long long)(ua << b);
                                        break;
                                    case TOKEN_SHR:
                                        if (b < 0) folded = false;
                                        else r = b > 63 ? (a < 0 ? -1 : 0) : (a >> b);
                                        break;
                                    case TOKEN_AND: r = a & b; break;
                                    case TOKEN_OR:  r = a | b; break;
                                    default:        r = a ^ b; break;
                                }
                                if (folded) result = makeInt(r);
                            } else if (frontendIsRea() && isIntegerFamilyType(VALUE_TYPE(left_val)) &&
                                       isIntegerFamilyType(VALUE_TYPE(right_val))) {
                                unsigned long long ua = (unsigned long long)a;
                                bool no_sign = VALUE_TYPE(left_val) == TYPE_UINT64;
                                long long r = a ^ b;
                                if (node->token->type == TOKEN_AND) r = a & b;
                                if (node->token->type == TOKEN_OR) r = a | b;
                                if (node->token->type == TOKEN_SHL) r = b > 63 ? 0 : (long long)(ua << (b & 63));
                                if (node->token->type == TOKEN_SHR && no_sign) r = b > 63 ? 0 : (long long)(ua >> (b & 63));
                                if (node->token->type == TOKEN_SHR && !no_sign) r = a >> (b > 63 ? 63 : (b & 63));
                                bool shifts = node->token->type == TOKEN_SHL || node->token->type == TOKEN_SHR;
                                // A negative count stops the program when it runs
                                if (!shifts || b >= 0) result = pscalIntResultLike2(left_val, right_val, r);
                            } else if (frontendIsPascal() && isIntegerFamilyType(VALUE_TYPE(left_val)) &&
                                isIntegerFamilyType(VALUE_TYPE(right_val))) {
                                unsigned long long ua = (unsigned long long)a;
                                long long r = 0;
                                switch (node->token->type) {
                                    case TOKEN_SHL: r = (b < 0 || b > 63) ? 0 : (long long)(ua << b); break;
                                    case TOKEN_SHR: r = (b < 0 || b > 63) ? 0 : (long long)(ua >> b); break;
                                    case TOKEN_AND: r = a & b; break;
                                    case TOKEN_OR:  r = a | b; break;
                                    default:        r = a ^ b; break;
                                }
                                result = pscalIntResultLike2(left_val, right_val, r);
                            }
                            break;
                        default:
                            break;
                    }
                }

                freeValue(&left_val);
                freeValue(&right_val);
                return result;
            }
            break;
        case AST_UNARY_OP:
            if (node->left && node->token) {
                Value operand_val = evaluateCompileTimeValue(node->left);
                if (VALUE_TYPE(operand_val) == TYPE_VOID || VALUE_TYPE(operand_val) == TYPE_UNKNOWN) {
                    freeValue(&operand_val);
                    return makeVoid();
                }

                if (node->token->type == TOKEN_MINUS) {
                    if (isIntegerFamilyType(operand_val.type)) {
                        // REA integer literals are 64-bit (TYPE_INT64), so match the
                        // whole integer family here, not just TYPE_INTEGER — otherwise
                        // `-5` in a compile-time context (e.g. an array literal element)
                        // falls through to makeVoid().
                        //
                        // The negated value MUST be captured into a plain local
                        // before calling SET_INT_VALUE: that macro's body refers to
                        // its `val` argument multiple times (i_val, u_val, and the
                        // VM 2.0 Phase 4i tagged-word bits dispatch), so passing a
                        // self-referential expression that reads *dest directly
                        // (VAL_INT(operand_val) where operand_val IS *dest) would
                        // re-evaluate against an already-mutated field partway
                        // through the macro, silently corrupting u_val/bits.
                        // (Unsigned, as the smallest Int64 has no positive counterpart.)
                        long long negated = (long long)(0ULL - (unsigned long long)VAL_INT(operand_val));
                        /* 9223372036854775808 alone is unsigned; with the minus it is the smallest Int64. */
                        if (VALUE_TYPE(operand_val) == TYPE_UINT64 && !frontendIsClike()) return makeInt64(negated);
                        SET_INT_VALUE(&operand_val, negated);
                        return operand_val; // Return the modified value
                    } else if (isRealType(operand_val.type)) {
                        long double negated = -AS_REAL(operand_val);
                        VarType kind = operand_val.type;
                        freeValue(&operand_val);
                        if (kind == TYPE_LONG_DOUBLE) return makeLongDouble(negated);
                        return kind == TYPE_FLOAT && frontendIsPascal() ? makeFloat((float)negated) : makeReal((double)negated);
                    }
                } else if (node->token->type == TOKEN_PLUS) {
                    // Unary plus is a no-op, just return the operand's value.
                    return operand_val;
                }
                // Free the value if the operator was not handled for its type
                freeValue(&operand_val);
            }
            break;
        default:
            break;
    }
    return makeVoid();
}

// Reset for each compilation
void resetCompilerConstants(void) {
    for (int i = 0; i < compilerConstantCount; ++i) {
        if (compilerConstants[i].name) {
            free(compilerConstants[i].name);
            compilerConstants[i].name = NULL;
        }
        free(compilerConstants[i].scope);
        compilerConstants[i].scope = NULL;
        freeValue(&compilerConstants[i].value);
        freeAST(compilerConstants[i].text);
    }
    compilerConstantCount = 0;
    nameIndexFree(&compilerConstantIndex);
    free(compilerConstants);
    compilerConstants = NULL;
    compilerConstantCapacity = 0;
}

static int getLine(AST* node) {
    if (node && node->token && node->token->line > 0) return node->token->line;
    if (node && node->left && node->left->token && node->left->token->line > 0) return node->left->token->line;
    if (node && node->child_count > 0 && node->children[0] && node->children[0]->token && node->children[0]->token->line > 0) return node->children[0]->token->line;
    return 0;
}

static char** declaredGlobalSlot(char** table, size_t capacity, const char* name) {
    size_t at = 2166136261u;
    for (const char* c = name; *c; c++) at = (at ^ (unsigned char)*c) * 16777619u;
    for (at &= capacity - 1; table[at] && strcmp(table[at], name) != 0; at = (at + 1) & (capacity - 1)) {}
    return &table[at];
}

static void noteGlobalDeclared(const char* name) {
    if (declared_global_count * 2 >= declared_global_capacity) {
        size_t capacity = declared_global_capacity ? declared_global_capacity * 2 : 128;
        char** grown = calloc(capacity, sizeof(char*));
        if (!grown) {
            fprintf(stderr, "Compiler error: Out of memory for a global variable.\n");
            compiler_had_error = true;
            return;
        }
        for (size_t i = 0; i < declared_global_capacity; i++) {
            if (declared_globals[i]) *declaredGlobalSlot(grown, capacity, declared_globals[i]) = declared_globals[i];
        }
        free(declared_globals);
        declared_globals = grown;
        declared_global_capacity = capacity;
    }
    char** slot = declaredGlobalSlot(declared_globals, declared_global_capacity, name);
    if (*slot) return;
    *slot = strdup(name);
    if (*slot) declared_global_count++;
}

// Check whether a global variable with the given name has already been declared.
static bool globalVariableExists(const char* name) {
    return declared_globals && *declaredGlobalSlot(declared_globals, declared_global_capacity, name);
}

static void forgetDeclaredGlobals(void) {
    for (size_t i = 0; i < declared_global_capacity; i++) free(declared_globals[i]);
    free(declared_globals);
    declared_globals = NULL;
    declared_global_count = 0;
    declared_global_capacity = 0;
}

// Set while a call's bare callee name is compiled as a value (an indirect call).
static PSCAL_THREAD_LOCAL bool compiling_call_target = false;

/* Pascal declares every global, constant and routine before it is used, and
 * its parser records them, so a bare name that reaches a global load without
 * being one is undeclared. Say so when compiling, as for an assignment to it;
 * the load used to compile and fail only when that line ran ("Undefined
 * global variable"). `myself` and `my` are the implicit receiver, defined by
 * the compiler on first use. The other front ends check names in their own
 * semantic passes. */
/* SizeOf(TypeName): a bare type name as SizeOf's only argument (SizeOf(Integer),
 * SizeOf(TCell)). The name would otherwise compile as a value -- Integer as the
 * conversion routine, measured as a pointer (8), a program's own type as an
 * undeclared variable -- so the size is folded here, while the compiler knows
 * the type. A local or global variable of that name is measured as itself. */
/* The size Free Pascal gives an untyped integer constant: the smallest of
 * ShortInt, Byte, SmallInt, Word, LongInt, Cardinal and Int64 (QWord past
 * that) that holds its value. 0 when name is not an untyped integer
 * constant (a variable, a typed constant, another kind of constant). */
static long long pascalUntypedIntConstSize(const char* name) {
    if (!name || !*name) return 0;
    Symbol* sym = NULL;
    if (current_function_compiler) {
        if (resolveLocal(current_function_compiler, name) != -1) return 0;
        sym = lookupLocalSymbol(name);
    }
    if (!sym) {
        if (globalVariableExists(name)) return 0;
        sym = lookupGlobalSymbol(name);
    }
    if (!sym || !sym->is_const || sym->type_def || !sym->value) return 0;
    VarType t = VALUE_TYPE(*sym->value);
    if (!IS_INTLIKE(*sym->value) || t == TYPE_BOOLEAN || t == TYPE_CHAR || t == TYPE_ENUM) return 0;
    if (t == TYPE_UINT64) {
        unsigned long long u = (unsigned long long)AS_INTEGER(*sym->value);
        return u <= 0xFFull ? 1 : u <= 0xFFFFull ? 2 : u <= 0xFFFFFFFFull ? 4 : 8;
    }
    long long v = AS_INTEGER(*sym->value);
    if (v >= -128 && v <= 255) return 1;
    if (v >= -32768 && v <= 65535) return 2;
    if (v >= -2147483648LL && v <= 4294967295LL) return 4;
    return 8;
}

/* The bits a field of a bitpacked record or an element of a bitpacked
 * array takes, when its type is ordinal; 0 otherwise (BitSizeOf). */
static long long pascalBitpackedMemberBits(AST* member) {
    if (!member || !member->left) return 0;
    AST* container = member->left->type_def;
    bool bitpacked = false;
    if (member->type == AST_FIELD_ACCESS) {
        bitpacked = container && pascalRecordTypePack(container) == PSCAL_PACK_BITS;
    } else if (member->type == AST_ARRAY_ACCESS) {
        bitpacked = container && pascalArrayTypeIsBitpacked(container);
    }
    if (!bitpacked || !member->type_def) return 0;
    Value temp = makeValueForType(member->var_type, member->type_def, NULL);
    long long bits = pscalPascalOrdinalBits(&temp, member->type_def);
    freeValue(&temp);
    return bits;
}

static bool pascalSizeOfTypeArgument(AST* call, const char** out_name) {
    if (!frontendIsPascal() || !call || call->left || call->child_count != 1 ||
        !call->token || !call->token->value || strcasecmp(call->token->value, "sizeof") != 0) {
        return false;
    }
    AST* arg = call->children[0];
    if (!arg || !arg->token || !arg->token->value || !*arg->token->value) return false;
    if (!(arg->type == AST_VARIABLE || (arg->type == AST_PROCEDURE_CALL && arg->child_count == 0 && !arg->left))) {
        return false;
    }
    const char* name = arg->token->value;
    if (current_function_compiler && resolveLocal(current_function_compiler, name) != -1) return false;
    if (globalVariableExists(name) || nameIsDeclaredHere(arg)) return false;
    static const char* const scalar_types[] = {
        "integer", "longint", "real", "float", "char", "boolean", "byte", "word",
    };
    bool is_type = false;
    for (size_t i = 0; i < sizeof(scalar_types) / sizeof(scalar_types[0]); i++) {
        if (strcasecmp(name, scalar_types[i]) == 0) { is_type = true; break; }
    }
    if (!is_type) {
        char lower[MAX_SYMBOL_LENGTH];
        strncpy(lower, name, sizeof(lower) - 1);
        lower[sizeof(lower) - 1] = '\0';
        toLowerString(lower);
        is_type = lookupType(lower) != NULL || lookupType(name) != NULL ||
                  pascalStandardTypeSize(name) > 0;
    }
    if (!is_type) return false;
    *out_name = name;
    return true;
}

static bool pascalGlobalNameUndeclared(const char* name, AST* ref) {
    if (!frontendIsPascal() || !name || !*name) return false;
    if (strcasecmp(name, "myself") == 0 || strcasecmp(name, "my") == 0) return false;
    const char* slotName = topLevelBlockSlotName(name, ref);
    if (globalVariableExists(slotName) || lookupGlobalSymbol(slotName)) return false;
    if (slotName != name && (globalVariableExists(name) || lookupGlobalSymbol(name))) return false;
    if (lookupProcedure(name)) return false;
    return true;
}

static bool resolveUnitQualifiedGlobal(AST* node, char* outName, size_t outSize, Symbol** outSymbol) {
    if (!node || node->type != AST_FIELD_ACCESS || !outName || outSize == 0) {
        return false;
    }

    AST* base = node->left;
    if (!base || base->type != AST_VARIABLE || !base->token || !base->token->value) {
        return false;
    }

    if (!node->token || !node->token->value) {
        return false;
    }

    /* Pascal's parser has resolved `ua.total` where `ua` is a unit; what has a type is a variable of that name. */
    if (frontendIsPascal() && base->var_type != TYPE_VOID && base->var_type != TYPE_UNKNOWN) {
        return false;
    }

    char qualified_buf[MAX_SYMBOL_LENGTH * 2 + 2];
    int written = snprintf(qualified_buf, sizeof(qualified_buf), "%s.%s", base->token->value, node->token->value);
    if (written < 0 || written >= (int)sizeof(qualified_buf)) {
        return false;
    }
    toLowerString(qualified_buf);

    Symbol* sym = lookupGlobalSymbol(qualified_buf);
    if (!sym) {
        return false;
    }

    sym = resolveSymbolAlias(sym);
    if (!sym) {
        return false;
    }

    strncpy(outName, qualified_buf, outSize - 1);
    outName[outSize - 1] = '\0';

    node->var_type = sym->type;
    node->type_def = sym->type_def;

    if (outSymbol) {
        *outSymbol = sym;
    }

    return true;
}

typedef struct {
    long long index;
    long long lower;
    long long upper;
} ConstArrayDimInfo;

typedef struct {
    AST* base_expr;
    AST* element_type;
    long long offset;
    int dim_count;
} ConstArrayAccessInfo;

static bool isValidConstArrayBase(AST* expr) {
    if (!expr) return false;
    switch (expr->type) {
        case AST_VARIABLE:
        case AST_FIELD_ACCESS:
        case AST_DEREFERENCE:
            return true;
        default:
            return false;
    }
}

static bool valueToOrdinal(const Value* value, long long* out) {
    if (!value || !out) return false;
    if (isIntlikeType(value->type)) {
        *out = VAL_INT(*value);
        return true;
    }
    if (isRealType(value->type)) {
        long double real_value = AS_REAL(*value);
        long double integral_part = 0.0L;
        if (modfl(real_value, &integral_part) == 0.0L) {
            *out = (long long)integral_part;
            return true;
        }
    }
    if (VALUE_TYPE(*value) == TYPE_CHAR) {
        *out = (unsigned char)AS_CHAR(*value);
        return true;
    }
    if (VALUE_TYPE(*value) == TYPE_BOOLEAN) {
        *out = VAL_INT(*value) ? 1 : 0;
        return true;
    }
    if (VALUE_TYPE(*value) == TYPE_ENUM) {
        *out = AS_ENUM(*value).ordinal;
        return true;
    }
    return false;
}

static AST* resolveArrayTypeForExpression(AST* expr) {
    if (!expr) return NULL;

    AST* type_node = resolveTypeAlias(expr->type_def);

    if (!type_node && expr->type == AST_VARIABLE && expr->token && expr->token->value) {
        Symbol* sym = lookupLocalSymbol(expr->token->value);
        if (!sym) sym = lookupGlobalSymbol(expr->token->value);
        if (sym && sym->type_def) {
            type_node = resolveTypeAlias(sym->type_def);
        }
        /* Result (or the function's own name) in a Pascal function: the
         * declared result type, so `Result[i, j]` on an array of arrays
         * indexes one level per index, as a variable of that type does. */
        if (!type_node && current_function_compiler &&
            isCurrentFunctionResultIdentifier(current_function_compiler, expr->token->value) &&
            current_function_compiler->function_symbol &&
            current_function_compiler->function_symbol->type_def) {
            AST* decl = current_function_compiler->function_symbol->type_def;
            type_node = resolveTypeAlias(decl->type == AST_FUNCTION_DECL ? decl->right : decl);
        }
    }

    while (type_node && type_node->type == AST_POINTER_TYPE) {
        type_node = resolveTypeAlias(type_node->right);
    }

    while (type_node && type_node->type == AST_TYPE_DECL && type_node->left) {
        type_node = resolveTypeAlias(type_node->left);
        while (type_node && type_node->type == AST_POINTER_TYPE) {
            type_node = resolveTypeAlias(type_node->right);
        }
    }

    return type_node;
}

// Lower a multi-index array access (e.g. dp[i][j]) into a chain of nested
// single-/multi-index accesses when the base is an array-of-arrays (a jagged /
// dynamic value).  This matters because dynamic arrays declared with open
// dimensions -- e.g. Aether's `Int[][]` -- are built JAGGED at runtime: dp is a
// 1-D dynamic array whose elements are themselves 1-D arrays.  The flat
// LOAD_ELEMENT_VALUE / GET_ELEMENT_ADDRESS path computes a single flat offset
// over `dimensions` and therefore silently drops trailing indices on such
// values.  Rewriting `dp[i][j]` to `(dp[i])[j]` makes each bracket index peel
// exactly one level, which the VM handles correctly for jagged storage.
//
// Two array shapes are handled per level:
//   * FIXED multi-dim levels (the AST_ARRAY_TYPE carries subrange children,
//     child_count > 0): consume up to child_count indices as a single flat
//     access at that level, matching the contiguous Pascal-style layout.
//   * OPEN/dynamic levels (child_count == 0): consume exactly ONE index as a
//     single-index access and continue nesting for any remaining indices.  The
//     static element type may be a scalar even though the value is jagged, so
//     we keep peeling one level per remaining index regardless of the declared
//     element type.
static AST* buildNestedArrayAccessChain(AST* node) {
    if (!node || node->type != AST_ARRAY_ACCESS || !node->left || node->child_count <= 1) {
        return NULL;
    }

    AST* current_array_type = resolveArrayTypeForExpression(node->left);
    if (!current_array_type || current_array_type->type != AST_ARRAY_TYPE) {
        return NULL;
    }

    // If the very first level already accounts for every index (a true flat
    // multi-dimensional array such as `array[1..3,1..3] of integer`), there is
    // nothing to nest -- let the flat path handle it.
    int initial_direct_dims = current_array_type->child_count > 0 ? current_array_type->child_count : 1;
    if (initial_direct_dims >= node->child_count) {
        return NULL;
    }

    AST* current_base = copyAST(node->left);
    if (!current_base) {
        return NULL;
    }

    AST* root = NULL;
    int consumed = 0;

    while (consumed < node->child_count) {
        AST* array_type = current_array_type ? resolveTypeAlias(current_array_type) : NULL;
        bool is_array_level = (array_type && array_type->type == AST_ARRAY_TYPE);

        // For a fixed multi-dim level consume its full dimension count; for an
        // open/dynamic level (or once the static type runs out but indices
        // remain on a jagged value) consume exactly one index per level.
        int direct_dims = 1;
        if (is_array_level && array_type->child_count > 0) {
            direct_dims = array_type->child_count;
        }

        int remaining = node->child_count - consumed;
        int use_dims = (remaining < direct_dims) ? remaining : direct_dims;

        AST* segment = newASTNode(AST_ARRAY_ACCESS, node->token);
        setLeft(segment, current_base);
        current_base = NULL;

        for (int i = 0; i < use_dims; ++i) {
            addChild(segment, copyAST(node->children[consumed + i]));
        }

        AST* element_type = (is_array_level && array_type->right)
                                ? resolveTypeAlias(array_type->right)
                                : NULL;
        if (element_type) {
            segment->type_def = copyAST(element_type);
            segment->var_type = element_type->var_type;
        } else {
            // Unknown jagged element: leave the type for the semantic layer to
            // refine; mark as array so further nesting (if any) still works.
            segment->var_type = (consumed + use_dims < node->child_count)
                                    ? TYPE_ARRAY
                                    : TYPE_UNKNOWN;
        }

        consumed += use_dims;

        if (consumed >= node->child_count) {
            root = segment;
            break;
        }

        // More indices remain: descend one level.  If the element type is a
        // nested array type, continue with it; otherwise (a jagged dynamic
        // array whose declared element type is scalar) keep peeling one index
        // per level with no static type to guide us.
        if (use_dims != direct_dims) {
            // Partial consumption of a fixed multi-dim level is not
            // representable as a nested access -- bail to the flat path.
            freeAST(segment);
            return NULL;
        }

        current_base = segment;
        if (element_type && element_type->type == AST_ARRAY_TYPE) {
            current_array_type = element_type;
        } else {
            // No further static array type: treat remaining indices as
            // single-level dynamic peels.
            current_array_type = NULL;
        }
    }

    return root;
}

static void emitPascalCastBuiltin(BytecodeChunk* chunk, const char* name, int argc, int line) {
    int nameIndex = ensureBuiltinStringConstants(chunk, name, NULL);
    writeBytecodeChunk(chunk, CALL_BUILTIN, line);
    emitShort(chunk, (uint16_t)nameIndex, line);
    writeBytecodeChunk(chunk, (uint8_t)argc, line);
}

/* ---- Free Pascal's {$R+} and {$Q+} ----
 * The parser marks each node with the switches in force where it was written
 * (AST.pas_checks). Under {$R+} a value stored into an ordinal variable, or
 * passed for an ordinal parameter, goes through __pas_range first, which
 * raises ERangeError when it is outside the type. Under {$Q+} an integer +,
 * - or * that can overflow goes through __pas_qarith, which raises
 * EIntOverflow. PSCAL works out integer arithmetic in 64 bits as Free Pascal
 * does on a 64-bit target, so only Int64 and QWord arithmetic can overflow;
 * a LongInt sum too large for a LongInt is a range error when stored. */
static bool pascalRangeChecked(AST* node) {
    return frontendIsPascal() && node && (node->pas_checks & PSCAL_LEXER_CHECK_RANGE);
}

static bool pascalOverflowChecked(AST* node) {
    return frontendIsPascal() && node && (node->pas_checks & PSCAL_LEXER_CHECK_OVERFLOW);
}

/* The first and last ordinal of a Char, a Boolean or an enumeration, or of a subrange of one. */
static bool pascalMemberRange(AST* type_def, VarType vt, long long* lo, long long* hi) {
    AST* actual = resolveTypeAlias(type_def);
    if (actual && actual->var_type != TYPE_VOID && actual->var_type != TYPE_UNKNOWN) vt = actual->var_type;
    if (vt != TYPE_CHAR && vt != TYPE_BOOLEAN && vt != TYPE_ENUM) return false;
    if (actual && pascalOrdinalTypeRange(actual, lo, hi, 0)) return true;
    *lo = 0;
    *hi = vt == TYPE_CHAR ? 255 : 1;
    return vt != TYPE_ENUM;
}

/* The range of an ordinal variable or parameter of this type: kind 0 is
 * lo..hi, 1 a QWord, 2 an Int64, 3 lo..hi of a Char, Boolean or enumeration.
 * False for a type with nothing to check (a real...). */
static bool pascalStoreRange(AST* type_def, VarType vt, long long* lo, long long* hi, int* kind) {
    *kind = 3;
    if (pascalMemberRange(type_def, vt, lo, hi)) return true;
    *kind = 0;
    AST* actual = resolveTypeAlias(type_def);
    if (actual) {
        VarType pvt = TYPE_VOID;
        if (pascalOrdinalParamRange(actual, &pvt, lo, hi)) return true;
        if (actual->var_type != TYPE_VOID && actual->var_type != TYPE_UNKNOWN) vt = actual->var_type;
    }
    switch (vt) {
        case TYPE_BYTE: case TYPE_UINT8:  *lo = 0; *hi = UINT8_MAX; return true;
        case TYPE_WORD: case TYPE_UINT16: *lo = 0; *hi = UINT16_MAX; return true;
        case TYPE_INT8:   *lo = INT8_MIN;  *hi = INT8_MAX;  return true;
        case TYPE_INT16:  *lo = INT16_MIN; *hi = INT16_MAX; return true;
        case TYPE_INT32:  *lo = INT32_MIN; *hi = INT32_MAX; return true;
        case TYPE_UINT32: *lo = 0; *hi = UINT32_MAX; return true;
        case TYPE_UINT64: *kind = 1; *lo = 0; *hi = 0; return true;
        case TYPE_INT64:  *kind = 2; *lo = 0; *hi = 0; return true;
        default: return false;
    }
}

static bool pascalIsUnsignedOrdinal(VarType t) {
    return t == TYPE_UINT64 || t == TYPE_UINT32 || t == TYPE_UINT16 || t == TYPE_WORD ||
           t == TYPE_UINT8 || t == TYPE_BYTE;
}

/* Whether a store of `value` into the range needs the check: not for a
 * constant inside it, nor for a plain read of a variable whose own type is
 * inside it, nor for any letter or member whose type is. */
static bool pascalStoreNeedsRangeCheck(AST* value, long long lo, long long hi, int kind) {
    if (!value) return false;
    AST* vdef = resolveTypeAlias(value->type_def);
    VarType vt = (vdef && vdef->var_type != TYPE_VOID && vdef->var_type != TYPE_UNKNOWN)
                 ? vdef->var_type : value->var_type;
    if (kind == 3 && (vt == TYPE_CHAR || vt == TYPE_BOOLEAN || vt == TYPE_ENUM)) {
        Value c = evaluateCompileTimeValue(value);
        long long n = 0, first = 0, last = 0;
        bool constant = valueToOrdinal(&c, &n);
        freeValue(&c);
        if (constant) return n < lo || n > hi;
        return !pascalMemberRange(value->type_def, vt, &first, &last) || first < lo || last > hi;
    }
    if (kind == 3 || vt == TYPE_CHAR || vt == TYPE_BOOLEAN || vt == TYPE_ENUM || isRealType(vt) ||
        vt == TYPE_STRING || vt == TYPE_POINTER) {
        return false;
    }
    if (kind == 2) return vt == TYPE_UINT64 || vt == TYPE_UNKNOWN || vt == TYPE_VOID;
    if (kind == 1) return !pascalIsUnsignedOrdinal(vt);
    Value c = evaluateCompileTimeValue(value);
    if (isIntlikeType(VALUE_TYPE(c)) && VALUE_TYPE(c) != TYPE_BOOLEAN) {
        long long n = VAL_INT(c);
        bool fits = VALUE_TYPE(c) != TYPE_UINT64 && n >= lo && n <= hi;
        freeValue(&c);
        return !fits;
    }
    freeValue(&c);
    bool plain_read = value->type == AST_VARIABLE || value->type == AST_FIELD_ACCESS ||
                      value->type == AST_ARRAY_ACCESS || value->type == AST_DEREFERENCE ||
                      (value->type == AST_PROCEDURE_CALL &&
                       /* A builtin's declared result can be narrower than
                        * what it gives (Trunc and Round give an Int64). */
                       !(value->token && value->token->value && isBuiltin(value->token->value)));
    if (plain_read) {
        long long vlo = 0, vhi = 0;
        int vkind = 0;
        if (pascalStoreRange(value->type_def, value->var_type, &vlo, &vhi, &vkind) &&
            vkind == 0 && vlo >= lo && vhi <= hi) {
            return false;
        }
    }
    return true;
}

static void emitPascalRange(long long lo, long long hi, int kind, BytecodeChunk* chunk, int line) {
    emitConstant(chunk, addIntConstant(chunk, lo), line);
    emitConstant(chunk, addIntConstant(chunk, hi), line);
    emitConstant(chunk, addIntConstant(chunk, kind), line);
    emitPascalCastBuiltin(chunk, "__pas_range", 4, line);
}

/* {$R+}: the value on top of the stack is about to go into a variable or
 * parameter of this type. False when that needs no check; with no chunk it
 * only answers that. */
static bool emitPascalRangeCheck(AST* type_def, VarType vt, AST* value, BytecodeChunk* chunk, int line) {
    long long lo = 0, hi = 0;
    int kind = 0;
    if (!pascalStoreRange(type_def, vt, &lo, &hi, &kind)) return false;
    if (!pascalStoreNeedsRangeCheck(value, lo, hi, kind)) return false;
    if (chunk) emitPascalRange(lo, hi, kind, chunk, line);
    return true;
}

static bool pascalIs64BitInt(AST* node) {
    if (!node) return false;
    AST* d = resolveTypeAlias(node->type_def);
    VarType t = (d && d->var_type != TYPE_VOID && d->var_type != TYPE_UNKNOWN) ? d->var_type : node->var_type;
    if (t == TYPE_INT64 || t == TYPE_UINT64) return true;
    /* A constant that needs 64 bits (High(Int64), 9223372036854775807, a
     * const of either) is an Int64 operand, whatever its node was typed. */
    if (node->type == AST_NUMBER || node->type == AST_VARIABLE ||
        (node->type == AST_PROCEDURE_CALL && node->child_count == 1)) {
        Value v = evaluateCompileTimeValue(node);
        VarType vt = VALUE_TYPE(v);
        bool wide = vt == TYPE_INT64 || vt == TYPE_UINT64 ||
                    (IS_INTLIKE(v) && (AS_INTEGER(v) > INT32_MAX || AS_INTEGER(v) < INT32_MIN));
        freeValue(&v);
        if (wide) return true;
    }
    return false;
}

static bool pascalIsIntOperand(AST* node) {
    if (!node) return false;
    AST* d = resolveTypeAlias(node->type_def);
    VarType t = (d && d->var_type != TYPE_VOID && d->var_type != TYPE_UNKNOWN) ? d->var_type : node->var_type;
    if (isIntegerFamilyType(t)) return true;
    /* High(Int64) and the like, typed only by their constant value. */
    if (node->type == AST_PROCEDURE_CALL && node->child_count == 1) {
        Value v = evaluateCompileTimeValue(node);
        bool intlike = IS_INTLIKE(v) && VALUE_TYPE(v) != TYPE_CHAR && VALUE_TYPE(v) != TYPE_BOOLEAN &&
                       VALUE_TYPE(v) != TYPE_ENUM;
        freeValue(&v);
        return intlike;
    }
    return false;
}

/* {$Q+}: whether an integer +, - or * of these operands can overflow (only
 * in 64 bits, see above). */
static bool pascalNeedsOverflowCheck(AST* op_node, AST* left, AST* right) {
    if (!pascalOverflowChecked(op_node)) return false;
    if (!pascalIsIntOperand(left) || !pascalIsIntOperand(right)) return false;
    return pascalIs64BitInt(op_node) || pascalIs64BitInt(left) || pascalIs64BitInt(right);
}

static void emitPascalQArith(BytecodeChunk* chunk, int op, int line) {
    emitConstant(chunk, addIntConstant(chunk, op), line);
    emitPascalCastBuiltin(chunk, "__pas_qarith", 3, line);
}

/* A pointer type whose target is Char: PChar, PAnsiChar, a program's ^Char. */
static bool pascalIsCharPointerType(AST* t) {
    t = resolveTypeAlias(t);
    if (!t || t->type != AST_POINTER_TYPE || !t->right) return false;
    AST* base = t->right;
    if (base->var_type == TYPE_CHAR) return true;
    if (base->token && base->token->value) {
        AST* looked = resolveTypeAlias(lookupType(base->token->value));
        if (looked && looked->var_type == TYPE_CHAR) return true;
        return strcasecmp(base->token->value, "char") == 0 || strcasecmp(base->token->value, "ansichar") == 0;
    }
    return false;
}

/* The VarType a pointer type's target has when it is a fixed-size number,
 * Boolean or Char (what a cast pointer over bytes reads); TYPE_UNKNOWN for
 * any other target (a record, a string, an array...). */
static VarType pascalPointerViewType(AST* t) {
    t = resolveTypeAlias(t);
    if (!t || t->type != AST_POINTER_TYPE || !t->right) return TYPE_UNKNOWN;
    AST* base = t->right;
    VarType vt = base->var_type;
    if (base->token && base->token->value) {
        AST* looked = resolveTypeAlias(lookupType(base->token->value));
        if (looked && looked->type != AST_RECORD_TYPE && looked->type != AST_ARRAY_TYPE &&
            looked->type != AST_POINTER_TYPE) {
            vt = looked->var_type;
        } else if (looked) {
            return TYPE_UNKNOWN;
        } else {
            VarType named = lookupBuiltinPascalTypeName(base->token->value);
            if (named != TYPE_VOID) vt = named;
        }
    }
    switch (vt) {
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_INT8: case TYPE_BOOLEAN: case TYPE_CHAR:
        case TYPE_WORD: case TYPE_UINT16: case TYPE_INT16:
        case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT:
        case TYPE_INT64: case TYPE_UINT64: case TYPE_DOUBLE:
            return vt;
        default:
            return TYPE_UNKNOWN;
    }
}

/* An expression whose type is a pointer to Char (a PChar). */
static bool pascalIsPCharExpr(AST* n) {
    if (!n || astNoRoomFor(n) || !frontendIsPascal()) return false;
    if (n->type == AST_PROCEDURE_CALL && n->token && n->token->value &&
        (strcasecmp(n->token->value, "pchar") == 0 || strcasecmp(n->token->value, "pansichar") == 0) &&
        !lookupType(n->token->value)) {
        return true;
    }
    if (n->var_type != TYPE_POINTER) return false;
    if (n->type == AST_PROCEDURE_CALL && n->token && n->token->value && !n->type_def &&
        strncasecmp(n->token->value, "str", 3) == 0 && isBuiltin(n->token->value)) {
        return true;   /* StrScan, StrPos, StrCopy...: a PChar */
    }
    if (n->type == AST_BINARY_OP && n->left && pascalIsPCharExpr(n->left)) return true;   /* p + 1 */
    return n->type_def && pascalIsCharPointerType(n->type_def);
}

/* `T` of Rea's `T pick<T>(T a, T b)`, or the type of a value that only the run can tell: what has it
 * takes a value of any type. */
static bool isReaTypeParameter(const AST* type) {
    return frontendIsRea() && type && type->type == AST_TYPE_REFERENCE && type->var_type == TYPE_UNKNOWN;
}

static bool pascalIsCharPointerType(AST* t);
static bool pascalIsPCharSource(AST* n);
static AST* pascalCharArrayType(AST* type, bool open);
/* A value argument a PChar parameter takes (a string, a Char, an array of
 * Char or another PChar), or a PChar a string parameter takes. */
static bool pascalPCharArgMatches(AST* param_type, AST* param_node, AST* arg) {
    if (!frontendIsPascal() || !param_type || !arg || (param_node && param_node->by_ref)) return false;
    if (pascalIsCharPointerType(param_type)) return pascalIsPCharExpr(arg) || pascalIsPCharSource(arg);
    if (arg->type == AST_STRING && pascalCharArrayType(param_type, true)) return true;   /* p('abc'), p(c: array of Char) */
    AST* pt = resolveTypeAlias(param_type);
    return pt && (pt->var_type == TYPE_STRING || pt->var_type == TYPE_UNICODE_STRING) && pascalIsPCharExpr(arg);
}

/* An expression PChar(x) converts rather than keeps: a string, a Char or an
 * array of Char. */
static bool pascalIsPCharSource(AST* n) {
    if (!n) return false;
    if (n->var_type == TYPE_STRING || n->var_type == TYPE_CHAR) return true;
    if (n->var_type == TYPE_ARRAY) return true;
    return false;
}

/* The type `array[low..high] of Char`, one dimension; with `open` the open
 * array parameter `array of Char` too. */
static AST* pascalCharArrayType(AST* type, bool open) {
    AST* t = (type && frontendIsPascal()) ? resolveTypeAlias(type) : NULL;
    if (t && t->type == AST_TYPE_DECL && t->left) t = resolveTypeAlias(t->left);
    if (!t || t->type != AST_ARRAY_TYPE || t->var_type == TYPE_SET || !t->right) return NULL;
    if (t->child_count != 1 && !(open && t->child_count == 0)) return NULL;
    AST* element = resolveTypeAlias(t->right);
    return element && element->var_type == TYPE_CHAR ? t : NULL;
}

/* An array of Char used as a value where text is wanted: in Pascal it stands
 * for the text it holds. */
static bool pascalIsCharArrayExpr(AST* n) {
    return n && n->var_type == TYPE_ARRAY && pascalCharArrayType(n->type_def, true) != NULL;
}

/* f('abc') for f(c: TChars), TChars = array[1..4] of Char: the string on the
 * stack becomes such an array. */
static void emitPascalCharsOfText(BytecodeChunk* chunk, AST* array_type, int line) {
    AST* range = array_type->child_count == 1 ? array_type->children[0] : NULL;
    int argc = 1;
    if (range) {
        AST* bounds = resolveTypeAlias(range);
        if (bounds && bounds->type == AST_SUBRANGE) range = bounds;
        Value low = range->left ? evaluateCompileTimeValue(range->left) : makeVoid();
        Value high = range->right ? evaluateCompileTimeValue(range->right) : makeVoid();
        if (IS_INTLIKE(low) && IS_INTLIKE(high)) {
            emitConstant(chunk, addIntConstant(chunk, AS_INTEGER(low)), line);
            emitConstant(chunk, addIntConstant(chunk, AS_INTEGER(high)), line);
            argc = 3;
        }
        freeValue(&low);
        freeValue(&high);
    }
    emitPascalCastBuiltin(chunk, "__pas_chars_of_text", argc, line);
}

/* A built-in that takes an array of Char as the array it is, or that turns it
 * into text itself. */
static bool pascalBuiltinTakesCharArray(const char* name) {
    static const char* const names[] = {
        "length", "high", "low", "sizeof", "bitsizeof", "copy", "setlength", "write", "writeln", "read", "readln",
        "fillchar", "move", "fillbyte", "fillword", "filldword", "fillqword", "indexbyte", "indexchar", "indexchar0",
        "indexword", "indexdword", "indexqword", "comparebyte", "comparechar", "comparechar0", "compareword",
        "comparedword", "readstr", "reallocmem", "blockread", "blockwrite", "fileread", "filewrite", "pchar", "pansichar", "swap",
        "new", "dispose", "addr", "assigned", "pos", "strpas", "strlen", "strcopy", "strpcopy", "strlcopy", "strplcopy",
        "strcat", "strcomp", "stricomp", "strlcomp", "strlicomp", "strend", "strscan", "strpos", "strupper", "strlower",
        "strnew", "strdispose"
    };
    if (strncasecmp(name, "__pas_", 6) == 0 || strncasecmp(name, "thread", 6) == 0 ||
        strcasecmp(name, "createthread") == 0) return true;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcasecmp(name, names[i]) == 0) return true;
    }
    return false;
}

/* Whether arg is an array in a Concat of arrays or an Insert into one, where it isn't text. */
static bool pascalArgumentStaysArray(const char* builtin, const AST* arg) {
    const AST* call = arg ? arg->parent : NULL;
    if (!call || call->type != AST_PROCEDURE_CALL) return false;
    if (strcasecmp(builtin, "concat") == 0) return call->var_type == TYPE_ARRAY;
    return strcasecmp(builtin, "insert") == 0 && call->child_count == 3 && call->children[1] &&
           call->children[1]->var_type == TYPE_ARRAY;
}

/* The argument of a built-in, on the stack: an array of Char as its text. */
static void emitPascalTextArgument(const char* builtin, AST* arg, BytecodeChunk* chunk, int line) {
    if (builtin && pascalArgumentStaysArray(builtin, arg)) return;
    if (!builtin || !pascalIsCharArrayExpr(arg) || pascalBuiltinTakesCharArray(builtin)) return;
    emitPascalCastBuiltin(chunk, "__pas_pchar_to_string", 1, line);
}

/* The argument (already on the stack) as a PChar: __pas_to_pchar(x, fresh),
 * fresh for a literal, which gets its own copy. */
static void emitPascalToPChar(BytecodeChunk* chunk, AST* arg, int line) {
    bool literal = arg && arg->type == AST_STRING;
    writeBytecodeChunk(chunk, literal ? CONST_1 : CONST_0, line);
    emitPascalCastBuiltin(chunk, "__pas_to_pchar", 2, line);
}

/* Whether evaluating `node` a second time could do anything: a call might. */
static bool expressionHasCall(const AST* node) {
    if (!node || astNoRoomFor(node)) return false;
    if (node->type == AST_PROCEDURE_CALL) return true;
    if (expressionHasCall(astOwnLeft(node)) || expressionHasCall(node->right) || expressionHasCall(node->extra)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (expressionHasCall(node->children[i])) return true;
    }
    return false;
}

/* After the address of a row, b[2] of array[1..2, 1..3]: it has to last as long as the parameter or pointer it is for.
 * (Its type is the one pascalRowType made, the `extra` of the array's.) */
static void emitPascalRowPointer(AST* arg, BytecodeChunk* chunk, int line) {
    AST* type = frontendIsPascal() && arg && arg->type == AST_ARRAY_ACCESS ? arg->type_def : NULL;
    if (type && type->type == AST_ARRAY_TYPE && type->parent && type->parent->type == AST_ARRAY_TYPE && type->parent->extra == type)
        emitPascalCastBuiltin(chunk, "__pas_row_pointer", 1, line);
}

/* After the address of `@a[k]`: ties the pointer to the array it points into
 * (__pas_element_pointer), which p[i] needs. */
static void emitPascalElementPointerOwner(AST* element, BytecodeChunk* chunk, int line) {
    emitPascalRowPointer(element, chunk, line);
    if (!frontendIsPascal() || !element || element->type != AST_ARRAY_ACCESS || !element->left) return;
    /* a[i, j] of an array of arrays is (a[i])[j]: the array is a[i]. */
    AST* nested = buildNestedArrayAccessChain(element);
    AST* base = nested ? nested->left : element->left;
    if (base && !isPascalStringType(base->var_type) && !expressionHasCall(base)) {
        compileLValue(base, chunk, line);
        emitPascalCastBuiltin(chunk, "__pas_element_pointer", 2, line);
    }
    if (nested) freeAST(nested);
}

// A bare `[]` handed to a typed slot -- a parameter, a function's return value
// -- takes that slot's element type, as a declaration's initializer and an
// assignment's right-hand side already do. Built untyped (TYPE_UNKNOWN), the
// array kept no element type, and every later SetLength on it (Aether lowers
// `xs + [v]` to one) rebuilt each slot through makeValueForType, printing
// "unhandled type 0 (UNKNOWN_VAR_TYPE)" once per slot: a recursive search
// that passed `[]` down printed it thousands of times.
static bool isEmptyArrayLiteral(AST* node) {
    return node && node->type == AST_ARRAY_LITERAL && node->child_count == 0;
}

/* Free Pascal's thread routines that are not plain builtins: BeginThread
 * starts a routine as CreateThread does, and a TRTLCriticalSection is a
 * variable holding a recursive mutex's number. Returns false for any other
 * name. `as_value` keeps BeginThread's result, the thread id, on the stack. */
static bool compilePascalThreadCall(AST* node, const char* name, BytecodeChunk* chunk, int line, bool as_value) {
    if (strcasecmp(name, "beginthread") == 0) {
        if (node->child_count < 1 || node->child_count > 4) {
            fprintf(stderr, "%s: Compiler Error: BeginThread expects (function, parameter, var thread id, stack size), "
                            "the last three optional.\n", pscalLineName(line));
            compiler_had_error = true;
            return true;
        }
        compileProcedureReferenceArgument(node->children[0], chunk, getLine(node->children[0]));
        if (node->child_count >= 2) {
            compileRValue(node->children[1], chunk, getLine(node->children[1]));
        } else {
            emitConstant(chunk, addNilConstant(chunk), line);
        }
        emitConstant(chunk, addIntConstant(chunk, 1), line);
        writeBytecodeChunk(chunk, CALL_HOST, line);
        writeBytecodeChunk(chunk, (uint8_t)HOST_FN_CREATE_THREAD_ADDR, line);
        if (node->child_count >= 3) {
            if (as_value) writeBytecodeChunk(chunk, DUP, line);
            compileLValue(node->children[2], chunk, line);
            writeBytecodeChunk(chunk, SWAP, line);
            writeBytecodeChunk(chunk, SET_INDIRECT, line);
        } else if (!as_value) {
            writeBytecodeChunk(chunk, POP, line);
        }
        if (node->child_count == 4) {
            /* The VM sizes a thread's stack itself. */
            compileRValue(node->children[3], chunk, line);
            writeBytecodeChunk(chunk, POP, line);
        }
        return true;
    }
    static const struct { const char* name; OpCode op; } kSections[] = {
        {"initcriticalsection", RCMUTEX_CREATE}, {"entercriticalsection", MUTEX_LOCK},
        {"leavecriticalsection", MUTEX_UNLOCK},  {"donecriticalsection", MUTEX_DESTROY},
    };
    for (size_t i = 0; !as_value && i < sizeof(kSections) / sizeof(kSections[0]); i++) {
        if (strcasecmp(name, kSections[i].name) != 0) continue;
        if (node->child_count != 1) {
            fprintf(stderr, "%s: Compiler Error: '%s' expects a TRTLCriticalSection variable.\n", pscalLineName(line), pscalPlainName(name));
            compiler_had_error = true;
            return true;
        }
        if (kSections[i].op == RCMUTEX_CREATE) {
            compileLValue(node->children[0], chunk, line);
            writeBytecodeChunk(chunk, RCMUTEX_CREATE, line);
            writeBytecodeChunk(chunk, SET_INDIRECT, line);
        } else {
            compileRValue(node->children[0], chunk, line);
            writeBytecodeChunk(chunk, (uint8_t)kSections[i].op, line);
        }
        return true;
    }
    return false;
}

/* A static array or a record on the stack for a by-value parameter: the
 * parameter may not go on sharing the variable's storage where the program
 * takes addresses inside such variables (__pas_value_array). A `const`
 * parameter of Pascal's may be the variable itself, and stays shared; C's is a
 * copy like any other. What a function of C returns may be a variable's. */
static void emitPascalValueAggregate(AST* param_type, bool is_const, AST* arg, BytecodeChunk* chunk, int line) {
    if (!arg || !(frontendIsClike() || (frontendIsPascal() && !is_const && arg->type != AST_PROCEDURE_CALL))) return;
    AST* type = resolveTypeAlias(param_type);
    if (type && ((type->type == AST_ARRAY_TYPE && type->child_count > 0) || type->type == AST_RECORD_TYPE)) {
        emitPascalCastBuiltin(chunk, "__pas_value_array", 1, getLine(arg) > 0 ? getLine(arg) : line);
    }
}

/* Whether the program takes an address inside an array or a record. */
static PSCAL_THREAD_LOCAL bool pascal_interior_refs = false;

static bool pascalIsInteriorLValue(const AST* node) {
    if (frontendIsClike()) {
        /* Only a struct is passed by value there, not an array. */
        while (node && node->type == AST_ARRAY_ACCESS) node = node->left;
        return node && node->type == AST_FIELD_ACCESS;
    }
    return node && (node->type == AST_ARRAY_ACCESS || node->type == AST_FIELD_ACCESS);
}

/* A user routine's var argument. */
/* Whether the built-in routine `name` changes the variable that it is given as argument `index` of `count`. */
bool builtinChangesArgument(const char* name, int index, int count, const AST* arg) {
    if (strcasecmp(name, "read") == 0 || strcasecmp(name, "__scanf") == 0) return index > 0 || arg->var_type != TYPE_FILE;
    return (
        (index == 0 && (strcasecmp(name, "new") == 0 || strcasecmp(name, "dispose") == 0 || strcasecmp(name, "assign") == 0 || strcasecmp(name, "reset") == 0 || strcasecmp(name, "rewrite") == 0 || strcasecmp(name, "append") == 0 || strcasecmp(name, "close") == 0 || strcasecmp(name, "rename") == 0 || strcasecmp(name, "erase") == 0 || strcasecmp(name, "inc") == 0 || strcasecmp(name, "dec") == 0 || strcasecmp(name, "setlength") == 0 || strcasecmp(name, "mstreamloadfromfile") == 0 || strcasecmp(name, "mstreamsavetofile") == 0 || strcasecmp(name, "mstreamfree") == 0 || strcasecmp(name, "eof") == 0 || strcasecmp(name, "eoln") == 0 || strcasecmp(name, "seekeof") == 0 || strcasecmp(name, "seekeoln") == 0 || strcasecmp(name, "readkey") == 0)) ||
        ((strcasecmp(name, "blockread") == 0 || strcasecmp(name, "blockwrite") == 0) && (index == 0 || index == 1 || index == 3)) ||
        /* GetMem(var p, size) (not GetMem(size)); SetTextBuf(var f, var buf). */
        (index == 0 && count == 2 &&
         (strcasecmp(name, "getmem") == 0 || strcasecmp(name, "allocmem") == 0 ||
          strcasecmp(name, "reallocmem") == 0)) ||
        (frontendIsPascal() && index > 0 && strcasecmp(name, "readstr") == 0) ||
        (index <= 1 && strcasecmp(name, "settextbuf") == 0) ||
        /* Swap(var A, var B); Swap(X) with one argument is a function. */
        (index <= 1 && count == 2 &&
         strcasecmp(name, "swap") == 0) ||
        (index == 0 && strncasecmp(name, "interlocked", 11) == 0) ||
        (index == 1 && (strcasecmp(name, "fileread") == 0 ||
                              strcasecmp(name, "__pas_md5_into") == 0)) ||
        (strcasecmp(name, "readln") == 0 && (index > 0 || (index == 0 && arg->var_type != TYPE_FILE))) ||
        ((strcasecmp(name, "val") == 0 || strcasecmp(name, "valreal") == 0) && index >= 1) ||
        /* Pascal's Delete(var S; ...) and Insert(Source; var S; ...). */
        (frontendIsPascal() && index == 0 && strcasecmp(name, "delete") == 0) ||
        (frontendIsPascal() && index == 1 && strcasecmp(name, "insert") == 0) ||
        // VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md
        // Sec 6.2): ChannelTryReceive(channel, var status, var
        // outValue) needs two genuine var out-parameters -- unlike
        // HttpTryAwait's "out: mstream" (works only because MStream
        // is itself a heap handle mutated in place), a channel's
        // payload can be ANY Value type, and a record-return was
        // tried first and found not to work: Pascal's compiler
        // requires a compile-time-known record shape for `.field`
        // access, which a generic builtin's dynamically-shaped
        // return can't provide (confirmed empirically). A THIRD
        // attempt tried a single `var outValue` with the status as
        // this call's ordinary return value, but this whole
        // is_var_param table only applies when the call is
        // compiled as a bare statement (its return value
        // discarded) -- exactly Val's/Str's own calling shape,
        // confirmed by testing -- not when used inside an
        // assignment/expression, so the status had to become a
        // second var-param too, matching Val's own
        // (input, var-out1, var-out2) shape exactly, called as
        // ChannelTryReceive(channel, status, outValue);
        ((strcasecmp(name, "channeltryreceive") == 0) && index >= 1) ||
        // Aether maps (D68): the writers update the caller's
        // map in place; take/put also move a value through a
        // variable (the third argument).
        ((strcasecmp(name, "aether_map_set") == 0 ||
          strcasecmp(name, "aether_map_remove") == 0) && index == 0) ||
        ((strcasecmp(name, "aether_map_take") == 0 ||
          strcasecmp(name, "aether_map_put") == 0) &&
         (index == 0 || index == 2)) ||
        (strcasecmp(name, "getmousestate") == 0) ||
        (strcasecmp(name, "getscreensize") == 0 && index <= 1) ||
        (strcasecmp(name, "gettextsize") == 0 && index > 0) ||
        (strcasecmp(name, "str") == 0 && index == 1) ||
        (strcasecmp(name, "dosgetdate") == 0) ||
        (strcasecmp(name, "dosgettime") == 0) ||
        /* Dos' GetFAttr(F, Attr): the file and the result by reference. */
        (strcasecmp(name, "getfattr") == 0 && count == 2) ||
        (strcasecmp(name, "getdate") == 0) ||
        (strcasecmp(name, "gettime") == 0) ||
        ((strcasecmp(name, "mandelbrotrow") == 0 ||
          strcasecmp(name, "MandelbrotRow") == 0) && index == 5) ||
        ((strcasecmp(name, "bouncingballs3dstep") == 0 ||
          strcasecmp(name, "BouncingBalls3DStep") == 0) && index >= 12) ||
        ((strcasecmp(name, "bouncingballs3dstepultra") == 0 ||
          strcasecmp(name, "BouncingBalls3DStepUltra") == 0) && index >= 12) ||
        ((strcasecmp(name, "bouncingballs3dstepadvanced") == 0 ||
          strcasecmp(name, "BouncingBalls3DStepAdvanced") == 0) && index >= 15) ||
        ((strcasecmp(name, "bouncingballs3dstepultraadvanced") == 0 ||
          strcasecmp(name, "BouncingBalls3DStepUltraAdvanced") == 0) && index >= 15) ||
        ((strcasecmp(name, "bouncingballs3daccelerate") == 0 ||
          strcasecmp(name, "BouncingBalls3DAccelerate") == 0) && index <= 5)
    );
}

static void compileVarArgument(AST* arg, BytecodeChunk* chunk, int line, bool user_routine) {
    if (user_routine && pascalIsInteriorLValue(arg)) pascal_interior_refs = true;
    compileLValue(arg, chunk, line);
    emitPascalRowPointer(arg, chunk, line);
}

/* The same question about statements not compiled yet. */
static bool pascalTakesInteriorRef(AST* node) {
    if (!node || astNoRoomFor(node)) return false;
    if (node->type == AST_ADDR_OF && pascalIsInteriorLValue(node->left)) return true;
    if (node->type == AST_PROCEDURE_CALL && node->token && node->token->value) {
        bool interior = false;
        for (int i = 0; i < node->child_count && !interior; i++) interior = pascalIsInteriorLValue(node->children[i]);
        Symbol* sym = interior ? lookupProcedure(node->token->value) : NULL;
        if (sym && sym->is_alias && sym->real_symbol) sym = sym->real_symbol;
        AST* decl = sym ? sym->type_def : NULL;
        for (int i = 0; decl && i < node->child_count && i < decl->child_count; i++) {
            if (decl->children[i] && decl->children[i]->by_ref && pascalIsInteriorLValue(node->children[i])) return true;
        }
    }
    if (pascalTakesInteriorRef(astOwnLeft(node)) || pascalTakesInteriorRef(node->right) ||
        pascalTakesInteriorRef(node->extra)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (pascalTakesInteriorRef(node->children[i])) return true;
    }
    return false;
}

/* The length N of a string[N] or ShortString type (255), or 0 for a long
 * string or any other type. */
/* The enumeration a type is or is a subrange of (TMade = Sword..Ring is a
 * TItem), named by its enum type's interned name; NULL for anything else. */
static const char* pascalEnumBaseName(AST* t) {
    for (int hops = 0; t && hops < 16; hops++) {
        if (t->type == AST_TYPE_DECL && t->left) t = t->left;
        else if (t->type == AST_TYPE_REFERENCE && t->right && t->right != t) t = t->right;
        else if ((t->type == AST_TYPE_REFERENCE || t->type == AST_VARIABLE) && t->token &&
                 t->token->value && lookupType(t->token->value) && lookupType(t->token->value) != t)
            t = lookupType(t->token->value);
        else break;
    }
    if (!t) return NULL;
    if (t->type == AST_ENUM_TYPE) return t->token ? t->token->value : NULL;
    if (t->type == AST_SUBRANGE && t->left) {
        Value lo = evaluateCompileTimeValue(t->left);
        const char* name = NULL;
        if (VALUE_TYPE(lo) == TYPE_ENUM) name = AS_ENUM(lo).enum_name;
        freeValue(&lo);
        return name;
    }
    return NULL;
}

static long long pascalShortStringCap(AST* td) {
    for (int hops = 0; td && hops < 16; hops++) {
        if (td->type == AST_TYPE_REFERENCE && td->right && td->right != td) {
            td = td->right;
        } else if ((td->type == AST_TYPE_REFERENCE || td->type == AST_VARIABLE) &&
                   td->var_type != TYPE_STRING && td->token && td->token->value) {
            AST* looked = lookupType(td->token->value);
            if (!looked || looked == td) break;
            td = looked;
        } else if (td->type == AST_TYPE_DECL && td->left) {
            td = td->left;
        } else {
            break;
        }
    }
    if (!td || td->var_type != TYPE_STRING) return 0;
    if (td->right && td->right->type == AST_NUMBER) {
        Value cv = evaluateCompileTimeValue(td->right);
        long long cap = IS_INTLIKE(cv) ? AS_INTEGER(cv) : 0;
        freeValue(&cv);
        return cap > 0 ? cap : 0;
    }
    if (td->token && td->token->value && strcasecmp(td->token->value, "shortstring") == 0) return 255;
    return 0;
}

/* Whether a Pascal `+` joins only ShortStrings (string[N], ShortString,
 * plain `string` without {$H+}), string literals and Chars, with at least
 * one ShortString among them. Free Pascal gives such a concatenation the
 * ShortString type, so it holds at most 255 characters: in
 * `writeln('Doors: ' + s)` with a full s, the text is cut at 255. Any long
 * string operand (an AnsiString, a function result typed so) makes it long. */
static int pascalShortConcatKind(AST* e) {
    /* 2: a ShortString operand, 1: a literal or Char, 0: anything else. */
    if (!e || astNoRoomFor(e)) return 0;
    if (e->type == AST_STRING || e->var_type == TYPE_CHAR) return 1;
    if (e->type == AST_BINARY_OP && e->token && e->token->type == TOKEN_PLUS &&
        isPascalStringType(e->var_type)) {
        int l = pascalShortConcatKind(e->left), r = pascalShortConcatKind(e->right);
        if (!l || !r) return 0;
        return (l == 2 || r == 2) ? 2 : 1;
    }
    if ((e->type == AST_VARIABLE || e->type == AST_FIELD_ACCESS || e->type == AST_ARRAY_ACCESS ||
         e->type == AST_DEREFERENCE) && isPascalStringType(e->var_type)) {
        long long cap = pascalShortStringCap(e->type_def);
        if (cap > 0 && cap <= 255) return 2;
    }
    return 0;
}

static PSCAL_THREAD_LOCAL AST* gShortConcatInProgress = NULL;

/* Free Pascal refuses Write and WriteLn of a pointer ("Can't read or write
 * variables of this type"); a PChar writes its text. PSCAL printed the
 * pointer's inner form, POINTER(@0x...), which no program means. */
/* Whether evaluating `n` may call a routine of the program's (or a unit's)
 * or an I/O function such as IOResult: something whose effects the output
 * may show. */
static bool pascalExprCallsRoutine(AST* n) {
    if (!n || astNoRoomFor(n)) return false;
    if (n->type == AST_PROCEDURE_CALL || n->type == AST_VARIABLE) {
        const char* name = n->token ? n->token->value : NULL;
        if (name) {
            char lower[MAX_SYMBOL_LENGTH];
            size_t len = strlen(name);
            if (len < sizeof(lower)) {
                for (size_t i = 0; i <= len; i++) lower[i] = (char)tolower((unsigned char)name[i]);
                if (lookupProcedure(lower)) return true;
                if (n->type == AST_PROCEDURE_CALL) {
                    static const char* const kIoFunctions[] = {
                        "ioresult", "eof", "eoln", "seekeof", "seekeoln", "readkey", "filepos", "filesize", NULL
                    };
                    for (int i = 0; kIoFunctions[i]; i++)
                        if (strcmp(lower, kIoFunctions[i]) == 0) return true;
                }
            }
        }
    }
    if (pascalExprCallsRoutine(astOwnLeft(n)) || pascalExprCallsRoutine(n->right) ||
        pascalExprCallsRoutine(n->extra))
        return true;
    for (int i = 0; i < n->child_count; i++)
        if (pascalExprCallsRoutine(n->children[i])) return true;
    return false;
}

/* Free Pascal writes each argument of Write/Writeln before it evaluates the
 * next, so writeln('a=', f(1)) prints "a=" before anything f prints, and
 * writeln('io=', IOResult) with an error pending skips the "io=". When an
 * argument after the first calls a routine, each argument gets a write of
 * its own, which keeps that order. */
static bool pascalWriteNeedsArgOrder(AST* node, int payloadStart) {
    if (!frontendIsPascal() || !node) return false;
    for (int i = payloadStart + 1; i < node->child_count; i++)
        if (pascalExprCallsRoutine(node->children[i])) return true;
    return false;
}

static void pascalCheckWriteArgs(AST* node, int payloadStart, int line) {
    if (!frontendIsPascal() || !node || payloadStart > 0) return;
    for (int i = payloadStart; i < node->child_count; i++) {
        AST* arg = node->children[i];
        if (arg && arg->type == AST_FORMATTED_EXPR && arg->left) arg = arg->left;
        if (!arg || arg->var_type != TYPE_POINTER || pascalIsPCharExpr(arg)) continue;
        if (arg->type == AST_NIL) continue;
        fprintf(stderr, "%s: Compiler Error: Write and WriteLn cannot write a pointer (Free Pascal refuses it too); write what it points to, or PtrUInt(p) for its address.\n",
                pscalLineName(getLine(arg) > 0 ? getLine(arg) : line));
        compiler_had_error = true;
        return;
    }
}


static void compileCallArgumentRValueForParam(AST* node, AST* param_type_hint, bool is_const,
                                              BytecodeChunk* chunk, int current_line_approx) {
    if (param_type_hint && isEmptyArrayLiteral(node)) {
        emitEmptyArrayLiteralForType(param_type_hint, chunk,
                                     getLine(node) > 0 ? getLine(node) : current_line_approx);
        return;
    }
    compileRValue(node, chunk, current_line_approx);
    if (frontendIsPascal() && param_type_hint && node) {
        int pline = getLine(node) > 0 ? getLine(node) : current_line_approx;
        AST* pt = resolveTypeAlias(param_type_hint);
        if (pascalIsCharPointerType(param_type_hint) && !pascalIsPCharExpr(node) && pascalIsPCharSource(node)) {
            emitPascalToPChar(chunk, node, pline);   /* f('text'), f(buf) for f(p: PChar) */
            return;
        }
        if (pt && (pt->var_type == TYPE_STRING || pt->var_type == TYPE_UNICODE_STRING) &&
            (pascalIsPCharExpr(node) || node->var_type == TYPE_ARRAY)) {
            emitPascalCastBuiltin(chunk, "__pas_pchar_to_string", 1, pline);   /* g(p), g(chars) for g(s: string) */
            return;
        }
        AST* chars = isPascalStringType(node->var_type) || node->var_type == TYPE_CHAR
                         ? pascalCharArrayType(param_type_hint, true) : NULL;
        if (chars) {
            emitPascalCharsOfText(chunk, chars, pline);
            return;
        }
        if (pt && pt->var_type == TYPE_STRING && node->var_type == TYPE_CHAR) {
            /* f('b') or f(c) for f(const s: string): the routine gets a
             * one-character string; it got the Char, and Pos(x, s) and
             * the like refused it. */
            emitConstant(chunk, addStringConstant(chunk, ""), pline);
            writeBytecodeChunk(chunk, SWAP, pline);
            writeBytecodeChunk(chunk, ADD, pline);
            return;
        }
        long long scap = pascalShortStringCap(param_type_hint);
        if (scap > 0 && scap <= 255 && isPascalStringType(node->var_type) &&
            !(pascalShortStringCap(node->type_def) > 0 && pascalShortStringCap(node->type_def) <= scap)) {
            /* f(s) for f(const x: string[5]) or a ShortString parameter:
             * the routine gets the text cut to the parameter's length, as
             * an assignment to it would cut it (Free Pascal converts). */
            emitConstant(chunk, addIntConstant(chunk, 1), pline);
            emitConstant(chunk, addIntConstant(chunk, scap), pline);
            int nameIndex = ensureBuiltinStringConstants(chunk, "copy", NULL);
            writeBytecodeChunk(chunk, CALL_BUILTIN, pline);
            emitShort(chunk, (uint16_t)nameIndex, pline);
            writeBytecodeChunk(chunk, 3, pline);
            return;
        }
        if (node->type == AST_ADDR_OF && pascalPointerViewType(param_type_hint) != TYPE_UNKNOWN) {
            /* f(@b[k]) for f(w: PWord): Free Pascal's @ is an untyped
             * pointer, and w reads Words over the bytes there. */
            emitConstant(chunk, addIntConstant(chunk, (long long)pascalPointerViewType(param_type_hint)), pline);
            emitPascalCastBuiltin(chunk, "__pas_view_pointer", 2, pline);
            return;
        }
    }
    emitPascalValueAggregate(param_type_hint, is_const, node, chunk, current_line_approx);
    if (param_type_hint && pascalRangeChecked(node)) {
        emitPascalRangeCheck(param_type_hint, param_type_hint->var_type, node, chunk,
                             getLine(node) > 0 ? getLine(node) : current_line_approx);
    }
    VarType narrowed = pascalNarrowedArgType(param_type_hint, node);
    if (narrowed != TYPE_VOID) {
        int line = getLine(node) > 0 ? getLine(node) : current_line_approx;
        emitConstant(chunk, addIntConstant(chunk, (long long)narrowed), line);
        int nameIndex = ensureBuiltinStringConstants(chunk, "__pascal_to_ordinal", NULL);
        writeBytecodeChunk(chunk, CALL_BUILTIN, line);
        emitShort(chunk, (uint16_t)nameIndex, line);
        writeBytecodeChunk(chunk, 2, line);
    }
}

static bool isFormatOpenArrayCall(const char* calleeName, AST* node, int receiver_offset) {
    if (!calleeName || !node || strcasecmp(calleeName, "format") != 0) {
        return false;
    }
    int arg_count = node->child_count - receiver_offset;
    if (arg_count != 2) {
        return false;
    }
    int set_index = receiver_offset + 1;
    if (set_index < 0 || set_index >= node->child_count) {
        return false;
    }
    AST* set_arg = node->children[set_index];
    return set_arg && set_arg->type == AST_SET;
}

static int getFormatOpenArrayExpandedArgCount(const char* calleeName, AST* node, int receiver_offset) {
    if (!node) {
        return 0;
    }
    int arg_count = node->child_count - receiver_offset;
    if (arg_count < 0) {
        arg_count = 0;
    }
    if (!isFormatOpenArrayCall(calleeName, node, receiver_offset)) {
        return arg_count;
    }
    AST* set_arg = node->children[receiver_offset + 1];
    return 1 + (set_arg ? set_arg->child_count : 0);
}

static void compileFormatOpenArrayArgs(AST* node, BytecodeChunk* chunk, int receiver_offset) {
    if (!node || !chunk || !isFormatOpenArrayCall("format", node, receiver_offset)) {
        return;
    }
    AST* fmt_arg = node->children[receiver_offset];
    AST* set_arg = node->children[receiver_offset + 1];
    compileRValue(fmt_arg, chunk, getLine(fmt_arg));
    if (!set_arg) {
        return;
    }
    for (int i = 0; i < set_arg->child_count; ++i) {
        AST* child = set_arg->children[i];
        if (child && child->type == AST_FORMATTED_EXPR && child->left) {
            child = child->left;
        }
        compileRValue(child, chunk, getLine(child));
        emitPascalTextArgument("format", child, chunk, getLine(child));
    }
}

static bool appendConstArrayDim(ConstArrayDimInfo** dims, int* count, int* capacity,
                                long long index, long long lower, long long upper) {
    if (!dims || !count || !capacity) return false;
    if (*count >= *capacity) {
        int new_capacity = (*capacity < 8) ? 8 : (*capacity * 2);
        ConstArrayDimInfo* resized = realloc(*dims, (size_t)new_capacity * sizeof(ConstArrayDimInfo));
        if (!resized) {
            return false;
        }
        *dims = resized;
        *capacity = new_capacity;
    }
    (*dims)[*count].index = index;
    (*dims)[*count].lower = lower;
    (*dims)[*count].upper = upper;
    (*count)++;
    return true;
}

static bool computeConstantArrayAccess(AST* node, ConstArrayAccessInfo* info) {
    if (!node || node->type != AST_ARRAY_ACCESS || !info) return false;

    AST* chain[64];
    int chain_len = 0;
    AST* current = node;
    while (current && current->type == AST_ARRAY_ACCESS) {
        if (chain_len >= (int)(sizeof(chain) / sizeof(chain[0]))) {
            return false;
        }
        chain[chain_len++] = current;
        current = current->left;
    }

    if (chain_len == 0 || !current) {
        return false;
    }

    AST* base_expr = current;
    if (!isValidConstArrayBase(base_expr)) {
        return false;
    }

    AST* current_type = resolveArrayTypeForExpression(base_expr);
    if (!current_type) {
        return false;
    }

    ConstArrayDimInfo* dims = NULL;
    int dims_count = 0;
    int dims_capacity = 0;
    bool success = true;
    // Dimensions already consumed within current_type's own subrange list.
    // A bracket-chain segment (e.g. the `[1]` in `f[1][2]`) may consume
    // fewer indices than a flat multi-dim array level declares (e.g.
    // `array[1..2,1..3] of integer` has child_count 2), so this cursor must
    // persist across segments -- only advance to the element type once a
    // level's declared dimensions are *fully* consumed, however many
    // segments that took.
    int dim_cursor = 0;
    // Set once the base array's own dimensions are all indexed. The *_CONST
    // opcodes take a flat offset into that one array; an element that is
    // itself an array (`array[1..3] of array[1..3] of integer`) is a separate
    // value, so indexing into it cannot fold into the same offset. It used to:
    // `b[1][2] := 5` became offset 1 into b and overwrote all of b[2].
    bool base_level_done = false;

    for (int seg = chain_len - 1; seg >= 0 && success; --seg) {
        AST* segment = chain[seg];

        for (int idx = 0; idx < segment->child_count && success; ++idx) {
            if (base_level_done) {
                success = false;
                break;
            }
            AST* array_type = resolveTypeAlias(current_type);
            if (!array_type || array_type->type != AST_ARRAY_TYPE || dim_cursor >= array_type->child_count) {
                success = false;
                break;
            }

            AST* idx_expr = segment->children[idx];
            Value idx_val = evaluateCompileTimeValue(idx_expr);
            long long idx_num = 0;
            bool have_index = valueToOrdinal(&idx_val, &idx_num);
            freeValue(&idx_val);
            if (!have_index) {
                success = false;
                break;
            }

            AST* subrange = resolveTypeAlias(array_type->children[dim_cursor]);
            if (!subrange || subrange->type != AST_SUBRANGE || !subrange->left || !subrange->right) {
                success = false;
                break;
            }

            Value low_v = evaluateCompileTimeValue(subrange->left);
            Value high_v = evaluateCompileTimeValue(subrange->right);
            long long lower = 0, upper = -1;
            bool have_lower = valueToOrdinal(&low_v, &lower);
            bool have_upper = valueToOrdinal(&high_v, &upper);
            freeValue(&low_v);
            freeValue(&high_v);
            if (!have_lower || !have_upper) {
                success = false;
                break;
            }

            if (idx_num < lower || idx_num > upper) {
                success = false;
                break;
            }

            if (!appendConstArrayDim(&dims, &dims_count, &dims_capacity, idx_num, lower, upper)) {
                success = false;
                break;
            }

            dim_cursor++;
            if (dim_cursor >= array_type->child_count) {
                current_type = resolveTypeAlias(array_type->right);
                dim_cursor = 0;
                base_level_done = true;
            }
        }
    }

    // A nonzero cursor here means the chain ended mid-level -- e.g. a bare
    // `f[1]` slice of a flat 2-dim array -- which is a sub-array, not a
    // complete scalar offset. The *_CONST opcodes have no notion of a
    // partial/sliced offset, so bail to the dimension_count-aware dynamic
    // path (GET_ELEMENT_ADDRESS/LOAD_ELEMENT_VALUE) for that case.
    if (!success || dims_count == 0 || dim_cursor != 0) {
        free(dims);
        return false;
    }

    long long offset = 0;
    long long multiplier = 1;
    for (int i = dims_count - 1; i >= 0; --i) {
        long long span = dims[i].upper - dims[i].lower + 1;
        offset += (dims[i].index - dims[i].lower) * multiplier;
        multiplier *= span;
    }

    free(dims);

    if (offset < 0 || offset > (long long)UINT32_MAX) {
        return false;
    }

    info->base_expr = base_expr;
    info->element_type = current_type;
    info->offset = offset;
    info->dim_count = dims_count;
    return true;
}

// Returns true if the given const declaration node is nested inside a class
// definition (represented as a RECORD_TYPE within a TYPE_DECL).
static bool constIsClassMember(AST* node) {
    AST* p = node ? node->parent : NULL;
    while (p) {
        if (p->type == AST_RECORD_TYPE && p->parent && p->parent->type == AST_TYPE_DECL) {
            return true;
        }
        p = p->parent;
    }
    return false;
}

/* The record type a field read's base has. Beyond getRecordTypeFromExpr
 * (shared with method-call resolution, which must not change): a call is
 * typed by its function's declared result (`Current(State).Kind`), and a
 * field the front end left unannotated by its declaration in the base's
 * record (`Result.Inner.Tag`, `F(x).Inner.Tag`). */
static AST* recordTypeForFieldBase(AST* base) {
    if (!base || astNoRoomFor(base)) return NULL;
    AST* t = getRecordTypeFromExpr(base);
    if (t) return t;
    if (base->type == AST_PROCEDURE_CALL) {
        AST* result = resolveTypeAlias(argumentDeclaredType(base));
        /* Rea's objects are pointers; make().x reads a field of what the function made. */
        if (result && result->type == AST_POINTER_TYPE && !frontendIsPascal()) result = resolveTypeAlias(result->right);
        return result;
    }
    if (base->type != AST_FIELD_ACCESS || !base->left || !base->token || !base->token->value) {
        return NULL;
    }
    AST* baseRec = resolveRecordAST(recordTypeForFieldBase(base->left));
    if (!baseRec || baseRec->type != AST_RECORD_TYPE) return NULL;
    for (int i = 0; i < baseRec->child_count; i++) {
        AST* f = baseRec->children[i];
        if (!f || f->type != AST_VAR_DECL) continue;
        for (int j = 0; j < f->child_count; j++) {
            AST* v = f->children[j];
            if (v && v->token && v->token->value &&
                strcasecmp(v->token->value, base->token->value) == 0) {
                AST* ft = f->right ? resolveTypeAlias(f->right) : NULL;
                if (ft && ft->type == AST_POINTER_TYPE) ft = resolveTypeAlias(ft->right);
                return ft;
            }
        }
    }
    return NULL;
}

/* A field base with no address: a call returning a record (`F(x).Kind`), or
 * a field of one (`F(x).Inner.Kind`). */
static bool fieldBaseIsValueOnly(AST* base) {
    /* F(x).a, F(x).arr[i].b: fields and elements of a function's record
     * result, which has no address. */
    while (base && (base->type == AST_FIELD_ACCESS ||
                    (base->type == AST_ARRAY_ACCESS && base->left &&
                     !isPascalStringType(base->left->var_type) &&
                     base->left->var_type != TYPE_POINTER))) {
        if (base->type == AST_FIELD_ACCESS && base->left && base->left->var_type == TYPE_POINTER) {
            return false;
        }
        base = base->left;
    }
    if (!base || base->type != AST_PROCEDURE_CALL) return false;
    AST* rt = resolveTypeAlias(base->type_def ? base->type_def : argumentDeclaredType(base));
    return rt && rt->type == AST_RECORD_TYPE;
}

static bool pushFieldBaseAndResolveOffset(AST* node, BytecodeChunk* chunk, int line, int* outFieldOffset, AST** outRecordType) {
    if (!node || node->type != AST_FIELD_ACCESS) {
        fprintf(stderr, "%s: Compiler error: Invalid field access expression.\n", pscalLineName(line));
        compiler_had_error = true;
        return false;
    }

    AST* base = node->left;
    if (!base) {
        fprintf(stderr, "%s: Compiler error: Field access missing base expression.\n", pscalLineName(line));
        compiler_had_error = true;
        return false;
    }

    /* What is wrong with the base is reported there, and not again for every field read from it. */
    bool had_error = compiler_had_error;
    compiler_had_error = false;
    if (base->var_type == TYPE_POINTER || fieldBaseIsValueOnly(base)) {
        /* A function's record result has no address: push the value itself;
         * LOAD_FIELD_VALUE takes a record value as well as a pointer. */
        compileRValue(base, chunk, getLine(base));
    } else {
        compileLValue(base, chunk, getLine(base));
    }
    if (compiler_had_error) return false;
    compiler_had_error = had_error;

    AST* recType = recordTypeForFieldBase(base);
    if ((!recType || recType->type != AST_RECORD_TYPE) &&
        base->type == AST_VARIABLE && base->token && base->token->value &&
        (strcasecmp(base->token->value, "myself") == 0 ||
         strcasecmp(base->token->value, "my") == 0)) {
        if (!recType && current_class_record_type && current_class_record_type->type == AST_RECORD_TYPE) {
            recType = current_class_record_type;
        }
        if ((!recType || recType->type != AST_RECORD_TYPE) &&
            current_function_compiler && current_function_compiler->function_symbol &&
            current_function_compiler->function_symbol->name) {
            const char* fname = current_function_compiler->function_symbol->name;
            const char* dot = strchr(fname, '.');
            if (dot) {
                size_t len = (size_t)(dot - fname);
                char cls[MAX_SYMBOL_LENGTH];
                if (len >= sizeof(cls)) len = sizeof(cls) - 1;
                memcpy(cls, fname, len);
                cls[len] = '\0';
                for (size_t i = 0; i < len; i++) cls[i] = (char)tolower(cls[i]);
                recType = lookupType(cls);
                recType = resolveTypeAlias(recType);
                if (recType && recType->type == AST_TYPE_DECL && recType->left) {
                    recType = recType->left;
                }
            }
        }
        if (!recType || recType->type != AST_RECORD_TYPE) {
            recType = findRecordTypeByFieldName(node->token ? node->token->value : NULL);
        }
    }

    int fieldOffset = getRecordFieldOffset(recType, node->token ? node->token->value : NULL);
    if (fieldOffset < 0 && recType && base->type == AST_VARIABLE &&
        base->token && base->token->value &&
        (strcasecmp(base->token->value, "myself") == 0 ||
         strcasecmp(base->token->value, "my") == 0)) {
        int offset = 0;
        if (recType->extra && recType->extra->token && recType->extra->token->value) {
            AST* parent = lookupType(recType->extra->token->value);
            offset = getRecordFieldCount(parent);
        }
        for (int i = 0; fieldOffset < 0 && recType && i < recType->child_count; i++) {
            AST* decl = recType->children[i];
            if (!decl) continue;
            if (decl->type == AST_VAR_DECL) {
                for (int j = 0; j < decl->child_count; j++) {
                    AST* var = decl->children[j];
                    if (var && var->token && node->token && node->token->value &&
                        strcasecmp(var->token->value, node->token->value) == 0) {
                        fieldOffset = offset;
                        break;
                    }
                    offset++;
                }
            } else if (decl->token) {
                if (node->token && node->token->value &&
                    strcasecmp(decl->token->value, node->token->value) == 0) {
                    fieldOffset = offset;
                    break;
                }
                offset++;
            }
        }
    }

    if (fieldOffset >= 0) fieldOffset += slotsBeforeFields(recType);

    if (fieldOffset < 0) {
        fprintf(stderr, "%s: Compiler error: Unknown field '%s'.\n", pscalLineName(line),
                pscalPlainName(node->token ? node->token->value : "<null>"));
        compiler_had_error = true;
        return false;
    }

    if (outFieldOffset) *outFieldOffset = fieldOffset;
    if (outRecordType) *outRecordType = recType;
    return true;
}

static void compileLValue(AST* node, BytecodeChunk* chunk, int current_line_approx) {
    if (!node) return;
    int line = getLine(node);
    if (line <= 0) line = current_line_approx;
    if (pscalStackLow()) {
        reportNestedTooDeeply(line);
        return;
    }

    switch(node->type) {
        case AST_VARIABLE: {
            // This case remains the same as before...
            if (!node->token || !node->token->value) { /* error */ return; }
            const char* varName = node->token->value;
            int local_slot = -1;
            bool is_ref = false;

            if (current_function_compiler) {
                if (isCurrentFunctionResultIdentifier(current_function_compiler, varName)) {
                    local_slot = resolveFunctionResultLocal(current_function_compiler);
                } else {
                    local_slot = resolveLocal(current_function_compiler, varName);
                }

                if (local_slot != -1) {
                    is_ref = current_function_compiler->locals[local_slot].is_ref;
                }
                // Robust fallback: if the variable is declared somewhere in the current
                // function's body but wasn't added to the locals table yet (e.g., due to
                // interleaved declarations/statements or frontend nuances), discover it
                // and register it now so we address it as a local rather than a global.
                if (compiler_dynamic_locals && local_slot == -1 && current_function_compiler->function_symbol &&
                    current_function_compiler->function_symbol->type_def) {
                    AST* func_decl = current_function_compiler->function_symbol->type_def;
                    AST* decl_in_scope = findDeclarationInScope(varName, func_decl, node);
                    if (decl_in_scope && astNodeIsDescendant(func_decl, decl_in_scope)) {
                        addLocal(current_function_compiler, varName, line, false);
                        local_slot = current_function_compiler->local_count - 1;
                        is_ref = false;
                    }
                }
            }

            bool treat_as_local = (local_slot != -1);
            if (treat_as_local && current_function_compiler) {
                int param_count = 0;
                if (current_function_compiler->function_symbol) {
                    param_count = current_function_compiler->function_symbol->arity;
                }
                bool is_param = (local_slot < param_count);
                if (!is_param) {
                    Symbol* local_sym = lookupLocalSymbol(varName);
                    if (local_sym && !local_sym->is_local_var) {
                        treat_as_local = false;
                    }
                }
            }

            if (treat_as_local) {
                // For by-ref locals, the slot holds an address already.
                if (is_ref) {
                    noteLocalSlotUse(current_function_compiler, local_slot);
                    emitLocalOp(chunk, GET_LOCAL, local_slot, line);
                } else {
                    noteLocalSlotUse(current_function_compiler, local_slot);
                    emitLocalOp(chunk, GET_LOCAL_ADDRESS, local_slot, line);
                }
            } else {
                int upvalue_slot = -1;
                if (current_function_compiler) {
                    upvalue_slot = resolveUpvalue(current_function_compiler, varName);
                }
                if (upvalue_slot != -1) {
                    // A by-ref upvalue (a captured VAR parameter) holds the
                    // referent's address in its cell, mirroring a by-ref local.
                    // Load that address with GET_UPVALUE instead of taking the
                    // address of the cell (GET_UPVALUE_ADDRESS); otherwise the
                    // referent is reached through one indirection too many — e.g.
                    // element access then sees a pointer rather than the array.
                    if (current_function_compiler &&
                        current_function_compiler->upvalues[upvalue_slot].source_is_ref) {
                        writeBytecodeChunk(chunk, GET_UPVALUE, line);
                    } else {
                        writeBytecodeChunk(chunk, GET_UPVALUE_ADDRESS, line);
                    }
                    writeBytecodeChunk(chunk, (uint8_t)upvalue_slot, line);
                } else if (frontendIsPascal() && emitImplicitMyselfFieldAddress(chunk, line, varName)) {
                    /* A bare field name inside a method is the receiver's
                     * field, as when it is read (the field wins over a
                     * global of the same name). */
                } else {
                    const char* slotName = topLevelBlockSlotName(varName, node);
                    if (!globalVariableExists(slotName) && !lookupGlobalSymbol(slotName)) {
                        fprintf(stderr, "%s: Undefined variable '%s'.\n", pscalLineName(line), pscalPlainName(varName));
                        if (compiler_debug && current_function_compiler && current_function_compiler->name) {
                            DBG_PRINTF("[dbg] in function '%s', locals=", current_function_compiler->name);
                            for (int li = 0; li < current_function_compiler->local_count; li++) {
                                const char* lname = current_function_compiler->locals[li].name;
                                if (!lname) continue;
                                fprintf(stderr, "%s%s", li==0?"":" ,", pscalPlainName(lname));
                            }
                            fprintf(stderr, "\n");
                        }
                        compiler_had_error = true;
                        break;
                    }
                    int nameIndex = addStringConstant(chunk, slotName);
                    emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS,
                                       nameIndex, line);
                }
            }
            break;
        }
        case AST_FIELD_ACCESS: {
            char qualified_name[MAX_SYMBOL_LENGTH * 2 + 2];
            Symbol* resolved_symbol = NULL;
            if (resolveUnitQualifiedGlobal(node, qualified_name, sizeof(qualified_name), &resolved_symbol)) {
                if (resolved_symbol && resolved_symbol->is_const) {
                    fprintf(stderr, "%s: Compiler error: Cannot assign to constant '%s'.\n", pscalLineName(line), pscalPlainName(qualified_name));
                    compiler_had_error = true;
                    break;
                }

                int nameIndex = addStringConstant(chunk, qualified_name);
                emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS,
                                   nameIndex, line);
                break;
            }

            if (!node->left && node->token && node->token->value) {
                Value* const_ptr = findCompilerConstant(node->token->value);
                if (const_ptr) {
                    fprintf(stderr,
                            "%s: Compiler error: Cannot take address of constant field '%s'.\n",
                            pscalLineName(line), pscalPlainName(node->token->value));
                    compiler_had_error = true;
                    break;
                }
            }

            int fieldOffset = -1;
            AST* fieldRecordType = NULL;
            if (!pushFieldBaseAndResolveOffset(node, chunk, line, &fieldOffset, &fieldRecordType)) {
                break;
            }

            if (fieldRecordType && recordUsesExplicitFieldSlots(fieldRecordType) &&
                node->token && node->token->value) {
                int nameIndex = addStringConstant(chunk, node->token->value);
                emitGlobalNameIdx(chunk, GET_FIELD_ADDRESS, GET_FIELD_ADDRESS16, nameIndex, line);
            } else {
                if (fieldOffset <= 0xFF) {
                    writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                    writeBytecodeChunk(chunk, (uint8_t)fieldOffset, line);
                } else {
                    writeBytecodeChunk(chunk, GET_FIELD_OFFSET16, line);
                    emitShort(chunk, (uint16_t)fieldOffset, line);
                }
            }
            break;
        }
        case AST_ARRAY_ACCESS: {
            AST* nested_access = buildNestedArrayAccessChain(node);
            if (nested_access) {
                compileLValue(nested_access, chunk, line);
                freeAST(nested_access);
                break;
            }

            // Check if the base is a string for special handling
            if (node->left && node->left->var_type == TYPE_STRING) {
                // This is an L-Value access for assignment, like s[i] := 'c'.
                // We need the address of the string variable, then the index.
                compileLValue(node->left, chunk, getLine(node->left));      // Push address of the string variable
                compileRValue(node->children[0], chunk, getLine(node->children[0])); // Push the index value
                pascalEmitAnsiIndexCheck(node, chunk, line);
                writeBytecodeChunk(chunk, GET_CHAR_ADDRESS, line); // CORRECT: Pops both, pushes address of the character
                break; // We are done with this case
            } else {
                ConstArrayAccessInfo const_info;
                if (computeConstantArrayAccess(node, &const_info)) {
                    compileLValue(const_info.base_expr, chunk, getLine(const_info.base_expr));
                    writeBytecodeChunk(chunk, GET_ELEMENT_ADDRESS_CONST, line);
                    emitInt32(chunk, (uint32_t)const_info.offset, line);
                    break;
                }
                // Standard array access: push the array base address first, followed by
                // each index expression in declaration order. GET_ELEMENT_ADDRESS expects
                // to pop the base first, then each index in order.

                // Push indices first
                for (int i = 0; i < node->child_count; i++) {
                    pascalCheckIndex(node->children[i], line);
                    compileRValue(node->children[i], chunk, getLine(node->children[i]));
                }
                // Push address of the array variable (Value*) last so base is on top.
                compileLValue(node->left, chunk, getLine(node->left));

                // Now, get the address of the specific element.
                writeBytecodeChunk(chunk, GET_ELEMENT_ADDRESS, line);
                writeBytecodeChunk(chunk, (uint8_t)node->child_count, line);
            }
            break;
        }
        case AST_NEW: {
            if (!node || !node->token || !node->token->value) { break; }
            global_init_new_depth++;
            const char* className = node->token->value;
            char lowerClassName[MAX_SYMBOL_LENGTH];
            strncpy(lowerClassName, className, sizeof(lowerClassName) - 1);
            lowerClassName[sizeof(lowerClassName) - 1] = '\0';
            toLowerString(lowerClassName);
            AST* classType = lookupType(lowerClassName);

            bool hasVTable = recordTypeHasVTable(classType);
            int fieldCount = getRecordFieldCount(classType) + slotsBeforeFields(classType);
            bool defer_vtable = compiling_global_var_init && global_init_new_depth == 1;

            if (fieldCount <= 0xFF) {
                writeBytecodeChunk(chunk, ALLOC_OBJECT, line);
                writeBytecodeChunk(chunk, (uint8_t)fieldCount, line);
            } else {
                writeBytecodeChunk(chunk, ALLOC_OBJECT16, line);
                emitShort(chunk, (uint16_t)fieldCount, line);
            }

            if (hasVTable) {
                if (defer_vtable) {
                    // Constructors executed during global initialisation may immediately
                    // invoke virtual methods (for example, via `myself.setupLighting()`),
                    // so make sure the vtable pointer is installed right away even when
                    // we plan to refresh it later once all vtables have been emitted.
                }
                // Initialise hidden __vtable field (offset 0)
                writeBytecodeChunk(chunk, DUP, line);
                writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                writeBytecodeChunk(chunk, (uint8_t)0, line);
                char vtName[512];
                snprintf(vtName, sizeof(vtName), "%s_vtable", lowerClassName);
                int vtNameIdx = addStringConstant(chunk, vtName);
                emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS, vtNameIdx, line);
                writeBytecodeChunk(chunk, SET_INDIRECT, line);
            }

            emitDefaultFieldInitializers(classType, chunk, line);
            emitArrayFieldInitializers(classType, chunk, line);

            emitConstructorCall(node, lowerClassName, chunk, line);
            // Record-literal initializer (`new T { field: value, ... }`): set the
            // named fields on the constructed object, which is left on the stack.
            emitNewFieldInitializers(node, classType, chunk, line);
            global_init_new_depth--;
            break;
        }
        case AST_DEREFERENCE: {
            // The L-Value of p^ is the address stored inside p.
            // So we just need the R-Value of p.
            compileRValue(node->left, chunk, getLine(node->left));
            break;
        }
        case AST_ADDR_OF: {
            // `&x` (clike) / `@x` (pascal) in a VAR-parameter slot: the
            // reference to bind is the operand's address, which is exactly
            // the operand's own L-Value (matching this node's R-Value case).
            if (!node->left) {
                fprintf(stderr, "%s: Compiler error: '&' requires an addressable operand.\n", pscalLineName(line));
                compiler_had_error = true;
                break;
            }
            compileLValue(node->left, chunk, getLine(node->left));
            break;
        }
        default:
            /* A record a call gives back, as a method's receiver
             * (`Mk(5).Total`, `s.Add(2).Add(3)`): the method takes the
             * receiver's address, so the value is held in a scratch local
             * (or, in the main program, a hidden global) and that address
             * is used. */
            if (node->type == AST_PROCEDURE_CALL && node->var_type == TYPE_RECORD) {
                if (current_function_compiler) {
                    int slot = current_function_compiler->local_count;
                    addLocal(current_function_compiler, "__recv_tmp", line, false);
                    if (current_function_compiler->local_count > slot) {
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, RESET_LOCAL, slot, line);
                        compileRValue(node, chunk, line);
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, SET_LOCAL, slot, line);
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, GET_LOCAL_ADDRESS, slot, line);
                        break;
                    }
                } else {
                    int nameIdx = addStringConstant(chunk, "__recv_tmp");
                    if (!compiler_defined_recv_tmp_global) {
                        fprintf(stderr, "%s: Compiler error: internal: no receiver temporary in this scope.\n", pscalLineName(line));
                        compiler_had_error = true;
                        break;
                    }
                    compileRValue(node, chunk, line);
                    emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, nameIdx, line);
                    emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS, nameIdx, line);
                    break;
                }
            }
            fprintf(stderr, "%s: Compiler error: Invalid expression cannot be used as a variable reference (L-Value).\n",
                    pscalLineName(line));
            compiler_had_error = true;
            break;
    }
}

static bool emitDirectStoreForVariable(AST* lvalue, BytecodeChunk* chunk, int line) {
    if (!lvalue || lvalue->type != AST_VARIABLE || !lvalue->token || !lvalue->token->value) {
        return false;
    }

    VarType target_type = lvalue->var_type;
    if (target_type == TYPE_UNKNOWN) {
        Symbol* sym = lookupGlobalSymbol(lvalue->token->value);
        if (sym) {
            target_type = sym->type;
        }
    }

    bool type_is_safe = false;
    if (target_type != TYPE_UNKNOWN) {
        if (isRealType(target_type)) {
            type_is_safe = true;
        } else if (target_type == TYPE_BOOLEAN || target_type == TYPE_RECORD) {
            type_is_safe = true;
        }
    }

    if (!type_is_safe) {
        return false;
    }

    if (line <= 0) {
        line = getLine(lvalue);
    }
    if (line <= 0) {
        line = 0;
    }

    const char* varName = lvalue->token->value;

    if (current_function_compiler) {
        int local_slot = -1;
        if (isCurrentFunctionResultIdentifier(current_function_compiler, varName)) {
            local_slot = resolveFunctionResultLocal(current_function_compiler);
        } else {
            local_slot = resolveLocal(current_function_compiler, varName);
        }

        if (local_slot != -1) {
            if (current_function_compiler->locals[local_slot].is_ref) {
                return false;
            }
            noteLocalSlotUse(current_function_compiler, local_slot);
            emitLocalOp(chunk, SET_LOCAL, local_slot, line);
            return true;
        }

        int upvalue_slot = resolveUpvalue(current_function_compiler, varName);
        if (upvalue_slot != -1) {
            if (current_function_compiler->upvalues[upvalue_slot].source_is_ref) {
                return false;
            }
            writeBytecodeChunk(chunk, SET_UPVALUE, line);
            writeBytecodeChunk(chunk, (uint8_t)upvalue_slot, line);
            return true;
        }
    }

    const char* slotName = topLevelBlockSlotName(varName, lvalue);
    if (!globalVariableExists(slotName) && !lookupGlobalSymbol(slotName)) {
        return false;
    }

    int nameIdx = addStringConstant(chunk, slotName);
    emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, nameIdx, line);
    return true;
}

static bool readConstantInt(BytecodeChunk* chunk, int index, long long* out_value) {
    if (!chunk || index < 0 || index >= chunk->constants_count) {
        return false;
    }

    Value const_val = chunk->constants[index];
    if (!IS_INTLIKE(const_val)) {
        return false;
    }

    if (out_value) {
        *out_value = AS_INTEGER(const_val);
    }
    return true;
}

/* The routines have their places: gives the constants for their addresses, those of the units and modules compiled
 * before included, their values. `offset_map` tells where the code that was taken out has moved the rest to, or is
 * NULL when none was. */
static void settleAddressConstants(BytecodeChunk* chunk, const int* offset_map, int original_count) {
    for (int i = 0; i < address_constant_count; ++i) {
        int const_index = address_constant_entries[i].constant_index;
        if (const_index < 0 || const_index >= chunk->constants_count) continue;
        int mapped = -1;
        Symbol* target = resolveSymbolAlias(address_constant_entries[i].symbol_ref);
        const char* symbol_name = address_constant_entries[i].symbol_name;
        if ((!target || !target->is_defined || target->bytecode_address < 0) &&
            symbol_name && procedure_table) {
            target = hashTableLookup(procedure_table, symbol_name);
            target = resolveSymbolAlias(target);
        }
        if (target) {
            target = resolveSymbolAlias(target);
        }
        if (target && target->is_defined && target->bytecode_address >= 0) {
            mapped = target->bytecode_address;
        }
        if (mapped < 0 && symbol_name && procedure_table) {
            target = hashTableLookup(procedure_table, symbol_name);
            target = resolveSymbolAlias(target);
            if (target && target->is_defined && target->bytecode_address >= 0) {
                mapped = target->bytecode_address;
            }
        }
        if (mapped < 0) {
            int old_address = address_constant_entries[i].original_address;
            if (old_address < 0) old_address = 0;
            if (old_address > original_count) old_address = original_count;
            mapped = offset_map ? offset_map[old_address] : old_address;
            if (mapped < 0) mapped = offset_map[original_count];
        }
        int element_index = address_constant_entries[i].element_index;
        if (element_index >= 0) {
            Value* array_const = &chunk->constants[const_index];
            if (VALUE_TYPE(*array_const) == TYPE_ARRAY && AS_ARRAY(*array_const)) {
                int total = calculateArrayTotalSize(array_const);
                if (element_index >= 0 && element_index < total) {
                    Value* elem = &AS_ARRAY(*array_const)[element_index];
                    SET_VALUE_TYPE(elem, TYPE_INT32);
                    SET_INT_VALUE(elem, mapped);
                }
            }
        } else {
            chunk->constants[const_index] = makeInt(mapped);
        }
    }
    resetAddressConstantTracking();
}

typedef struct {
    HashTable** tables;
    int count, capacity;
} MovedTables;

/* Gives the routines of a table, and those inside them, the places their code has moved to. Two entries may lead to
 * the same inner table, which is moved once. */
static void moveRoutines(HashTable* table, const int* offset_map, int original_count, MovedTables* moved) {
    if (!table) return;
    for (int i = 0; i < moved->count; i++) {
        if (moved->tables[i] == table) return;
    }
    if (moved->count == moved->capacity) {
        const int capacity = moved->capacity ? moved->capacity * 2 : 32;
        HashTable** more = realloc(moved->tables, (size_t)capacity * sizeof(*more));
        if (!more) return;
        moved->tables = more;
        moved->capacity = capacity;
    }
    moved->tables[moved->count++] = table;
    for (int bucket = 0; bucket < HASHTABLE_SIZE; ++bucket) {
        for (Symbol* sym = table->buckets[bucket]; sym; sym = sym->next) {
            if (sym->type_def && sym->type_def->symbol_table &&
                (sym->type_def->type == AST_FUNCTION_DECL || sym->type_def->type == AST_PROCEDURE_DECL)) {
                moveRoutines((HashTable*)sym->type_def->symbol_table, offset_map, original_count, moved);
            }
            if (resolveSymbolAlias(sym) != sym || !sym->is_defined) continue;
            const int old_address = sym->bytecode_address;
            if (old_address < 0 || old_address > original_count) continue;
            sym->bytecode_address = offset_map[old_address] < 0 ? offset_map[original_count] : offset_map[old_address];
        }
    }
}

static void applyPeepholeOptimizations(BytecodeChunk* chunk) {
    if (!chunk || chunk->count <= 0 || !chunk->code) {
        return;
    }
    const int original_count = chunk->count;
    uint8_t* original_code = chunk->code;
    int* original_lines = chunk->lines;

    typedef struct {
        int original_target;
        int new_offset;
    } JumpFixup;

    typedef struct {
        int operand_offset;
        int original_address;
    } AbsoluteFixup;

    uint8_t* optimized_code = (uint8_t*)malloc((size_t)original_count);
    int* optimized_lines = (int*)malloc((size_t)original_count * sizeof(int));
    int* offset_map = (int*)malloc((size_t)(original_count + 1) * sizeof(int));
    bool* original_instruction_starts = NULL;
    JumpFixup* jump_fixes = NULL;
    int jump_count = 0;
    int jump_capacity = 0;
    AbsoluteFixup* absolute_fixes = NULL;
    int absolute_count = 0;
    int absolute_capacity = 0;
    bool abort_optimizations = true;

    if (!optimized_code || !optimized_lines || !offset_map) {
        goto cleanup;
    }

    original_instruction_starts = (bool*)calloc((size_t)(original_count + 1), sizeof(bool));
    if (!original_instruction_starts) {
        goto cleanup;
    }

    for (int i = 0; i <= original_count; ++i) {
        offset_map[i] = -1;
    }

    bool instruction_map_error = false;
    int scan_offset = 0;
    while (scan_offset < original_count) {
        original_instruction_starts[scan_offset] = true;
        int instr_len = getInstructionLength(chunk, scan_offset);
        if (instr_len <= 0 || scan_offset + instr_len > original_count) {
            if (compiler_debug) {
                DBG_PRINTF("[dbg] Invalid instruction encountered at byte %d while preparing peephole map (len=%d).\n",
                           scan_offset,
                           instr_len);
            }
            fprintf(stderr,
                    "Compiler error: Invalid instruction layout encountered while optimizing bytecode.\n");
            compiler_had_error = true;
#ifndef NDEBUG
            assert(!"invalid instruction layout before peephole optimization");
#endif
            instruction_map_error = true;
            break;
        }
        scan_offset += instr_len;
    }
    original_instruction_starts[original_count] = true;

    if (instruction_map_error) {
        goto cleanup;
    }

    int read_index = 0;
    int write_index = 0;
    bool changed = false;

    while (read_index < original_count) {
        uint8_t opcode = original_code[read_index];

        if (opcode == CONSTANT || opcode == CONSTANT16) {
            int constant_length = (opcode == CONSTANT) ? 2 : 3;
            int constant_index = -1;
            if (opcode == CONSTANT) {
                if (read_index + 1 < original_count) {
                    constant_index = original_code[read_index + 1];
                }
            } else {
                if (read_index + 2 < original_count) {
                    constant_index = (original_code[read_index + 1] << 8) |
                                     original_code[read_index + 2];
                }
            }

            int call_offset = read_index + constant_length;
            if (constant_index >= 0 && call_offset + 3 < original_count &&
                original_code[call_offset] == CALL_BUILTIN) {
                int builtin_name_idx = (original_code[call_offset + 1] << 8) |
                                        original_code[call_offset + 2];
                uint8_t arg_count = original_code[call_offset + 3];
                if (arg_count == 1 &&
                    builtin_name_idx >= 0 &&
                    builtin_name_idx < chunk->constants_count &&
                    constant_index < chunk->constants_count) {
                    Value* builtin_name_val = &chunk->constants[builtin_name_idx];
                    if (VALUE_TYPE(*builtin_name_val) == TYPE_STRING &&
                        AS_STRING(*builtin_name_val) &&
                        strcasecmp(AS_STRING(*builtin_name_val), "byte") == 0) {
                        Value const_val = chunk->constants[constant_index];
                        if (isIntlikeType(const_val.type) &&
                            VALUE_TYPE(const_val) != TYPE_BOOLEAN &&
                            VALUE_TYPE(const_val) != TYPE_CHAR) {
                            long long iv = AS_INTEGER(const_val);
                            if (iv >= 0 && iv <= 255) {
                                int replacement_start = write_index;
                                for (int i = 0; i < constant_length &&
                                                (read_index + i) < original_count; ++i) {
                                    optimized_code[write_index] = original_code[read_index + i];
                                    optimized_lines[write_index] = original_lines
                                        ? original_lines[read_index + i] : 0;
                                    offset_map[read_index + i] = write_index;
                                    write_index++;
                                }
                                for (int i = 0; i < 4; ++i) {
                                    offset_map[call_offset + i] = (write_index > 0)
                                        ? (write_index - 1)
                                        : replacement_start;
                                }
                                read_index += constant_length + 4;
                                changed = true;
                                continue;
                            }
                        }
                    }
                }
            }
        }

        if (opcode == GET_LOCAL) {
            if (read_index + 6 < original_count) {
                uint8_t slot = original_code[read_index + 1];
                int const_offset = read_index + 2;
                uint8_t const_opcode = original_code[const_offset];
                int constant_length = 0;
                int constant_index = -1;

                if (const_opcode == CONSTANT) {
                    if (const_offset + 1 < original_count) {
                        constant_index = original_code[const_offset + 1];
                        constant_length = 2;
                    }
                } else if (const_opcode == CONSTANT16) {
                    if (const_offset + 2 < original_count) {
                        constant_index = (original_code[const_offset + 1] << 8) |
                                         original_code[const_offset + 2];
                        constant_length = 3;
                    }
                }

                if (constant_length > 0) {
                    int arithmetic_offset = const_offset + constant_length;
                    if (arithmetic_offset < original_count) {
                        uint8_t arithmetic_opcode = original_code[arithmetic_offset];
                        if (arithmetic_opcode == ADD || arithmetic_opcode == SUBTRACT) {

                            long long constant_value = 0;
                            if (readConstantInt(chunk, constant_index, &constant_value)) {
                                uint8_t replacement = 0;
                                if (arithmetic_opcode == ADD) {
                                    if (constant_value == 1) replacement = INC_LOCAL;
                                    else if (constant_value == -1) replacement = DEC_LOCAL;
                                } else {
                                    if (constant_value == 1) replacement = DEC_LOCAL;
                                    else if (constant_value == -1) replacement = INC_LOCAL;
                                }

                                int store_offset = arithmetic_offset + 1;
                                if (replacement != 0 && store_offset < original_count) {
                                    bool handled = false;
                                    if (original_code[store_offset] == SET_LOCAL &&
                                        store_offset + 1 < original_count &&
                                        original_code[store_offset + 1] == slot) {
                                        int sequence_length = 2 + constant_length + 1 + 2;
                                        int replacement_start = write_index;
                                        optimized_code[write_index] = replacement;
                                        optimized_lines[write_index++] = original_lines
                                            ? original_lines[read_index] : 0;
                                        optimized_code[write_index] = slot;
                                        optimized_lines[write_index++] = original_lines
                                            ? original_lines[read_index] : 0;
                                        for (int i = 0; i < sequence_length &&
                                                (read_index + i) < original_count; ++i) {
                                            offset_map[read_index + i] = replacement_start;
                                        }
                                        read_index += sequence_length;
                                        changed = true;
                                        handled = true;
                                    } else if (original_code[store_offset] == GET_LOCAL_ADDRESS &&
                                               store_offset + 3 < original_count &&
                                               original_code[store_offset + 1] == slot &&
                                               original_code[store_offset + 2] == SWAP &&
                                               original_code[store_offset + 3] == SET_INDIRECT) {
                                        int sequence_length = 2 + constant_length + 1 + 4;
                                        int replacement_start = write_index;
                                        optimized_code[write_index] = replacement;
                                        optimized_lines[write_index++] = original_lines
                                            ? original_lines[read_index] : 0;
                                        optimized_code[write_index] = slot;
                                        optimized_lines[write_index++] = original_lines
                                            ? original_lines[read_index] : 0;
                                        for (int i = 0; i < sequence_length &&
                                                (read_index + i) < original_count; ++i) {
                                            offset_map[read_index + i] = replacement_start;
                                        }
                                        read_index += sequence_length;
                                        changed = true;
                                        handled = true;
                                    }

                                    if (handled) {
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        int instruction_length = getInstructionLength(chunk, read_index);
        if (instruction_length <= 0) instruction_length = 1;

        if ((opcode == JUMP || opcode == JUMP_IF_FALSE) && read_index + 4 < original_count) {
            if (jump_count >= jump_capacity) {
                int new_capacity = jump_capacity < 8 ? 8 : jump_capacity * 2;
                JumpFixup* resized = (JumpFixup*)realloc(jump_fixes, (size_t)new_capacity * sizeof(JumpFixup));
                if (!resized) {
                    goto cleanup;
                }
                jump_fixes = resized;
                jump_capacity = new_capacity;
            }
            int32_t operand = (int32_t)(((uint32_t)original_code[read_index + 1] << 24) |
                                         ((uint32_t)original_code[read_index + 2] << 16) |
                                         ((uint32_t)original_code[read_index + 3] << 8) |
                                         (uint32_t)original_code[read_index + 4]);
            jump_fixes[jump_count].original_target = read_index + 5 + operand;
            jump_fixes[jump_count].new_offset = write_index;
            jump_count++;
        } else if (opcode == THREAD_CREATE && read_index + 4 < original_count) {
            if (absolute_count >= absolute_capacity) {
                int new_capacity = absolute_capacity < 8 ? 8 : absolute_capacity * 2;
                AbsoluteFixup* resized = (AbsoluteFixup*)realloc(absolute_fixes, (size_t)new_capacity * sizeof(AbsoluteFixup));
                if (!resized) {
                    goto cleanup;
                }
                absolute_fixes = resized;
                absolute_capacity = new_capacity;
            }
            uint32_t original_address = ((uint32_t)original_code[read_index + 1] << 24) |
                                         ((uint32_t)original_code[read_index + 2] << 16) |
                                         ((uint32_t)original_code[read_index + 3] << 8) |
                                         (uint32_t)original_code[read_index + 4];
            absolute_fixes[absolute_count].operand_offset = write_index + 1;
            absolute_fixes[absolute_count].original_address = (int)original_address;
            absolute_count++;
        }

        for (int i = 0; i < instruction_length && (read_index + i) < original_count; i++) {
            optimized_code[write_index] = original_code[read_index + i];
            optimized_lines[write_index] = original_lines ? original_lines[read_index + i] : 0;
            offset_map[read_index + i] = write_index;
            write_index++;
        }
        read_index += instruction_length;
    }

    offset_map[original_count] = write_index;

    if (!changed) {
        goto cleanup;
    }

    for (int i = 0; i < jump_count; ++i) {
        int original_target = jump_fixes[i].original_target;
        bool target_is_end = (original_target == original_count);
        bool target_within = (original_target >= 0 && original_target < original_count);
        bool target_marked = target_within ? original_instruction_starts[original_target] : false;

        if (!target_is_end && (!target_within || !target_marked)) {
            if (compiler_debug) {
                DBG_PRINTF("[dbg] Peephole optimizer encountered invalid jump target %d at new offset %d.\n",
                           original_target,
                           jump_fixes[i].new_offset);
            }
            fprintf(stderr,
                    "Compiler error: Peephole optimizer encountered invalid jump target %d.\n",
                    original_target);
            compiler_had_error = true;
#ifndef NDEBUG
            assert(!"peephole optimizer encountered invalid jump target");
#endif
            continue;
        }

        int target_index = target_is_end ? original_count : original_target;
        int new_target = offset_map[target_index];
        if (new_target < 0) {
            if (compiler_debug) {
                DBG_PRINTF("[dbg] Peephole optimizer could not map jump target %d (new offset %d).\n",
                           original_target,
                           jump_fixes[i].new_offset);
            }
            fprintf(stderr,
                    "Compiler error: Peephole optimizer could not map jump target %d.\n",
                    original_target);
            compiler_had_error = true;
#ifndef NDEBUG
            assert(!"peephole optimizer missing mapping for jump target");
#endif
            continue;
        }

        int new_offset = jump_fixes[i].new_offset;
        int new_delta = new_target - (new_offset + 5);
        optimized_code[new_offset + 1] = (uint8_t)((new_delta >> 24) & 0xFF);
        optimized_code[new_offset + 2] = (uint8_t)((new_delta >> 16) & 0xFF);
        optimized_code[new_offset + 3] = (uint8_t)((new_delta >> 8) & 0xFF);
        optimized_code[new_offset + 4] = (uint8_t)(new_delta & 0xFF);
    }

    for (int i = 0; i < absolute_count; ++i) {
        int original_address = absolute_fixes[i].original_address;
        if (original_address < 0) original_address = 0;
        if (original_address > original_count) original_address = original_count;
        int new_address = offset_map[original_address];
        if (new_address < 0) new_address = offset_map[original_count];
        optimized_code[absolute_fixes[i].operand_offset] = (uint8_t)((new_address >> 24) & 0xFF);
        optimized_code[absolute_fixes[i].operand_offset + 1] = (uint8_t)((new_address >> 16) & 0xFF);
        optimized_code[absolute_fixes[i].operand_offset + 2] = (uint8_t)((new_address >> 8) & 0xFF);
        optimized_code[absolute_fixes[i].operand_offset + 3] = (uint8_t)(new_address & 0xFF);
    }

    uint8_t* resized_code = (uint8_t*)realloc(optimized_code, (size_t)write_index);
    if (resized_code) optimized_code = resized_code;
    int* resized_lines = (int*)realloc(optimized_lines, (size_t)write_index * sizeof(int));
    if (resized_lines) optimized_lines = resized_lines;

    pscalReleaseChunkCode(chunk);
    free(chunk->lines);
    chunk->code = optimized_code;
    chunk->lines = optimized_lines;
    chunk->count = write_index;
    chunk->capacity = write_index;
    int spans = 0;
    for (int i = 0; i < chunk->file_span_count; ++i) {
        struct BytecodeFileSpan span = chunk->file_spans[i];
        while (span.start < original_count && offset_map[span.start] < 0) span.start++;
        if (span.start >= original_count) break;
        span.start = offset_map[span.start];
        if (spans > 0 && chunk->file_spans[spans - 1].start == span.start) spans--; // nothing is left of that one
        if ((spans > 0 ? chunk->file_spans[spans - 1].path : NULL) != span.path) chunk->file_spans[spans++] = span;
    }
    chunk->file_span_count = spans;

    MovedTables moved = {0};
    moveRoutines(procedure_table, offset_map, original_count, &moved);
    free(moved.tables);

    settleAddressConstants(chunk, offset_map, original_count);
    abort_optimizations = false;

cleanup:
    if (offset_map) free(offset_map);
    if (jump_fixes) free(jump_fixes);
    if (absolute_fixes) free(absolute_fixes);
    if (original_instruction_starts) free(original_instruction_starts);
    if (abort_optimizations) {
        free(optimized_code);
        free(optimized_lines);
        settleAddressConstants(chunk, NULL, original_count);
    }
}


bool compileASTToBytecode(AST* rootNode, BytecodeChunk* outputChunk) {
    if (!rootNode || !outputChunk) return false;
    compiler_reported_nesting = false;
    if (reportTooDeepTree()) return false;
    if (!ensureProcedureTableInitialized()) return false;
    // Type ASTs may change during a compile; record layouts cached before it
    // (core/utils.c) must not outlive it.
    pscalNoteTypeTablesChanged();
    if (!compiler_debug) {
        const char* d = getenv("REA_DEBUG");
        if (d && *d && *d != '0') compiler_debug = 1;
    }
    bool vtable_state_pushed = false;
    if (tracked_vtable_chunk != NULL) {
        vtable_state_pushed = pushVTableTrackerState(outputChunk);
    } else {
        initializeVTableTracker(outputChunk);
    }
    gCurrentProgramRoot = rootNode;
    forgetDeclaredGlobals();
    compiler_had_error = false;
    compiler_reported_constant_limit = false;
    compiler_reported_nesting = false;
    current_function_compiler = NULL;
    resetNestedCallCaptures();
    compiler_defined_myself_global = false;
    compiler_defined_recv_tmp_global = false;
    compiler_myself_global_name_idx = -1;
    postpone_global_initializers = false;
    if (deferred_global_initializers) {
        free(deferred_global_initializers);
        deferred_global_initializers = NULL;
    }
    deferred_global_initializer_count = 0;
    nameIndexFree(&deferred_global_initializer_index);
    deferred_global_initializer_capacity = 0;
    resetOrderedGlobalSlotDecls();
    resetTopLevelBlockScopes();

    ensureMyselfGlobalDefined(outputChunk, rootNode ? getLine(rootNode) : 0);
    ensureRecvTmpGlobalDefined(outputChunk, rootNode, rootNode ? getLine(rootNode) : 0);

    current_procedure_table = procedure_table;

    LabelTableState program_labels;
    initLabelTable(&program_labels);

    if (rootNode->type == AST_PROGRAM) {
        if (rootNode->right && rootNode->right->type == AST_BLOCK) {
            compileNode(rootNode->right, outputChunk, getLine(rootNode));
        } else {
            fprintf(stderr, "Compiler error: AST_PROGRAM node missing main block.\n");
            compiler_had_error = true;
        }
    } else {
        fprintf(stderr, "Compiler error: Expected AST_PROGRAM as root for compilation, got %s.\n",
                astTypeToString(rootNode->type));
        compiler_had_error = true;
    }

    finalizeLabelTable(&program_labels, "program");
    reportTooDeepTree();

    if (!compiler_had_error) {
        writeBytecodeChunk(outputChunk, HALT, rootNode ? getLine(rootNode) : 0);
        applyPeepholeOptimizations(outputChunk);

        // VM 2.0 Phase 2b (plan §5.7): deliberately NOT linked here. A chunk
        // returned by this function may still be written to the .bc cache
        // by the caller (saveBytecodeToCache()) before it is ever executed;
        // the on-disk cache format must always hold the PRE-link
        // representation (name-index operands), never the post-link one
        // (slot-index operands) -- otherwise a chunk loaded back from that
        // cache would be linked a *second* time, and the link step would
        // misinterpret already-resolved slot indices as fresh name indices
        // (harmless-looking small integers that are frequently, but not
        // always, valid-but-wrong constant-pool indices -- this exact bug
        // shipped and was caught by Tests/run_all_suites.py's Rea scope
        // suite before release). Each frontend's main.c calls
        // pscalLinkGlobalSlots() itself, once, immediately before
        // interpretBytecode() -- after saveBytecodeToCache(), and safe to
        // call unconditionally on a cache-hit chunk too, since the function
        // is idempotent (chunk->globals_linked short-circuits a second call).
    }
    if (vtable_state_pushed) {
        popVTableTrackerState();
    }
    forgetVirtualMethods();
    pscalNoteTypeTablesChanged();
    return compilerSucceeded();
}

bool compileModuleAST(AST* rootNode, BytecodeChunk* outputChunk) {
    if (!rootNode || !outputChunk) return false;
    compiler_reported_nesting = false;
    if (reportTooDeepTree()) return false;
    if (!ensureProcedureTableInitialized()) return false;
    if (!compiler_debug) {
        const char* d = getenv("REA_DEBUG");
        if (d && *d && *d != '0') compiler_debug = 1;
    }
    bool vtable_state_pushed = false;
    if (tracked_vtable_chunk != NULL) {
        vtable_state_pushed = pushVTableTrackerState(outputChunk);
    } else {
        initializeVTableTracker(outputChunk);
    }
    gCurrentProgramRoot = rootNode;
    forgetDeclaredGlobals();
    compiler_had_error = false;
    compiler_reported_constant_limit = false;
    compiler_reported_nesting = false;
    current_function_compiler = NULL;
    resetNestedCallCaptures();
    int saved_myself_flag = compiler_defined_myself_global;
    int saved_myself_idx = compiler_myself_global_name_idx;
    compiler_defined_myself_global = true;
    compiler_myself_global_name_idx = saved_myself_idx;
    postpone_global_initializers = false;
    if (deferred_global_initializers) {
        free(deferred_global_initializers);
        deferred_global_initializers = NULL;
    }
    deferred_global_initializer_count = 0;
    nameIndexFree(&deferred_global_initializer_index);
    deferred_global_initializer_capacity = 0;
    resetOrderedGlobalSlotDecls();
    resetTopLevelBlockScopes();

    ensureMyselfGlobalDefined(outputChunk, rootNode ? getLine(rootNode) : 0);

    current_procedure_table = procedure_table;

    LabelTableState module_labels;
    initLabelTable(&module_labels);

    const char *moduleName = NULL;
    if (rootNode->type == AST_PROGRAM && rootNode->right && rootNode->right->type == AST_BLOCK &&
        rootNode->right->child_count > 0) {
        AST *decls = rootNode->right->children[0];
        if (decls && decls->type == AST_COMPOUND) {
            for (int i = 0; i < decls->child_count; i++) {
                AST *child = decls->children[i];
                if (child && child->type == AST_MODULE && child->token && child->token->value) {
                    moduleName = child->token->value;
                    break;
                }
            }
        }
    }

    compilerSetCurrentUnitName(moduleName);

    if (rootNode->type == AST_PROGRAM) {
        if (rootNode->right && rootNode->right->type == AST_BLOCK) {
            compileNode(rootNode->right, outputChunk, getLine(rootNode));
        } else {
            fprintf(stderr, "Compiler error: AST_PROGRAM node missing main block in module compilation.\n");
            compiler_had_error = true;
        }
    } else {
        fprintf(stderr, "Compiler error: Expected AST_PROGRAM as root for module compilation, got %s.\n",
                astTypeToString(rootNode->type));
        compiler_had_error = true;
    }
    compilerSetCurrentUnitName(NULL);
    compiler_defined_myself_global = saved_myself_flag;
    compiler_myself_global_name_idx = saved_myself_idx;

    finalizeLabelTable(&module_labels, moduleName ? moduleName : "module");
    reportTooDeepTree();

    if (vtable_state_pushed) {
        popVTableTrackerState();
    }
    return compilerSucceeded();
}

void compilerResetState(void) {
    pscalForgetLineFiles();
    resetNestedCallCaptures();
    current_compilation_unit_name = NULL;
    gCurrentProgramRoot = NULL;
    current_class_const_table = NULL;
    current_class_record_type = NULL;
    current_function_compiler = NULL;
    current_label_table = NULL;
    compiler_defined_myself_global = false;
    compiler_myself_global_name_idx = -1;
    forgetDeclaredGlobals();
    resetCompilerConstants();
    compilerSetConstantScope(NULL);
    compiler_had_error = false;
    compiler_reported_constant_limit = false;
    compiler_reported_nesting = false;
    gToldCount = 0;
    postpone_global_initializers = false;
    resetAddressConstantTracking();
    if (address_constant_entries) {
        free(address_constant_entries);
        address_constant_entries = NULL;
    }
    address_constant_capacity = 0;
    clearCurrentVTableTracker();
    tracked_vtable_chunk = NULL;
    if (vtable_tracker_stack) {
        for (int i = 0; i < vtable_tracker_depth; ++i) {
            if (vtable_tracker_stack[i].classes) {
                freeVTableClassList(vtable_tracker_stack[i].classes,
                                    vtable_tracker_stack[i].count);
            }
        }
        free(vtable_tracker_stack);
        vtable_tracker_stack = NULL;
    }
    vtable_tracker_depth = 0;
    vtable_tracker_capacity = 0;
    emitted_vtable_classes = NULL;
    emitted_vtable_count = 0;
    emitted_vtable_capacity = 0;
    if (pending_global_vtables) {
        free(pending_global_vtables);
        pending_global_vtables = NULL;
    }
    pending_global_vtable_count = 0;
    if (deferred_global_initializers) {
        free(deferred_global_initializers);
        deferred_global_initializers = NULL;
    }
    deferred_global_initializer_count = 0;
    nameIndexFree(&deferred_global_initializer_index);
    deferred_global_initializer_capacity = 0;
    resetOrderedGlobalSlotDecls();
    freeTopLevelBlockScopes();
    free(loop_control_stack);
    loop_control_stack = NULL;
    loop_control_capacity = 0;
    loop_control_depth = 0;
    free(loop_stack);
    loop_stack = NULL;
    loop_capacity = 0;
    loop_depth = -1;
}

static PSCAL_THREAD_LOCAL BytecodeChunk* current_init_chunk = NULL;

/* Free Pascal's record constants: `b: TBody = (x: 1; mass: 3 * K)`, and
 * arrays of them, `bs: array[1..2] of TBody = ((x: 0; ...), (x: 1; ...))`.
 * Such a declaration is defined with no initial value and then filled in by
 * assignments, one per record and per scalar element, which also lets a field
 * take any constant expression. */
static bool pascalInitHasRecordLiteral(AST* init) {
    if (!init || astNoRoomFor(init)) return false;
    if (init->type == AST_RECORD_LITERAL) return true;
    if (init->type != AST_ARRAY_LITERAL) return false;
    for (int i = 0; i < init->child_count; i++) {
        if (pascalInitHasRecordLiteral(init->children[i])) return true;
    }
    return false;
}

static AST* pascalResolvedTypeNode(AST* type_node) {
    AST* t = type_node;
    for (int guard = 0; t && t->type == AST_TYPE_REFERENCE && guard < 16; guard++) {
        AST* resolved = t->token ? lookupType(t->token->value) : NULL;
        if (!resolved) break;
        t = resolved;
    }
    return t;
}

static void pascalTypeRecordLiteral(AST* lit, AST* recType);
static void pascalEmitStructuredInit(AST* target, AST* init, AST* type_node, int line) {
    if (astNoRoomFor(init)) return;
    AST* actual = pascalResolvedTypeNode(type_node);
    if (init->type == AST_ARRAY_LITERAL && actual && actual->type == AST_ARRAY_TYPE &&
        actual->child_count >= 1) {
        AST* sub = actual->children[0];
        long long low = 0;
        if (sub && sub->type == AST_SUBRANGE) {
            Value low_v = evaluateCompileTimeValue(sub->left);
            valueToOrdinal(&low_v, &low);
            freeValue(&low_v);
        }
        /* array[a..b, c..d] takes ((..), (..)) as an array of arrays. */
        AST* elem_type = actual->right;
        AST* rest_type = NULL;
        AST* dropped_dim = NULL;
        if (actual->child_count > 1) {
            rest_type = copyAST(actual);
            dropped_dim = rest_type->children[0];
            for (int k = 0; k < rest_type->child_count - 1; k++) {
                rest_type->children[k] = rest_type->children[k + 1];
            }
            rest_type->child_count--;
            elem_type = rest_type;
        }
        for (int j = 0; j < init->child_count; j++) {
            char idx[32];
            snprintf(idx, sizeof(idx), "%lld", low + j);
            Token* t = newToken(TOKEN_INTEGER_CONST, idx, line, 0);
            AST* index = newASTNode(AST_NUMBER, t);
            freeToken(t);
            setTypeAST(index, TYPE_INTEGER);
            AST* access = newASTNode(AST_ARRAY_ACCESS, NULL);
            setLeft(access, copyAST(target));
            addChild(access, index);
            if (elem_type) {
                setTypeAST(access, elem_type->var_type);
                access->type_def = elem_type;
            }
            pascalEmitStructuredInit(access, init->children[j], elem_type, line);
            freeAST(access);
        }
        if (rest_type) {
            freeAST(dropped_dim);
            freeAST(rest_type);
        }
        return;
    }
    AST* assign = newASTNode(AST_ASSIGN, NULL);
    setLeft(assign, copyAST(target));
    AST* value = copyAST(init);
    if (value->type == AST_RECORD_LITERAL && actual && !value->type_def) {
        pascalTypeRecordLiteral(value, actual);
    }
    setRight(assign, value);
    compileStatement(assign, current_init_chunk, line);
    freeAST(assign);
}

/* Types a record constant and the record constants inside it, from their
 * fields' declared types: (name: 'a'; pos: (x: 1; y: 2)). */
static void pascalTypeRecordLiteral(AST* lit, AST* recType) {
    AST* rt = resolveTypeAlias(recType);
    if (rt && rt->type == AST_TYPE_DECL && rt->left) rt = resolveTypeAlias(rt->left);
    if (!lit || astNoRoomFor(lit) || !rt || rt->type != AST_RECORD_TYPE) return;
    if (!lit->type_def) {
        lit->type_def = rt;
        setTypeAST(lit, TYPE_RECORD);
    }
    for (int i = 0; i < lit->child_count; i++) {
        AST* fa = lit->children[i];
        if (!fa || fa->type != AST_ASSIGN || !fa->left || !fa->right ||
            !fa->left->token || !fa->left->token->value) continue;
        AST* fieldType = NULL;
        for (AST* r = rt; r && r->type == AST_RECORD_TYPE && !fieldType; ) {
            for (int j = 0; j < r->child_count && !fieldType; j++) {
                AST* decl = r->children[j];
                if (!decl || decl->type != AST_VAR_DECL) continue;
                for (int k = 0; k < decl->child_count; k++) {
                    AST* nm = decl->children[k];
                    if (nm && nm->token && nm->token->value &&
                        strcasecmp(nm->token->value, fa->left->token->value) == 0) {
                        fieldType = decl->right;
                        break;
                    }
                }
            }
            AST* parent = resolveTypeAlias(r->extra);
            if (!parent || parent == r) break;
            r = parent;
        }
        if (!fieldType) continue;
        AST* ft = resolveTypeAlias(fieldType);
        if (fa->right->type == AST_RECORD_LITERAL) {
            pascalTypeRecordLiteral(fa->right, fieldType);
        } else if (fa->right->type == AST_ARRAY_LITERAL && ft && ft->type == AST_ARRAY_TYPE) {
            for (int k = 0; k < fa->right->child_count; k++) {
                AST* el = fa->right->children[k];
                if (el && el->type == AST_RECORD_LITERAL) pascalTypeRecordLiteral(el, ft->right);
            }
        }
    }
}

/* Compiles a Pascal declaration whose initial value holds a record
 * constructor; false leaves it to the usual path. */
static bool pascalCompileRecordInitDecl(AST* node, BytecodeChunk* chunk, int line) {
    if (!frontendIsPascal() || !node || node->type != AST_VAR_DECL ||
        !pascalInitHasRecordLiteral(node->left)) {
        return false;
    }
    AST* init = node->left;
    node->left = NULL;
    compileNode(node, chunk, line);
    node->left = init;
    BytecodeChunk* saved = current_init_chunk;
    current_init_chunk = chunk;
    for (int i = 0; i < node->child_count; i++) {
        AST* name = node->children[i];
        if (!name || !name->token) continue;
        AST* target = newASTNode(AST_VARIABLE, name->token);
        setTypeAST(target, node->var_type);
        target->type_def = node->right;
        pascalEmitStructuredInit(target, init, node->right, getLine(node));
        freeAST(target);
    }
    current_init_chunk = saved;
    return true;
}

static void compileNode(AST* node, BytecodeChunk* chunk, int current_line_approx) {
    if (!node) return;
    int line = getLine(node);
    if (line <= 0) line = current_line_approx;
    if (pscalStackLow()) {
        reportNestedTooDeeply(line);
        return;
    }

    switch (node->type) {
        case AST_BLOCK: {
            // An AST_BLOCK should have two children: declarations and statements.
            AST* declarations = (node->child_count > 0) ? node->children[0] : NULL;
            AST* statements = (node->child_count > 1) ? node->children[1] : NULL;
            bool at_program_level = node->parent && node->parent->type == AST_PROGRAM;
            bool in_rea_module = frontendIsRea() && node->parent && node->parent->type == AST_MODULE;

            registerLabelDeclarations(declarations);

            if (declarations && declarations->type == AST_COMPOUND) {
                bool saved_postpone = postpone_global_initializers;
                if (at_program_level) postpone_global_initializers = true;
                // Pass 1: Compile type, constant, and variable declarations from the declaration block.
                for (int i = 0; i < declarations->child_count; i++) {
                    AST* decl_child = declarations->children[i];
                    if (!decl_child) continue;
                    if (in_rea_module && runsWhenLoaded(decl_child)) {
                        queueDeferredGlobalInitializer(decl_child);
                        continue;
                    }
                    if (decl_child->type == AST_COMPOUND) {
                        for (int j = 0; j < decl_child->child_count; j++) {
                            AST* nested = decl_child->children[j];
                            if (!nested) continue;
                            if (nested->type == AST_MODULE) {
                                compileNode(nested, chunk, getLine(nested));
                                continue;
                            }
                            if (nested->type == AST_VAR_DECL ||
                                nested->type == AST_CONST_DECL ||
                                nested->type == AST_TYPE_DECL) {
                                compileNode(nested, chunk, getLine(nested));
                            }
                        }
                        continue;
                    }
                    if (decl_child->type == AST_MODULE) {
                        compileNode(decl_child, chunk, getLine(decl_child));
                        continue;
                    }
                    if (decl_child->type == AST_VAR_DECL ||
                        decl_child->type == AST_CONST_DECL ||
                        decl_child->type == AST_TYPE_DECL) {
                        compileNode(decl_child, chunk, getLine(decl_child));
                    }
                }
                if (at_program_level) postpone_global_initializers = saved_postpone;
                if (compiler_had_error) {
                    break;
                }
                if (current_function_compiler && statements && statements->type == AST_COMPOUND) {
                    for (int i = 0; i < statements->child_count; i++) {
                        AST* stmt_child = statements->children[i];
                        if (stmt_child && stmt_child->type == AST_VAR_DECL) {
                            registerVarDeclLocals(stmt_child, false);
                        }
                    }
                }
                if (at_program_level) {
                    // Before any routine is compiled, so that a body naming one
                    // of these globals resolves it.
                    hoistStatementGlobalSlots(statements, chunk);
                } else if (in_rea_module) {
                    hoistStatementGlobalSlots(declarations, chunk);
                }
                // Pass 2: Compile routines from the declaration block.
                for (int i = 0; i < declarations->child_count; i++) {
                    AST* decl_child = declarations->children[i];
                    if (!decl_child || (in_rea_module && runsWhenLoaded(decl_child))) continue;
                    if (decl_child->type == AST_COMPOUND) {
                        for (int j = 0; j < decl_child->child_count; j++) {
                            AST* nested = decl_child->children[j];
                            if (!nested) continue;
                            if (nested->type == AST_PROCEDURE_DECL || nested->type == AST_FUNCTION_DECL) {
                                compileNode(nested, chunk, getLine(nested));
                            }
                        }
                        continue;
                    }
                    if (decl_child->type == AST_PROCEDURE_DECL || decl_child->type == AST_FUNCTION_DECL) {
                        compileNode(decl_child, chunk, getLine(decl_child));
                    }
                }
            }
            if (current_function_compiler && current_function_compiler->box_block == node) {
                emitPascalLocalBoxes(chunk, line);
            }

            if (at_program_level) {
                emitVTables(chunk);
                emitDeferredGlobalInitializers(chunk);
                for (int pg = 0; pg < pending_global_vtable_count; pg++) {
                    PendingGlobalVTableInit* p = &pending_global_vtables[pg];
                    int objNameIdx = addStringConstant(chunk, p->var_name);
                    emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT, objNameIdx, 0);
                    writeBytecodeChunk(chunk, DUP, 0);
                    writeBytecodeChunk(chunk, GET_FIELD_OFFSET, 0);
                    writeBytecodeChunk(chunk, (uint8_t)0, 0);
                    char vtName[512];
                    snprintf(vtName, sizeof(vtName), "%s_vtable", p->class_name);
                    int vtIdx = addStringConstant(chunk, vtName);
                    emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS, vtIdx, 0);
                    writeBytecodeChunk(chunk, SET_INDIRECT, 0);
                    writeBytecodeChunk(chunk, POP, 0);
                    free(p->var_name);
                    free(p->class_name);
                }
                free(pending_global_vtables);
                pending_global_vtables = NULL;
                pending_global_vtable_count = 0;

                // Catches a program with no declaration section at all; the
                // call above has already handled every other case.
                hoistStatementGlobalSlots(statements, chunk);

                if ((frontendIsPascal() || frontendIsClike()) &&
                    (pascal_interior_refs || pascalTakesInteriorRef(statements))) {
                    emitPascalCastBuiltin(chunk, "__pas_interior_refs", 0, 0);
                }
                if (frontendIsPascal() && pscalLexerTakeOverflowChecks()) {
                    emitPascalCastBuiltin(chunk, "__pas_overflow_checks", 0, 0);
                }
            }

            // Pass 3: Compile the main statement block.
            if (statements && statements->type == AST_COMPOUND) {
                for (int i = 0; i < statements->child_count; i++) {
                    if (statements->children[i]) {
                        compileStatement(statements->children[i], chunk,
                                         getLine(statements->children[i]));
                    }
                }
            }
            if (at_program_level) {
                resetOrderedGlobalSlotDecls();
            }
            break;
        }
        case AST_VAR_DECL: {
            if (pascalCompileRecordInitDecl(node, chunk, line)) {
                break;
            }
            bool global_ctx = (current_function_compiler == NULL) &&
                              isGlobalScopeNode(node);
            if (node->child_count > 0 && node->children[0] && node->children[0]->token) {
                DBG_PRINTF("[dbg] VAR_DECL name=%s line=%d ctx=%s\n",
                        node->children[0]->token->value,
                        line,
                        global_ctx ? "global" : (current_function_compiler ? "local" : "unknown"));
            }

            if (global_ctx) { // Global variables
                AST* type_specifier_node = node->right;

                // First, resolve the type alias if one exists.
                AST* actual_type_def_node = type_specifier_node;
                if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE) {
                    AST* resolved_node = lookupTypeChain(actual_type_def_node->token->value);
                    if (resolved_node) {
                        actual_type_def_node = resolved_node; // This now points to the AST_ARRAY_TYPE node
                    } else if (!isReaTypeParameter(actual_type_def_node)) {
                        fprintf(stderr, "%s: identifier '%s' not in scope.\n", pscalLineName(getLine(actual_type_def_node)), pscalPlainName(actual_type_def_node->token->value));
                        compiler_had_error = true;
                        break;
                    }
                }

                if (!actual_type_def_node) {
                    fprintf(stderr, "%s: Compiler error: Could not determine type definition for a variable declaration.\n", pscalLineName(getLine(node)));
                    compiler_had_error = true;
                    break;
                }

                if (isOrderedGlobalSlotDecl(node)) {
                    // hoistStatementGlobalSlots() already defined the slot; this
                    // is the declaration's place in source order, so all that is
                    // left is the initializing store.
                    if (node->left) {
                        bool prev_ordered = emitting_ordered_global_init;
                        emitting_ordered_global_init = true;
                        for (int i = 0; i < node->child_count; i++) {
                            AST* varNameNode = node->children[i];
                            if (!varNameNode || !varNameNode->token) continue;
                            emitGlobalInitializerForVar(node, varNameNode,
                                                        actual_type_def_node, chunk);
                        }
                        emitting_ordered_global_init = prev_ordered;
                    }
                    break;
                }

                bool defer_initializer = postpone_global_initializers && node->left;
                if (defer_initializer) {
                    queueDeferredGlobalInitializer(node);
                    if (compiler_had_error) {
                        break;
                    }
                    for (int i = 0; i < node->child_count; i++) {
                        AST* varNameNode = node->children[i];
                        if (varNameNode && varNameNode->token) {
                            noteGlobalDeclared(varNameNode->token->value);
                        }
                    }
                    break;
                }

                for (int i = 0; i < node->child_count; i++) {
                    AST* varNameNode = node->children[i];
                    if (!varNameNode || !varNameNode->token) continue;
                    emitGlobalVarDefinition(node,
                                            varNameNode,
                                            type_specifier_node,
                                            actual_type_def_node,
                                            chunk,
                                            node->left != NULL);
                }
            } else { // Local variables
                if (current_function_compiler != NULL) {
                    registerVarDeclLocals(node, false);
                }
                AST* type_specifier_node = node->right;

                // Resolve type alias if necessary
                AST* actual_type_def_node = type_specifier_node;
                if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE) {
                    AST* resolved_node = lookupTypeChain(actual_type_def_node->token->value);
                    if (resolved_node) {
                        actual_type_def_node = resolved_node;
                    } else if (!isReaTypeParameter(actual_type_def_node)) {
                        fprintf(stderr, "%s: identifier '%s' not in scope.\n", pscalLineName(getLine(actual_type_def_node)), pscalPlainName(actual_type_def_node->token->value));
                        compiler_had_error = true;
                        break;
                    }
                }

                if (!actual_type_def_node) {
                    fprintf(stderr, "%s: Compiler error: Could not determine type definition for a variable declaration.\n", pscalLineName(getLine(node)));
                    compiler_had_error = true;
                    break;
                }

                for (int i = 0; i < node->child_count; i++) {
                    AST* varNameNode = node->children[i];
                    if (!varNameNode || !varNameNode->token) continue;
                    int slot = resolveLocal(current_function_compiler, varNameNode->token->value);
                    if (slot < 0) {
                        if (!current_function_compiler || !frontendIsAether() || !current_function_compiler->locals_full)
                            fprintf(stderr, "%s: Compiler error: Local variable '%s' not found in scope.\n", pscalLineName(getLine(varNameNode)), pscalPlainName(varNameNode->token->value));
                        compiler_had_error = true;
                        continue;
                    }

                    /*
                     * Local slots are recycled across nested scopes. Clear the
                     * runtime slot before reinitializing it so a new local can
                     * safely change type when it reuses a slot that previously
                     * held a different scoped variable.
                     */
                    noteLocalSlotUse(current_function_compiler, slot);
                    emitLocalOp(chunk, RESET_LOCAL, slot, getLine(varNameNode));

                    AST* resolved_local_type = resolveTypeAlias(actual_type_def_node);
                    if (resolved_local_type && resolved_local_type->type == AST_TYPE_DECL && resolved_local_type->left) {
                        resolved_local_type = resolveTypeAlias(resolved_local_type->left);
                    }
                    bool is_record_type = resolved_local_type && resolved_local_type->type == AST_RECORD_TYPE;

                    if (node->var_type == TYPE_ARRAY) {
                        if (actual_type_def_node->type != AST_ARRAY_TYPE) {
                            fprintf(stderr, "%s: Compiler error: Malformed array definition for '%s'.\n", pscalLineName(getLine(varNameNode)), pscalPlainName(varNameNode->token->value));
                            compiler_had_error = true;
                            break;
                        }
                        int dimension_count = actual_type_def_node->child_count;
                        if (dimension_count > 255) {
                            fprintf(stderr, "%s: Compiler error: Maximum array dimensions (255) exceeded.\n", pscalLineName(getLine(varNameNode)));
                            compiler_had_error = true;
                            break;
                        }

                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, INIT_LOCAL_ARRAY, slot, getLine(varNameNode));
                        writeBytecodeChunk(chunk, (uint8_t)dimension_count, getLine(varNameNode));

                        for (int dim = 0; dim < dimension_count; dim++) {
                            AST* subrange = actual_type_def_node->children[dim];
                            if (subrange && subrange->type == AST_SUBRANGE) {
                                Value lower_b = evaluateCompileTimeValue(subrange->left);
                                Value upper_b = evaluateCompileTimeValue(subrange->right);
                                long long lower_ord = 0;
                                long long upper_ord = 0;

                                if (valueToOrdinal(&lower_b, &lower_ord)) {
                                    emitConstantIndex16(chunk, addIntConstant(chunk, lower_ord), getLine(varNameNode));
                                } else {
                                    fprintf(stderr, "%s: Compiler error: Array bound did not evaluate to a constant ordinal.\n", pscalLineName(getLine(varNameNode)));
                                    compiler_had_error = true;
                                }
                                freeValue(&lower_b);

                                if (valueToOrdinal(&upper_b, &upper_ord)) {
                                    emitConstantIndex16(chunk, addIntConstant(chunk, upper_ord), getLine(varNameNode));
                                } else {
                                    fprintf(stderr, "%s: Compiler error: Array bound did not evaluate to a constant ordinal.\n", pscalLineName(getLine(varNameNode)));
                                    compiler_had_error = true;
                                }
                                freeValue(&upper_b);

                            } else {
                                fprintf(stderr, "%s: Compiler error: Malformed array definition for '%s'.\n", pscalLineName(getLine(varNameNode)), pscalPlainName(varNameNode->token->value));
                                compiler_had_error = true;
                                emitShort(chunk, 0, getLine(varNameNode));
                                emitShort(chunk, 0, getLine(varNameNode));
                            }
                        }

                        AST* elem_type = actual_type_def_node->right;
                        writeBytecodeChunk(chunk, (uint8_t)elem_type->var_type, getLine(varNameNode));
                        emitConstantIndex16(chunk,
                                            addArrayElemTypeNameConstant(chunk, actual_type_def_node, elem_type),
                                            getLine(varNameNode));
                    } else if (is_record_type) {
                        emitDefaultValue(chunk, TYPE_RECORD, resolved_local_type, getLine(varNameNode));
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, SET_LOCAL, slot, getLine(varNameNode));
                    } else if (node->var_type == TYPE_STRING) {
                        int len = 0;
                        if (actual_type_def_node->right) {
                            Value len_val = evaluateCompileTimeValue(actual_type_def_node->right);
                            if (VALUE_TYPE(len_val) == TYPE_INTEGER) {
                                len = (int)VAL_INT(len_val);
                                if (len < 0 || len > 255) {
                                    fprintf(stderr, "%s: Compiler error: Fixed string length out of range (0-255).\n", pscalLineName(getLine(varNameNode)));
                                    compiler_had_error = true;
                                    len = 0;
                                }
                            } else {
                                fprintf(stderr, "%s: Compiler error: String length did not evaluate to a constant integer.\n", pscalLineName(getLine(varNameNode)));
                                compiler_had_error = true;
                            }
                            freeValue(&len_val);
                        }
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, INIT_LOCAL_STRING, slot, getLine(varNameNode));
                        writeBytecodeChunk(chunk, (uint8_t)len, getLine(varNameNode));
                    } else if (node->var_type == TYPE_FILE) {
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, INIT_LOCAL_FILE, slot, getLine(varNameNode));

                        VarType file_element_type = TYPE_VOID;
                        const char *file_element_name = "";
                        bool is_text_file = false;
                        fileElementInfo(actual_type_def_node, &file_element_type, &file_element_name, &is_text_file);
                        if (is_text_file) {
                            file_element_type = TYPE_VOID;
                        }

                        writeBytecodeChunk(chunk, (uint8_t)file_element_type, getLine(varNameNode));
                        if (!is_text_file && file_element_name && file_element_name[0]) {
                            int type_name_index = addStringConstant(chunk, file_element_name);
                            emitConstantIndex16(chunk, type_name_index, getLine(varNameNode));
                        } else {
                            emitShort(chunk, 0xFFFF, getLine(varNameNode));
                        }
                    } else if (node->var_type == TYPE_POINTER) {
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, INIT_LOCAL_POINTER, slot, getLine(varNameNode));

                        const char* type_name = getSerializablePointerBaseTypeName(type_specifier_node ? type_specifier_node
                                                                                                       : actual_type_def_node);
                        if (type_name[0] == '\0') {
                            if (type_specifier_node && type_specifier_node->token && type_specifier_node->token->value) {
                                type_name = type_specifier_node->token->value;
                            } else if (actual_type_def_node && actual_type_def_node->token && actual_type_def_node->token->value) {
                                type_name = actual_type_def_node->token->value;
                            }
                        }
                        emitConstantIndex16(chunk, addStringConstant(chunk, type_name), getLine(varNameNode));
                    } else if (!isReaTypeParameter(actual_type_def_node)) { // whose variable stays nil
                        emitDefaultValue(chunk, node->var_type, actual_type_def_node, getLine(varNameNode));
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, SET_LOCAL, slot, getLine(varNameNode));
                    }

                    // Handle optional initializer for local variables.
                    //
                    // An empty array literal (`= []`) carries no element type, so
                    // assigning it would overwrite the correctly-typed empty array
                    // that INIT_LOCAL_ARRAY just created above and strip the element
                    // type to UNKNOWN (which later trips an UNKNOWN_VAR_TYPE warning
                    // when the array is grown via setlength). The INIT_LOCAL_ARRAY
                    // result is already an empty array of the right type, so skip the
                    // redundant assignment entirely.
                    bool skipEmptyArrayInit =
                        node->left &&
                        node->var_type == TYPE_ARRAY &&
                        node->left->type == AST_ARRAY_LITERAL &&
                        node->left->child_count == 0;
                    if (node->left && !skipEmptyArrayInit) {
                        if (node->var_type == TYPE_ARRAY && node->left->type == AST_ARRAY_LITERAL) {
                            AST* array_type = actual_type_def_node;
                            Value built;
                            Value arr_val;
                            if (pascalArrayLiteralNeedsBuilder(array_type)) {
                                if (!buildPascalArrayLiteral(array_type, node->left, getLine(node->left), &built)) {
                                    break;
                                }
                                int constIdx = addConstantToChunk(chunk, &built);
                                freeValue(&built);
                                emitConstant(chunk, constIdx, getLine(node));
                            } else if (makeArrayForLiteral(array_type, node->left, &arr_val)) {
                                // A non-constant element (bare variable,
                                // expression, call result) must not take the
                                // compile-time-constant path below -- it would
                                // silently store TYPE_VOID (pscal-core#4).
                                // Build it at runtime instead, but still using
                                // this variable's own *declared* element type/
                                // bounds rather than inferring them from the
                                // literal's elements (which can disagree, e.g.
                                // an integer literal's compile-time-value type
                                // vs. the declared element type, and corrupt
                                // the array).
                                if (arrayLiteralRequiresRuntimeInit(node->left)) {
                                    if (!emitArrayLiteralRuntimeInto(node->left, arr_val, chunk, getLine(node->left))) {
                                        break; // too many locals, which has been reported
                                    }
                                } else {
                                    if (!populateCompileTimeArrayLiteral(&arr_val, node->left, getLine(node->left))) {
                                        freeValue(&arr_val);
                                        break;
                                    }
                                    int constIdx = addConstantToChunk(chunk, &arr_val);
                                    freeValue(&arr_val);
                                    emitConstant(chunk, constIdx, getLine(node));
                                }
                            } else {
                                compileRValue(node->left, chunk, getLine(node->left));
                                maybeAutoBoxInterfaceForType(actual_type_def_node, node->left, chunk, getLine(node->left), true, false);
                            }
                        } else {
                            compileRValue(node->left, chunk, getLine(node->left));
                            maybeAutoBoxInterfaceForType(actual_type_def_node, node->left, chunk, getLine(node->left), true, false);
                        }
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, SET_LOCAL, slot, getLine(varNameNode));
                    }
                }
            }
            break;
        }
        case AST_CONST_DECL: {
            if (!node->token) {
                break;
            }

            Value const_val = makeVoid();
            unsigned mistakes = gConstantMistakes;
            AST* type_specifier_node = node->right;
            AST* actual_type_def_node = type_specifier_node;
            if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE) {
                AST* resolved = lookupTypeChain(actual_type_def_node->token->value);
                if (resolved) actual_type_def_node = resolved;
            }

            if (node->left && (((node->left->type == AST_ARRAY_LITERAL || node->var_type == TYPE_ARRAY) &&
                                pascalArrayLiteralNeedsBuilder(actual_type_def_node)) ||
                               pascalCharArrayFromString(actual_type_def_node, node->left))) {
                if (!buildPascalArrayLiteral(actual_type_def_node, node->left, line, &const_val)) {
                    const_val = makeVoid();
                    gConstantMistakes++; // It has printed one
                }
            } else if (node->var_type == TYPE_ARRAY && node->left && node->left->type == AST_ARRAY_LITERAL && actual_type_def_node) {
                if (actual_type_def_node->type == AST_ARRAY_TYPE) {
                    // If any element isn't actually compile-time constant,
                    // fall through to evaluateCompileTimeValue(node->left)
                    // below, which yields TYPE_VOID for an AST_ARRAY_LITERAL
                    // and trips the "must be compile-time evaluable" error
                    // just below -- instead of silently storing TYPE_VOID
                    // per non-constant element (pscal-core#4).
                    Value arr_val;
                    if (!arrayLiteralRequiresRuntimeInit(node->left) &&
                        makeArrayForLiteral(actual_type_def_node, node->left, &arr_val)) {
                        if (!populateCompileTimeArrayLiteral(&arr_val, node->left, getLine(node->left))) {
                            freeValue(&arr_val);
                            break;
                        }
                        const_val = arr_val;
                    } else {
                        const_val = evaluateCompileTimeValue(node->left);
                    }
                } else {
                    const_val = evaluateCompileTimeValue(node->left);
                }
            } else {
                const_val = constDeclValue(node);
            }

            if (!constantHasValue(node, &const_val, mistakes)) {
                freeValue(&const_val);
                break;
            }

            if (current_function_compiler == NULL) {
                DBG_PRINTF("[dbg] CONST_DECL name=%s line=%d ctx=global\n", node->token->value, line);
                if (constIsClassMember(node)) {
                    if (current_class_const_table) {
                        insertConstSymbolIn(current_class_const_table, node->token->value, const_val);
                    }
                } else {
                    insertGlobalSymbol(node->token->value, const_val.type, actual_type_def_node);
                    Symbol* sym = lookupGlobalSymbol(node->token->value);
                    if (sym && sym->value) {
                        freeValue(sym->value);
                        *(sym->value) = makeCopyOfValue(&const_val);
                        sym->is_const = true;
                    }
                    insertConstGlobalSymbol(node->token->value, const_val);
                    // Rea's parser has entered those of the program itself, but not one of a block
                    if (frontendIsRea() && inTopLevelBlockScope()) {
                        addCompilerConstant(node->token->value, &const_val, line);
                    }
                }
            } else {
                AST* type_for_symbol = actual_type_def_node ? actual_type_def_node : type_specifier_node;
                Symbol* sym = insertLocalSymbol(node->token->value,
                                                const_val.type,
                                                type_for_symbol,
                                                false);
                if (sym && sym->value) {
                    freeValue(sym->value);
                    *(sym->value) = makeCopyOfValue(&const_val);
                    sym->is_const = true;
                }

                /* Seen by compile-time expressions to the routine's end, and
                 * not after it: a global of the same name is not this. */
                addCompilerConstant(node->token->value, &const_val, line);
            }

            freeValue(&const_val);
            break;
        }
        case AST_TYPE_DECL: {
            if (node->left && node->left->type == AST_RECORD_TYPE) {
                HashTable* saved_table = current_class_const_table;
                HashTable* tbl = NULL;
                if (node->left->symbol_table) {
                    tbl = (HashTable*)node->left->symbol_table;
                } else {
                    tbl = createScopeTable();
                    node->left->symbol_table = (Symbol*)tbl;
                }
                current_class_const_table = tbl;
                for (int i = 0; i < node->left->child_count; i++) {
                    AST* member = node->left->children[i];
                    if (member && member->type == AST_CONST_DECL) {
                        compileNode(member, chunk, getLine(member));
                    }
                }
                current_class_const_table = saved_table;

                if (current_function_compiler != NULL) {
                    for (int i = 0; i < node->left->child_count; i++) {
                        AST* member = node->left->children[i];
                        if (member &&
                            (member->type == AST_FUNCTION_DECL ||
                             member->type == AST_PROCEDURE_DECL)) {
                            compileDefinedFunction(member, chunk, getLine(member));
                        }
                    }
                    emitVTablesFor(chunk, (frontendIsAether() && node->token) ? node->token->value : NULL);
                }
            }
            break;
        }
        case AST_USES_CLAUSE:
            break;
        case AST_PROCEDURE_DECL:
        case AST_FUNCTION_DECL: {
            if (!node->token || !node->token->value || node->is_forward_decl) break;
            DBG_PRINTF("[dbg] compile decl %s\n", node->token->value);
            writeBytecodeChunk(chunk, JUMP, line);
            int jump_over_body_operand_offset = chunk->count;
            emitInt32(chunk, 0xFFFFFFFF, line);
            compileDefinedFunction(node, chunk, line);
            uint32_t offset_to_skip_body = (uint32_t)(chunk->count - (jump_over_body_operand_offset + 4));
            patchInt32(chunk, jump_over_body_operand_offset, offset_to_skip_body);
            break;
        }
        case AST_MODULE: {
            const char* outer_name = current_compilation_unit_name;
            // Its functions bear its name, also where it stands in the program's own file.
            if (frontendIsRea() && node->token) current_compilation_unit_name = node->token->value;
            if (node->right) {
                compileNode(node->right, chunk, getLine(node->right));
            }
            current_compilation_unit_name = outer_name;
            break;
        }
        case AST_COMPOUND: {
            bool enters_scope = current_function_compiler != NULL && !node->is_global_scope;
            bool enters_top_level_scope = current_function_compiler == NULL && !node->is_global_scope;
            SymbolEnvSnapshot scope_snapshot;
            int starting_local = -1;
            int top_level_mark = 0;
            if (enters_scope) {
                compilerBeginScope(current_function_compiler);
                starting_local = current_function_compiler->local_count;
                saveLocalEnv(&scope_snapshot);
            }
            if (enters_top_level_scope) {
                top_level_mark = beginTopLevelBlockScope(node);
            }
            // Pass 1: compile nested routine declarations so they are available
            // regardless of where they appear in the block.
            for (int i = 0; i < node->child_count; i++) {
                AST *child = node->children[i];
                if (!child) continue;
            if (child->type == AST_VAR_DECL) {
                registerVarDeclLocals(child, false);
                } else if (child->type == AST_MODULE) {
                    compileNode(child, chunk, getLine(child));
                    continue;
                }
                if (child->type == AST_PROCEDURE_DECL ||
                    child->type == AST_FUNCTION_DECL) {
                    compileNode(child, chunk, getLine(child));
                }
            }

            // Pass 2: compile executable statements in their original order,
            // skipping nested routine declarations which were already handled.
            for (int i = 0; i < node->child_count; i++) {
                AST *child = node->children[i];
                if (!child || child->type == AST_PROCEDURE_DECL ||
                    child->type == AST_FUNCTION_DECL) {
                    continue;
                }
                compileStatement(child, chunk, getLine(child));
            }
            if (enters_scope) {
                for (int i = current_function_compiler->local_count - 1; i >= starting_local; i--) {
                    if (current_function_compiler->locals[i].name) {
                        free(current_function_compiler->locals[i].name);
                        current_function_compiler->locals[i].name = NULL;
                    }
                }
                current_function_compiler->local_count = starting_local;
                compilerEndScope(current_function_compiler);
                restoreLocalEnv(&scope_snapshot);
            }
            if (enters_top_level_scope) {
                endTopLevelBlockScope(node, top_level_mark);
            }
            break;
        }
        default:
            compileStatement(node, chunk, line);
            break;
    }
}

/* ---- Pascal open-array parameters ------------------------------------
 * A parameter written `v: array of T` is indexed from 0 inside the routine,
 * whatever bounds the caller's array has (a static array[1..n] passes
 * as it is). Before the body compiles, each use is rebased on the
 * array's own low bound: v[i] reads v[i + Low(v)], Low(v) is 0 and High(v)
 * is High(v) - Low(v). A dynamic array starts at 0, so for one nothing
 * changes. Nested routines reach v as an upvalue and are rewritten too,
 * unless they declare a v of their own. */
static AST* pascalOpenArrayBoundCall(const char* which, AST* var, int line) {
    Token* t = newToken(TOKEN_IDENTIFIER, which, line, 0);
    AST* call = newASTNode(AST_PROCEDURE_CALL, t);
    freeToken(t);
    addChild(call, copyAST(var));
    call->var_type = TYPE_INTEGER;
    return call;
}

static AST* pascalOpenArrayBinary(TokenType op, const char* text, AST* left, AST* right, int line) {
    Token* t = newToken(op, text, line, 0);
    AST* b = newASTNode(AST_BINARY_OP, t);
    freeToken(t);
    setLeft(b, left);
    setRight(b, right);
    b->var_type = TYPE_INTEGER;
    return b;
}

static bool pascalNameDeclaredIn(AST* routine, const char* name) {
    if (!routine) return false;
    for (int i = 0; i < routine->child_count; i++) {
        AST* p = routine->children[i];
        for (int j = 0; p && j < p->child_count; j++) {
            AST* v = p->children[j];
            if (v && v->token && v->token->value && strcasecmp(v->token->value, name) == 0) return true;
        }
    }
    AST* block = (routine->type == AST_PROCEDURE_DECL) ? routine->right : routine->extra;
    if (block && block->type == AST_BLOCK && block->child_count > 0 && block->children[0]) {
        AST* decls = block->children[0];
        for (int i = 0; i < decls->child_count; i++) {
            AST* d = decls->children[i];
            if (!d || d->type != AST_VAR_DECL) continue;
            for (int j = 0; j < d->child_count; j++) {
                AST* v = d->children[j];
                if (v && v->token && v->token->value && strcasecmp(v->token->value, name) == 0) return true;
            }
        }
    }
    return false;
}

static bool pascalIsOpenArrayVar(AST* n, const char* name) {
    return n && n->type == AST_VARIABLE && n->token && n->token->value &&
           strcasecmp(n->token->value, name) == 0;
}

static void pascalRebaseOpenArrayUses(AST* node, const char* name) {
    if (!node || astNoRoomFor(node)) return;
    if ((node->type == AST_PROCEDURE_DECL || node->type == AST_FUNCTION_DECL) &&
        pascalNameDeclaredIn(node, name)) {
        return;
    }
    if (node->type == AST_PROCEDURE_CALL && !node->left && node->child_count == 1 &&
        node->token && node->token->value && pascalIsOpenArrayVar(node->children[0], name)) {
        bool is_low = strcasecmp(node->token->value, "low") == 0;
        bool is_high = strcasecmp(node->token->value, "high") == 0;
        if (is_low || is_high) {
            int line = node->token->line;
            AST* var = node->children[0];
            if (is_low) {
                /* Low(v) -> 0 */
                Token* zero = newToken(TOKEN_INTEGER_CONST, "0", line, 0);
                freeAST(var);
                node->children[0] = NULL;
                node->child_count = 0;
                freeToken(node->token);
                node->token = zero;
                node->type = AST_NUMBER;
                node->var_type = TYPE_INTEGER;
            } else {
                /* High(v) -> High(v) - Low(v) */
                AST* hi = pascalOpenArrayBoundCall("high", var, line);
                AST* lo = pascalOpenArrayBoundCall("low", var, line);
                freeAST(var);
                node->children[0] = NULL;
                node->child_count = 0;
                freeToken(node->token);
                node->token = newToken(TOKEN_MINUS, "-", line, 0);
                node->type = AST_BINARY_OP;
                node->var_type = TYPE_INTEGER;
                setLeft(node, hi);
                setRight(node, lo);
            }
            return;
        }
    }
    if (node->type == AST_ARRAY_ACCESS && pascalIsOpenArrayVar(node->left, name) &&
        node->child_count >= 1 && node->children[0]) {
        int line = node->left->token->line;
        AST* index = node->children[0];
        pascalRebaseOpenArrayUses(index, name);
        AST* sum = pascalOpenArrayBinary(TOKEN_PLUS, "+", index,
                                         pascalOpenArrayBoundCall("low", node->left, line), line);
        node->children[0] = sum;
        sum->parent = node;
        for (int i = 1; i < node->child_count; i++) pascalRebaseOpenArrayUses(node->children[i], name);
        return;
    }
    pascalRebaseOpenArrayUses(astOwnLeft(node), name);
    pascalRebaseOpenArrayUses(node->right, name);
    pascalRebaseOpenArrayUses(node->extra, name);
    for (int i = 0; i < node->child_count; i++) pascalRebaseOpenArrayUses(node->children[i], name);
}

static void pascalRebaseOpenArrayParams(AST* func_decl_node) {
    if (!frontendIsPascal() || !func_decl_node || func_decl_node->open_arrays_rebased) return;
    func_decl_node->open_arrays_rebased = true;

    AST* body = (func_decl_node->type == AST_PROCEDURE_DECL) ? func_decl_node->right : func_decl_node->extra;
    if (!body) return;
    for (int i = 0; i < func_decl_node->child_count; i++) {
        AST* param = func_decl_node->children[i];
        if (!param || param->type != AST_VAR_DECL) continue;
        AST* ptype = param->right;
        if (!ptype || ptype->type != AST_ARRAY_TYPE || ptype->child_count != 0) continue;
        for (int j = 0; j < param->child_count; j++) {
            AST* v = param->children[j];
            if (v && v->token && v->token->value) {
                pascalRebaseOpenArrayUses(body, v->token->value);
            }
        }
    }
}

/* Locals that escape to other threads.
 *
 * A closure's captures point at its routine's stack slots while the routine
 * runs, and move into cells when it returns (vmCloseCaptures). A closure
 * running on another thread meanwhile can write the slot after the move, or
 * keep an address into the released frame. So a local that a routine able to
 * leave the frame captures (a literal, a nested routine spawned or used as a
 * value, or a routine one of those calls) lives in a cell from the routine's
 * start: the routine reaches it through its slot like a VAR parameter, and
 * closures bind the cell itself. The test is by name, so it can box more than
 * needed, never less. Pascal only. */
typedef struct {
    const char** items;
    int count, cap;
} BoxNameList;

static bool boxNameListHas(const BoxNameList* l, const char* name) {
    for (int i = 0; i < l->count; i++) {
        if (strcasecmp(l->items[i], name) == 0) return true;
    }
    return false;
}

static void boxNameListAdd(BoxNameList* l, const char* name) {
    if (!name || boxNameListHas(l, name)) return;
    if (l->count == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        const char** grown = (const char**)realloc(l->items, sizeof(const char*) * (size_t)cap);
        if (!grown) return;
        l->items = grown;
        l->cap = cap;
    }
    l->items[l->count++] = name;
}

typedef struct {
    AST** items;
    int count, cap;
} BoxDeclList;

static void boxDeclListAdd(BoxDeclList* l, AST* decl) {
    for (int i = 0; i < l->count; i++) {
        if (l->items[i] == decl) return;
    }
    if (l->count == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        AST** grown = (AST**)realloc(l->items, sizeof(AST*) * (size_t)cap);
        if (!grown) return;
        l->items = grown;
        l->cap = cap;
    }
    l->items[l->count++] = decl;
}

static bool boxIsRoutineDecl(const AST* n) {
    return n && (n->type == AST_PROCEDURE_DECL || n->type == AST_FUNCTION_DECL);
}

static void boxCollectDecls(AST* n, BoxDeclList* decls) {
    if (!n || astNoRoomFor(n)) return;
    if (boxIsRoutineDecl(n)) boxDeclListAdd(decls, n);
    boxCollectDecls(astOwnLeft(n), decls);
    boxCollectDecls(n->right, decls);
    boxCollectDecls(n->extra, decls);
    for (int i = 0; i < n->child_count; i++) boxCollectDecls(n->children[i], decls);
}

static AST* boxFindDecl(const BoxDeclList* decls, const char* name) {
    for (int i = 0; i < decls->count; i++) {
        AST* d = decls->items[i];
        if (d->token && d->token->value && strcasecmp(d->token->value, name) == 0) return d;
    }
    return NULL;
}

// Marks escaping the routines named in a spawn or used other than by a call.
static void boxFindEscapes(AST* n, const BoxDeclList* decls, BoxDeclList* escaping) {
    if (!n || astNoRoomFor(n)) return;
    if (n->type == AST_THREAD_SPAWN && n->left && n->left->token && n->left->token->value) {
        AST* d = boxFindDecl(decls, n->left->token->value);
        if (d) boxDeclListAdd(escaping, d);
    } else if (n->token && n->token->value && n->token->type == TOKEN_IDENTIFIER &&
               n->type != AST_PROCEDURE_CALL && !boxIsRoutineDecl(n)) {
        AST* d = boxFindDecl(decls, n->token->value);
        if (d) boxDeclListAdd(escaping, d);
    }
    boxFindEscapes(astOwnLeft(n), decls, escaping);
    boxFindEscapes(n->right, decls, escaping);
    boxFindEscapes(n->extra, decls, escaping);
    for (int i = 0; i < n->child_count; i++) boxFindEscapes(n->children[i], decls, escaping);
}

// The identifiers in `n`; routines it names join `work`.
static void boxCollectNames(AST* n, const BoxDeclList* decls, BoxDeclList* work, BoxNameList* names) {
    if (!n || astNoRoomFor(n)) return;
    if (n->token && n->token->value && n->token->type == TOKEN_IDENTIFIER) {
        boxNameListAdd(names, n->token->value);
        if (!boxIsRoutineDecl(n)) {
            AST* d = boxFindDecl(decls, n->token->value);
            if (d) boxDeclListAdd(work, d);
        }
    }
    boxCollectNames(astOwnLeft(n), decls, work, names);
    boxCollectNames(n->right, decls, work, names);
    boxCollectNames(n->extra, decls, work, names);
    for (int i = 0; i < n->child_count; i++) boxCollectNames(n->children[i], decls, work, names);
}

static void pascalBoxEscapingLocals(FunctionCompilerState* fc, AST* blockNode, int first_boxable_end,
                                    int result_slot) {
    if (!frontendIsPascal() || inline_routine_active || !blockNode || blockNode->type != AST_BLOCK ||
        blockNode->child_count < 1) {
        return;
    }
    BoxDeclList decls = {0};
    boxCollectDecls(blockNode->children[0], &decls);
    if (decls.count == 0) return;
    BoxDeclList work = {0};
    for (int i = 0; i < decls.count; i++) {
        AST* d = decls.items[i];
        if (d->token && d->token->value && strncasecmp(d->token->value, "__anon_", 7) == 0) {
            boxDeclListAdd(&work, d);
        }
    }
    boxFindEscapes(blockNode, &decls, &work);
    BoxNameList names = {0};
    for (int w = 0; w < work.count; w++) {  // work grows with the routines named
        boxCollectNames(work.items[w], &decls, &work, &names);
    }
    bool any = false;
    for (int l = 0; l < first_boxable_end && l < fc->local_count; l++) {
        CompilerLocal* local = &fc->locals[l];
        if (!local->name || l == result_slot || strcasecmp(local->name, "result") == 0) continue;
        /* A VAR (or by-reference const) parameter is not boxed: its slot
         * already holds the referent's address. Marked, it makes escaping
         * closures bind the referent itself (addUpvalue), as a boxed local's
         * cell, instead of the slot, which vmCloseCaptures moves into a cell
         * when the routine returns while a worker may be reading it. */
        if (boxNameListHas(&names, local->name)) {
            local->boxed = true;
            any = true;
        }
    }
    if (any) fc->box_block = blockNode;
    free(decls.items);
    free(work.items);
    free(names.items);
}

// After the block's declarations and routines: each boxed local moves into a
// cell, and the slot keeps its address.
static void emitPascalLocalBoxes(BytecodeChunk* chunk, int line) {
    FunctionCompilerState* fc = current_function_compiler;
    for (int l = 0; l < fc->local_count; l++) {
        if (!fc->locals[l].boxed || fc->locals[l].is_ref) continue;
        emitLocalOp(chunk, GET_LOCAL_ADDRESS, l, line);
        writeBytecodeChunk(chunk, CALL_HOST, line);
        writeBytecodeChunk(chunk, (uint8_t)HOST_FN_BOX_LOCAL, line);
        writeBytecodeChunk(chunk, POP, line);
        fc->locals[l].is_ref = true;
    }
}

static void compileDefinedFunction(AST* func_decl_node, BytecodeChunk* chunk, int line) {
    int levels = 1;
    for (FunctionCompilerState* outer = current_function_compiler; outer; outer = outer->enclosing) levels++;
    if (levels > MAX_ROUTINE_LEVELS) {
        fprintf(stderr, "%s: Compiler error: routines are declared inside one another more than %d deep.\n",
                pscalLineName(line), MAX_ROUTINE_LEVELS);
        compiler_had_error = true;
        return;
    }
    pascalRebaseOpenArrayParams(func_decl_node);
    SymbolEnvSnapshot env_snap;
    saveLocalEnv(&env_snap);

    FunctionCompilerState fc;
    initFunctionCompiler(&fc);
    fc.enclosing = current_function_compiler;
    current_function_compiler = &fc;
    int outer_constants = compilerConstantsEnterRoutine();

    FunctionCompilerState* outer_fc = fc.enclosing;
    const char* func_name = func_decl_node->token->value;
    int jump_over_body_operand_offset = -1;
    if (outer_fc != NULL) {
        writeBytecodeChunk(chunk, JUMP, line);
        jump_over_body_operand_offset = chunk->count;
        emitInt32(chunk, 0xFFFFFFFF, line);
    }

    // --- FIX: Declare all variables at the top of the function ---
    int return_value_slot = -1;
    Symbol* proc_symbol = NULL;
    char name_for_lookup[MAX_SYMBOL_LENGTH * 2 + 2];
    AST* blockNode = NULL;

    fc.name = func_name;
    fc.returns_value = (func_decl_node->type == AST_FUNCTION_DECL);

    int func_bytecode_start_address = chunk->count;

    HashTable* saved_class_const_table = current_class_const_table;
    AST* saved_class_record_type = current_class_record_type;
    current_class_const_table = NULL;
    current_class_record_type = NULL;
    const char* dot_pos = strchr(func_name, '.');
    if (dot_pos) {
        size_t cls_len = (size_t)(dot_pos - func_name);
        if (cls_len < MAX_SYMBOL_LENGTH) {
            char cls_name[MAX_SYMBOL_LENGTH];
            strncpy(cls_name, func_name, cls_len);
            cls_name[cls_len] = '\0';
            AST* classType = lookupType(cls_name);
            if (classType) {
                AST* rec = NULL;
                if (classType->left && classType->left->type == AST_RECORD_TYPE) {
                    rec = classType->left;
                } else if (classType->type == AST_RECORD_TYPE) {
                    rec = classType;
                }
                if (rec) {
                    if (rec->symbol_table) current_class_const_table = (HashTable*)rec->symbol_table;
                    current_class_record_type = rec;
                }
            }
        }
    }

    // --- FIX: Look up the symbol *before* trying to use it ---
    // A name that already carries a dot is a class-mangled method ("Class.method"),
    // and that mangled name is the ONLY one the rest of the compiler knows it by:
    // the semantic pass registers methods as "class.method", emitVTables derives the
    // vtable global "<class>_vtable" from the text before the first dot, and call
    // sites resolve through the same "class.method" symbol. Prefixing the enclosing
    // unit/module name here would define a second, differently-named symbol
    // ("module.class.method"), leaving the canonical one with no bytecode address --
    // so the class's vtable was emitted under the module's name (or skipped as
    // unresolved) and any dispatch through it died with "Global '<class>_vtable' not
    // found". Only unqualified routine names get the unit prefix, and of Rea's not `inner@7`, which stands inside a
    // function or a block and is called by that name (`@helper` stands beside the module and gets it).
    bool inner_routine = frontendIsRea() && func_name[0] && strchr(func_name + 1, '@') != NULL;
    if (current_compilation_unit_name && !inner_routine && strchr(func_name, '.') == NULL) {
        snprintf(name_for_lookup, sizeof(name_for_lookup), "%s.%s", current_compilation_unit_name, func_name);
        toLowerString(name_for_lookup);
    } else {
        strncpy(name_for_lookup, func_name, sizeof(name_for_lookup) - 1);
        name_for_lookup[sizeof(name_for_lookup) - 1] = '\0';
        toLowerString(name_for_lookup);
    }
    
    proc_symbol = lookupProcedure(name_for_lookup);

    // lookupProcedure() follows aliases transparently, and a class publishes its
    // constructor under the bare class name (restoreProcedureConstructorAliases,
    // core/cache.c). Defining a free function whose name collides with a class would
    // therefore bind to that class's constructor and overwrite its bytecode address,
    // so the class's own `new` ran the free function's body instead. A free function
    // is never a constructor: leave the constructor alone and give the definition its
    // own symbol below. Method definitions arrive dotted and are unaffected, as is the
    // constructor's own definition ("Class.Class").
    if (proc_symbol && strchr(name_for_lookup, '.') == NULL &&
        symbolIsConstructorFor(proc_symbol, name_for_lookup)) {
        proc_symbol = NULL;
    }

    if (!proc_symbol) {
        /* In REA we allow implementations without prior interface declarations.
         * Materialize a symbol on the fly so the compiler can proceed. */
        if (ensureProcedureTableInitialized()) {
            proc_symbol = (Symbol *)calloc(1, sizeof(Symbol));
            if (proc_symbol) {
                proc_symbol->name = strdup(name_for_lookup);
                proc_symbol->type = func_decl_node->var_type;
                proc_symbol->type_def = copyAST(func_decl_node);
                Value *v = (Value *)calloc(1, sizeof(Value));
                if (v) {
                    SET_VALUE_TYPE(v, TYPE_POINTER);
                    pscalPointerEnsureObj(v);
                    AS_POINTER(*v) = (Value *)func_decl_node;
                    proc_symbol->value = v;
                }
                hashTableInsert(procedure_table, proc_symbol);
            }
        }
    }

    if (!proc_symbol) {
        fprintf(stderr, "%s: Compiler Error: Procedure implementation for '%s' (looked up as '%s') does not have a corresponding interface declaration.\n", pscalLineName(line), pscalPlainName(func_name), pscalPlainName(name_for_lookup));
        compiler_had_error = true;
        current_class_const_table = saved_class_const_table;
        current_class_record_type = saved_class_record_type;
        current_function_compiler = NULL;
        freeFunctionCompiler(&fc);
        compilerConstantsLeaveRoutine(outer_constants);
        restoreLocalEnv(&env_snap);
        return;
    }

    proc_symbol->bytecode_address = func_bytecode_start_address;
    proc_symbol->is_defined = true;
    // Only a decl that actually carries a body makes bytecode_address final. A
    // body-less prototype compiles to an empty JUMP/RETURN stub here and the real
    // definition overwrites the address later, so leave is_body_compiled alone on
    // the prototype pass -- never clear it, since the two passes can arrive in
    // either order and a prototype must not un-finalize an address already emitted.
    if ((func_decl_node->type == AST_PROCEDURE_DECL) ? (func_decl_node->right != NULL)
                                                     : (func_decl_node->extra != NULL)) {
        proc_symbol->is_body_compiled = true;
        if (func_decl_node->is_inline && proc_symbol->type_def) keepInlineBody(proc_symbol->type_def, func_decl_node, fc.enclosing != NULL);
    }
    // Mark a value-less routine VOID on whichever symbol we ended up with, not just
    // the one materialized above: a pre-existing symbol (methods, which the semantic
    // pass registers as "class.method" before any address is known) can still be
    // carrying TYPE_UNKNOWN from its calloc. That type is serialized into the
    // bytecode cache, and the verifier reads it back to decide whether a RETURN must
    // leave a value on the stack -- a Void method left at TYPE_UNKNOWN makes every
    // cached chunk containing it fail verification and get discarded. Only the
    // VOID/non-VOID distinction is corrected here; a value-returning function's
    // recorded type also drives return-value coercion at runtime, and overwriting a
    // resolved one with the declared type would change what such calls evaluate to.
    if (proc_symbol->type == TYPE_UNKNOWN && func_decl_node->type == AST_PROCEDURE_DECL) {
        proc_symbol->type = TYPE_VOID;
    }
    fc.function_symbol = proc_symbol;
    proc_symbol->enclosing = fc.enclosing ? fc.enclosing->function_symbol : NULL;

    // Step 1: Add parameters to the local scope FIRST.
    if (func_decl_node->children) {
        for (int i = 0; i < func_decl_node->child_count; i++) {
            AST* param_group_node = func_decl_node->children[i];
            if (param_group_node && param_group_node->type == AST_VAR_DECL) {
                bool is_var_param = param_group_node->by_ref;
                AST* param_type_node = param_group_node->right ? param_group_node->right : param_group_node->type_def;
                VarType param_var_type = param_type_node ? param_type_node->var_type : TYPE_UNKNOWN;
                for (int j = 0; j < param_group_node->child_count; j++) {
                    AST* param_name_node = param_group_node->children[j];
                    if (param_name_node && param_name_node->token) {
                        addLocal(&fc, param_name_node->token->value, getLine(param_name_node), is_var_param);
                        insertLocalSymbol(param_name_node->token->value,
                                          param_var_type,
                                          param_type_node,
                                          true);
                    }
                }
            }
        }
    }
    if (fc.local_count > UINT8_MAX) {
        fprintf(stderr, "%s: Compiler error: A routine can have at most %d parameters.\n", pscalLineName(line), UINT8_MAX);
        compiler_had_error = true;
    }
    proc_symbol->arity = fc.local_count;

    // Step 2: If it's a function, add its name and 'result' as local variables.
    if (func_decl_node->type == AST_FUNCTION_DECL) {
        bool name_is_param = frontendIsPascal() && func_name && resolveLocal(&fc, func_name) >= 0;
        addLocal(&fc, name_is_param ? PASCAL_SHADOWED_RESULT_LOCAL : func_name, line, false);
        return_value_slot = fc.local_count - 1;
        emitRoutineResultSlotInit(func_decl_node->right, return_value_slot, chunk, line);

        // The `result` return-value alias is a Pascal surface feature. For
        // every other front end `result` is an ordinary identifier;
        // registering the alias local would silently shadow a user global or
        // parameter of that name inside every value-returning function.
        // Aether's @post lowering stages into its own temp (D84).
        if (frontendIsPascal()) {
            addLocal(&fc, "result", line, false);
        }
    }
    
    // Step 3: Add all other local variables.
    blockNode = (func_decl_node->type == AST_PROCEDURE_DECL) ? func_decl_node->right : func_decl_node->extra;
    if (blockNode) {
        if (blockNode->type == AST_BLOCK && blockNode->child_count > 0 &&
            blockNode->children[0]->type == AST_COMPOUND) {
            AST* decls = blockNode->children[0];
            for (int i = 0; i < decls->child_count; i++) {
                if (decls->children[i] && decls->children[i]->type == AST_VAR_DECL) {
                    AST* var_decl_group = decls->children[i];
                    for (int j = 0; j < var_decl_group->child_count; j++) {
                        AST* var_name_node = var_decl_group->children[j];
                        if (var_name_node && var_name_node->token) {
                            addLocal(&fc, var_name_node->token->value, getLine(var_name_node), false);
                            fc.locals[fc.local_count - 1].decl_node = var_decl_group;
                        }
                    }
                }
            }
        } else {
            AST* inlineDeclOwner = NULL;
            if (blockNode->type == AST_COMPOUND) {
                inlineDeclOwner = blockNode;
            } else if (blockNode->type == AST_BLOCK && blockNode->child_count > 1) {
                AST* bodyNode = blockNode->children[blockNode->child_count - 1];
                if (bodyNode && bodyNode->type == AST_COMPOUND) {
                    inlineDeclOwner = bodyNode;
                }
            }

            if (inlineDeclOwner) {
                for (int i = 0; i < inlineDeclOwner->child_count; i++) {
                    AST* child = inlineDeclOwner->children[i];
                    if (child && child->type == AST_VAR_DECL) {
                        for (int j = 0; j < child->child_count; j++) {
                            AST* var_name_node = child->children[j];
                            if (var_name_node && var_name_node->token) {
                                addLocal(&fc, var_name_node->token->value, getLine(var_name_node), false);
                                fc.locals[fc.local_count - 1].decl_node = child;
                            }
                        }
                    }
                }
            }
        }
    }

    if (blockNode && blockNode->type == AST_BLOCK) {
        pascalBoxEscapingLocals(&fc, blockNode, fc.local_count, return_value_slot);
    }

    /* A by-value open array parameter (`a: array of T`, neither var nor const)
     * is the routine's own copy, also when the caller passed a dynamic array. */
    if (frontendIsPascal()) {
        for (int i = 0; i < func_decl_node->child_count; i++) {
            AST* param = func_decl_node->children[i];
            if (!param || param->type != AST_VAR_DECL || param->by_ref || param->is_const_param) continue;
            AST* ptype = param->right;
            if (!ptype || ptype->type != AST_ARRAY_TYPE || ptype->child_count != 0) continue;
            for (int j = 0; j < param->child_count; j++) {
                AST* v = param->children[j];
                if (!v || !v->token || !v->token->value) continue;
                int slot = resolveLocal(&fc, v->token->value);
                if (slot < 0 || fc.locals[slot].boxed) continue;
                noteLocalSlotUse(&fc, slot);
                emitLocalOp(chunk, GET_LOCAL, slot, line);
                emitPascalCastBuiltin(chunk, "__pas_open_array_value", 1, line);
                emitLocalOp(chunk, SET_LOCAL, slot, line);
            }
        }
    }

    // Step 4: Compile the function body.
    LabelTableState routine_labels;
    initLabelTable(&routine_labels);

    HashTable *saved_table = current_procedure_table;
    if (func_decl_node->symbol_table) {
        current_procedure_table = (HashTable*)func_decl_node->symbol_table;
    }
    if (blockNode) {
        if (blockNode->type == AST_COMPOUND) registerLabelDeclarations(blockNode); /* CLike's; an AST_BLOCK does it itself */
        compileNode(blockNode, chunk, getLine(blockNode));
    }
    current_procedure_table = saved_table;

    finalizeLabelTable(&routine_labels, func_name ? func_name : "routine");

    updateMaxSlotFromBytecode(&fc, chunk, func_bytecode_start_address, chunk->count);

    int func_code_start = func_bytecode_start_address;
    int func_code_end = chunk->count;
    int func_code_len = func_code_end - func_code_start;
    if (func_code_len > 0) {
        bool* valid_offsets = (bool*)calloc((size_t)func_code_len, sizeof(bool));
        if (valid_offsets) {
            const char* func_name = (fc.function_symbol && fc.function_symbol->name)
                                        ? fc.function_symbol->name
                                        : (fc.name ? fc.name : "<anonymous>");
            bool instruction_scan_failed = false;
            int scan_offset = func_code_start;
            while (scan_offset < func_code_end) {
                valid_offsets[scan_offset - func_code_start] = true;
                int instr_len = getInstructionLength(chunk, scan_offset);
                if (instr_len <= 0 || scan_offset + instr_len > func_code_end) {
                    if (compiler_debug) {
                        DBG_PRINTF("[dbg] Invalid instruction length while validating jumps in '%s' at byte %d (len=%d).\n",
                                   func_name,
                                   scan_offset - func_code_start,
                                   instr_len);
                    }
                    fprintf(stderr,
                            "Compiler error: Invalid instruction layout while validating jumps in '%s'.\n",
                            pscalPlainName(func_name));
                    compiler_had_error = true;
#ifndef NDEBUG
                    assert(!"invalid instruction length during jump validation");
#endif
                    instruction_scan_failed = true;
                    break;
                }
                scan_offset += instr_len;
            }

            if (!instruction_scan_failed) {
                scan_offset = func_code_start;
                while (scan_offset < func_code_end) {
                    uint8_t opcode = chunk->code[scan_offset];
                    int instr_len = getInstructionLength(chunk, scan_offset);
                    bool is_jump = (opcode == JUMP || opcode == JUMP_IF_FALSE);
                    if (is_jump && scan_offset + instr_len <= func_code_end) {
                        int operand_idx = scan_offset + 1;
                        int32_t rel = (int32_t)(((uint32_t)chunk->code[operand_idx] << 24) |
                                                ((uint32_t)chunk->code[operand_idx + 1] << 16) |
                                                ((uint32_t)chunk->code[operand_idx + 2] << 8) |
                                                (uint32_t)chunk->code[operand_idx + 3]);
                        int instr_end = scan_offset + instr_len;
                        int dest = instr_end + rel;
                        bool dest_is_end = (dest == func_code_end);
                        bool dest_within_body = (dest >= func_code_start && dest < func_code_end);
                        if (dest_within_body || dest_is_end) {
                            if (!dest_is_end) {
                                bool marked_valid = valid_offsets[dest - func_code_start];
                                if (!marked_valid) {
                                    if (compiler_debug) {
                                        DBG_PRINTF(
                                            "[dbg] Invalid jump target %d discovered in '%s' at byte %d.\n",
                                            dest - func_code_start,
                                            func_name,
                                            scan_offset - func_code_start);
                                    }
                                    fprintf(stderr,
                                            "Compiler error: Jump at byte %d in '%s' targets invalid offset %d.\n",
                                            scan_offset - func_code_start,
                                            pscalPlainName(func_name),
                                            dest - func_code_start);
                                    compiler_had_error = true;
#ifndef NDEBUG
                                    assert(!"jump target offset not marked as valid");
#endif
                                }
                            }
                        } else {
                            if (compiler_debug) {
                                DBG_PRINTF(
                                    "[dbg] Jump at byte %d in '%s' targets out-of-range offset %d.\n",
                                    scan_offset - func_code_start,
                                    func_name,
                                    dest - func_code_start);
                            }
                            fprintf(stderr,
                                    "Compiler error: Jump at byte %d in '%s' targets out-of-range offset %d.\n",
                                    scan_offset - func_code_start,
                                    pscalPlainName(func_name),
                                    dest - func_code_start);
                            compiler_had_error = true;
#ifndef NDEBUG
                            assert(!"jump target offset outside of function bounds");
#endif
                        }
                    }
                    scan_offset += instr_len;
                }
            }

            free(valid_offsets);
        }
    }

    // Update locals_count in case new locals were declared during body compilation.
    int max_slots = fc.max_local_count;
    if (fc.max_slot_used > max_slots) {
        max_slots = fc.max_slot_used;
    }
    int effective_locals = max_slots - proc_symbol->arity;
    if (effective_locals < 0) {
        effective_locals = 0;
    }
    proc_symbol->locals_count = (uint16_t)effective_locals;
    // Step 5: Emit the return instruction.
    if (func_decl_node->type == AST_FUNCTION_DECL) {
        noteLocalSlotUse(&fc, return_value_slot);
        emitLocalOp(chunk, GET_LOCAL, return_value_slot, line);
    }
    writeBytecodeChunk(chunk, RETURN, line);
    
    // Step 6: Cleanup.
    if (proc_symbol) {
        proc_symbol->upvalue_count = fc.upvalue_count;
        for (int i = 0; i < fc.upvalue_count; i++) {
            proc_symbol->upvalues[i].index = fc.upvalues[i].index;
            proc_symbol->upvalues[i].isLocal = fc.upvalues[i].isLocal;
            proc_symbol->upvalues[i].is_ref = fc.upvalues[i].is_ref;
            proc_symbol->upvalues[i].source_is_ref = fc.upvalues[i].source_is_ref;
        }
        syncVirtualMethodSymbolToGlobalTable(proc_symbol);
    }

    if (jump_over_body_operand_offset >= 0) {
        uint32_t offset_to_skip_body = (uint32_t)(chunk->count - (jump_over_body_operand_offset + 4));
        patchInt32(chunk, jump_over_body_operand_offset, offset_to_skip_body);
    }

    freeFunctionCompiler(&fc);
    current_class_const_table = saved_class_const_table;
    current_class_record_type = saved_class_record_type;
    current_function_compiler = fc.enclosing;
    compilerConstantsLeaveRoutine(outer_constants);
    restoreLocalEnv(&env_snap);
    if (proc_symbol) {
        captureListCompiled(proc_symbol);
    }
    if (!outer_fc) {
        resetNestedCallCaptures();
    }
}

/* The routines being inlined right now, innermost last: a routine is never
 * inlined into itself (a recursive `inline` function expanded without end). */
#define MAX_INLINE_NESTING 16
static PSCAL_THREAD_LOCAL Symbol* inline_routine_stack[MAX_INLINE_NESTING];
static PSCAL_THREAD_LOCAL int inline_routine_depth = 0;

/* A Pascal routine marked `inline` is compiled where it is called if that is
 * sure to do the same: it has a body of plain statements and declares nothing,
 * and no name in the body means something else at the call. Any other is
 * called, as Free Pascal does with one it can't put in line. */
static bool inlineIsPlain(const AST* node) {
    if (!node) return true;
    if (astNoRoomFor(node)) return false;
    switch (node->type) {
        case AST_COMPOUND: case AST_ASSIGN: case AST_IF: case AST_WHILE: case AST_REPEAT: case AST_NOOP:
        case AST_BREAK: case AST_CONTINUE: case AST_WRITE: case AST_WRITELN: case AST_FORMATTED_EXPR:
        case AST_VARIABLE: case AST_NUMBER: case AST_STRING: case AST_BOOLEAN: case AST_NIL:
        case AST_BINARY_OP: case AST_UNARY_OP: case AST_FIELD_ACCESS: case AST_ARRAY_ACCESS: case AST_DEREFERENCE:
            break;
        case AST_PROCEDURE_CALL:
            if (!node->token || !node->token->value || strncmp(node->token->value, "__pas", 5) == 0) return false;
            break;
        default:
            return false;
    }
    if (!inlineIsPlain(astOwnLeft(node)) || !inlineIsPlain(node->right) || !inlineIsPlain(node->extra)) return false;
    for (int i = 0; i < node->child_count; i++) {
        if (!inlineIsPlain(node->children[i])) return false;
    }
    return true;
}

static AST* routineBlock(const AST* decl) {
    return decl->type == AST_FUNCTION_DECL ? decl->extra : decl->right;
}

/* The bare name `node` stands for a parameter or the result of `decl`. */
static bool inlineNamesOwn(const AST* node, const AST* decl) {
    const char* name = node->token->value;
    if (decl->type == AST_FUNCTION_DECL && node->type == AST_VARIABLE &&
        (strcasecmp(name, "result") == 0 || (decl->token && strcasecmp(name, decl->token->value) == 0))) return true;
    for (int i = 0; i < decl->child_count; i++) {
        for (int j = 0; j < decl->children[i]->child_count; j++) {
            const AST* param = decl->children[i]->children[j];
            if (param && param->token && strcasecmp(name, param->token->value) == 0) return true;
        }
    }
    return false;
}

static bool astHasName(const AST* node, const char* name) {
    if (!node || astNoRoomFor(node)) return false;
    if (node->token && node->token->value && strcasecmp(node->token->value, name) == 0) return true;
    if (astHasName(astOwnLeft(node), name) || astHasName(node->right, name) || astHasName(node->extra, name)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (astHasName(node->children[i], name)) return true;
    }
    return false;
}

/* The routine being compiled, or one around it, declares `name`. */
static bool nameIsCallers(const char* name) {
    for (FunctionCompilerState* fc = current_function_compiler; fc; fc = fc->enclosing) {
        if (resolveLocal(fc, name) >= 0) return true;
        const AST* decl = fc->function_symbol ? fc->function_symbol->type_def : NULL;
        const AST* block = decl ? routineBlock(decl) : NULL;
        if (block && block->type == AST_BLOCK && block->child_count > 0 && astHasName(block->children[0], name)) return true;
    }
    return false;
}

/* A name in the body `node` of `decl` is not its own; with `at_call`, and
 * means something of the caller's. */
static bool inlineNamesOther(const AST* node, const AST* decl, bool at_call) {
    if (!node) return false;
    if ((node->type == AST_VARIABLE || (node->type == AST_PROCEDURE_CALL && !node->left)) && node->token &&
        node->token->value && !inlineNamesOwn(node, decl) && (!at_call || nameIsCallers(node->token->value))) return true;
    if (inlineNamesOther(astOwnLeft(node), decl, at_call) || inlineNamesOther(node->right, decl, at_call) ||
        inlineNamesOther(node->extra, decl, at_call)) return true;
    for (int i = 0; i < node->child_count; i++) {
        if (inlineNamesOther(node->children[i], decl, at_call)) return true;
    }
    return false;
}

/* `held`, the copy of an inline routine's declaration that its symbol has, was
 * made as soon as the routine was read. Now that `decl` itself is ready to be
 * compiled, the copy takes its body, or is no longer to be put in line. */
static void keepInlineBody(AST* held, const AST* decl, bool nested) {
    const AST* block = routineBlock(decl);
    held->is_inline = !nested && block && block->type == AST_BLOCK && block->child_count == 2 && block->children[0] &&
                      block->children[0]->child_count == 0 && inlineIsPlain(block->children[1]);
    for (int i = 0; held->is_inline && i < decl->child_count; i++) {
        const AST* param = decl->children[i];
        const AST* type = param ? resolveTypeAlias(param->right) : NULL;
        held->is_inline = param && !param->untyped_param && type &&
                          !(type->type == AST_ARRAY_TYPE && type->child_count == 0);
    }
    /* A unit's names are not the program's. */
    if (held->is_inline && current_compilation_unit_name) held->is_inline = !inlineNamesOther(block->children[1], decl, false);
    if (!held->is_inline || held == decl) return;
    AST* old = routineBlock(held);
    AST* body = copyAST((AST*)block);
    if (held->type == AST_FUNCTION_DECL) setExtra(held, body);
    else setRight(held, body);
    freeAST(old);
}

static bool inlineRoutineAllowed(Symbol* sym) {
    if (!sym || !current_function_compiler) return false;
    Symbol* target = sym->is_alias && sym->real_symbol ? sym->real_symbol : sym;
    if (!target->is_body_compiled || inlineNamesOther(routineBlock(target->type_def)->children[1], target->type_def, true)) return false;
    Symbol* cur = current_function_compiler->function_symbol;
    if (cur && (cur == sym || cur == target ||
                (cur->type_def && cur->type_def == target->type_def))) {
        return false;
    }
    if (inline_routine_depth >= MAX_INLINE_NESTING) return false;
    for (int i = 0; i < inline_routine_depth; i++) {
        Symbol* active = inline_routine_stack[i];
        if (active == sym || active == target ||
            (active && active->type_def == target->type_def)) {
            return false;
        }
    }
    return true;
}

static void compileInlineRoutineBody(Symbol* proc_symbol, AST* call_node, BytecodeChunk* chunk, int line, bool push_result);

static void compileInlineRoutine(Symbol* proc_symbol, AST* call_node, BytecodeChunk* chunk, int line, bool push_result) {
    if (inline_routine_depth < MAX_INLINE_NESTING) {
        inline_routine_stack[inline_routine_depth] = proc_symbol;
    }
    inline_routine_depth++;
    compileInlineRoutineBody(proc_symbol, call_node, chunk, line, push_result);
    inline_routine_depth--;
}

static void compileInlineRoutineBody(Symbol* proc_symbol, AST* call_node, BytecodeChunk* chunk, int line, bool push_result) {
    if (!proc_symbol || !proc_symbol->type_def) {
        // Fallback to normal call semantics handled by caller
        return;
    }

    AST* decl = proc_symbol->type_def;

    // If we're in the top-level program (no active FunctionCompilerState),
    // create a temporary one so the inliner can allocate locals and emit
    // GET_LOCAL/SET_LOCAL instructions as usual. This mirrors how
    // other compilers conceptually treat the main program body as a routine.
    FunctionCompilerState temp_fc;
    FunctionCompilerState* saved_fc = current_function_compiler;
    if (!current_function_compiler) {
        initFunctionCompiler(&temp_fc);
        current_function_compiler = &temp_fc;
        temp_fc.name = proc_symbol->name ? proc_symbol->name :
                       (decl->token ? decl->token->value : NULL);
        temp_fc.function_symbol = proc_symbol;
    }
    bool saved_returns_value = current_function_compiler->returns_value;
    const char* saved_name = current_function_compiler->name;
    Symbol* saved_function_symbol = current_function_compiler->function_symbol;
    bool saved_inline_active = inline_routine_active;
    int saved_inline_result_slot = inline_routine_result_slot;
    int* saved_inline_exit_jumps = inline_routine_exit_jumps;
    int saved_inline_exit_count = inline_routine_exit_count;
    int saved_inline_exit_capacity = inline_routine_exit_capacity;
    inline_routine_active = true;
    inline_routine_result_slot = -1;
    inline_routine_exit_jumps = NULL;
    inline_routine_exit_count = 0;
    inline_routine_exit_capacity = 0;
    current_function_compiler->name = proc_symbol->name ? proc_symbol->name :
                                      (decl->token ? decl->token->value : current_function_compiler->name);
    current_function_compiler->function_symbol = proc_symbol;
    current_function_compiler->returns_value = (decl->type == AST_FUNCTION_DECL);
    SymbolEnvSnapshot inline_env_snapshot;
    saveLocalEnv(&inline_env_snapshot);
    AST* blockNode = (decl->type == AST_PROCEDURE_DECL) ? decl->right : decl->extra;
    if (!blockNode) {
        current_function_compiler->returns_value = saved_returns_value;
        current_function_compiler->name = saved_name;
        current_function_compiler->function_symbol = saved_function_symbol;
        restoreLocalEnv(&inline_env_snapshot);
        free(inline_routine_exit_jumps);
        inline_routine_active = saved_inline_active;
        inline_routine_result_slot = saved_inline_result_slot;
        inline_routine_exit_jumps = saved_inline_exit_jumps;
        inline_routine_exit_count = saved_inline_exit_count;
        inline_routine_exit_capacity = saved_inline_exit_capacity;
        return;
    }

    int starting_local_count = current_function_compiler->local_count;

    // Evaluate arguments before introducing inline parameter locals so
    // caller names like `r`/`c` do not get shadowed during argument binding.
    typedef struct {
        const char* name;
        bool by_ref;
        VarType var_type;
        AST* type_node;
        AST* decl_node;
    } InlineBinding;

    InlineBinding* bindings = NULL;
    int* binding_slots = NULL;
    int binding_capacity = call_node->child_count > 0 ? call_node->child_count : 1;
    if (call_node->child_count > 0) {
        bindings = (InlineBinding*)calloc((size_t)binding_capacity, sizeof(InlineBinding));
        binding_slots = (int*)calloc((size_t)binding_capacity, sizeof(int));
        if (!bindings || !binding_slots) {
            free(bindings);
            free(binding_slots);
            current_function_compiler->returns_value = saved_returns_value;
            current_function_compiler->name = saved_name;
            current_function_compiler->function_symbol = saved_function_symbol;
            restoreLocalEnv(&inline_env_snapshot);
            free(inline_routine_exit_jumps);
            inline_routine_active = saved_inline_active;
            inline_routine_result_slot = saved_inline_result_slot;
            inline_routine_exit_jumps = saved_inline_exit_jumps;
            inline_routine_exit_count = saved_inline_exit_count;
            inline_routine_exit_capacity = saved_inline_exit_capacity;
            if (!saved_fc) {
                current_function_compiler = NULL;
            } else {
                current_function_compiler = saved_fc;
            }
            return;
        }
    }

    int arg_index = 0;
    int binding_count = 0;
    for (int i = 0; i < decl->child_count && arg_index < call_node->child_count; i++) {
        AST* param_group = decl->children[i];
        bool by_ref = param_group->by_ref;
        AST* param_type_node = param_group->right ? param_group->right : param_group->type_def;
        VarType param_var_type = param_type_node ? param_type_node->var_type : TYPE_UNKNOWN;
        for (int j = 0; j < param_group->child_count && arg_index < call_node->child_count; j++, arg_index++) {
            AST* param_name_node = param_group->children[j];
            const char* pname = param_name_node->token ? param_name_node->token->value : NULL;
            AST* arg_node = call_node->children[arg_index];
            if (by_ref) {
                compileVarArgument(arg_node, chunk, getLine(arg_node), true);
            } else {
                compileRValue(arg_node, chunk, getLine(arg_node));
                emitPascalValueAggregate(param_type_node, param_group->is_const_param, arg_node, chunk, getLine(arg_node));
            }
            if (!pname) continue;
            bindings[binding_count].name = pname;
            bindings[binding_count].by_ref = by_ref;
            bindings[binding_count].var_type = param_var_type;
            bindings[binding_count].type_node = param_type_node;
            bindings[binding_count].decl_node = param_group;
            binding_count++;
        }
    }

    for (int i = 0; i < binding_count; i++) {
        addLocal(current_function_compiler, bindings[i].name, line, bindings[i].by_ref);
        binding_slots[i] = current_function_compiler->local_count - 1;
        current_function_compiler->locals[binding_slots[i]].decl_node = bindings[i].decl_node;
        noteLocalSlotUse(current_function_compiler, binding_slots[i]);
        emitLocalOp(chunk, RESET_LOCAL, binding_slots[i], line);
        emitInlineParamSlotInit(bindings[i].type_node, binding_slots[i], bindings[i].by_ref, chunk, line);
        insertLocalSymbol(bindings[i].name,
                          bindings[i].var_type,
                          bindings[i].type_node,
                          true);
    }

    for (int i = binding_count - 1; i >= 0; i--) {
        int slot = binding_slots[i];
        if (slot < 0) {
            continue;
        }
        noteLocalSlotUse(current_function_compiler, slot);
        emitLocalOp(chunk, SET_LOCAL, slot, line);
    }

    free(bindings);
    free(binding_slots);

    int result_slot = -1;
    if (decl->type == AST_FUNCTION_DECL) {
        // Allocate a slot for the function's result. Assignments to the
        // function name will target this slot.
        addLocal(current_function_compiler, decl->token->value, line, false);
        result_slot = current_function_compiler->local_count - 1;
        inline_routine_result_slot = result_slot;
        noteLocalSlotUse(current_function_compiler, result_slot);
        emitLocalOp(chunk, RESET_LOCAL, result_slot, line);
        emitRoutineResultSlotInit(decl->right, result_slot, chunk, line);
        insertLocalSymbol(decl->token->value,
                          decl->right ? decl->right->var_type : TYPE_UNKNOWN,
                          decl->right,
                          true);
        // Same frontend gate as the non-inline path: `result` is only a
        // return-value alias for the Pascal surface.
        if (frontendIsPascal()) {
            insertLocalSymbol("result",
                              decl->right ? decl->right->var_type : TYPE_UNKNOWN,
                              decl->right,
                              true);
        }
    }

    LabelTableState inline_labels;
    initLabelTable(&inline_labels);

    HashTable* saved_table = current_procedure_table;
    if (decl->symbol_table) {
        current_procedure_table = (HashTable*)decl->symbol_table;
    }
    compileNode(blockNode, chunk, getLine(blockNode));
    current_procedure_table = saved_table;

    for (int i = 0; i < inline_routine_exit_count; i++) {
        patchInt32(chunk, inline_routine_exit_jumps[i] + 1, chunk->count - (inline_routine_exit_jumps[i] + 5));
    }

    finalizeLabelTable(&inline_labels, proc_symbol->name ? proc_symbol->name : "inline routine");

    if (push_result && decl->type == AST_FUNCTION_DECL) {
        if (result_slot != -1) {
            noteLocalSlotUse(current_function_compiler, result_slot);
            emitLocalOp(chunk, GET_LOCAL, result_slot, line);
        } else {
            emitConstant(chunk, addNilConstant(chunk), line);
        }
    }

    current_function_compiler->returns_value = saved_returns_value;
    current_function_compiler->name = saved_name;
    current_function_compiler->function_symbol = saved_function_symbol;
    restoreLocalEnv(&inline_env_snapshot);
    free(inline_routine_exit_jumps);
    inline_routine_active = saved_inline_active;
    inline_routine_result_slot = saved_inline_result_slot;
    inline_routine_exit_jumps = saved_inline_exit_jumps;
    inline_routine_exit_count = saved_inline_exit_count;
    inline_routine_exit_capacity = saved_inline_exit_capacity;

    // Clean up locals added during inlining
    for (int i = current_function_compiler->local_count - 1; i >= starting_local_count; i--) {
        free(current_function_compiler->locals[i].name);
    }
    current_function_compiler->local_count = starting_local_count;

    // Restore previous compiler state if we created a temporary one
    if (!saved_fc) {
        freeFunctionCompiler(&temp_fc);
        current_function_compiler = NULL;
    } else {
        current_function_compiler = saved_fc;
    }
}

static void compilePrintf(AST* node, BytecodeChunk* chunk, int line) {
    if (!node) return;

    bool first_is_literal =
        node->child_count > 0 && node->children[0]->type == AST_STRING &&
        node->children[0]->token && node->children[0]->token->value;

    if (first_is_literal) {
        const char* fmt = node->children[0]->token->value;
        bool has_spec = false;
        for (size_t i = 0; fmt[i]; i++) {
            if (fmt[i] == '%') {
                if (fmt[i + 1] == '%') { i++; continue; }
                has_spec = true;
                break;
            }
        }

        /* C's printf takes no notice of arguments its format has no place for; the others' does. */
        if (!has_spec && !(frontendIsClike() && node->child_count > 1)) {
            size_t flen = strlen(fmt);
            char* processed = (char*)malloc(flen + 1);
            size_t out = 0;
            for (size_t i = 0; i < flen; i++) {
                if (fmt[i] == '%' && fmt[i + 1] == '%') {
                    processed[out++] = '%';
                    i++;
                } else {
                    processed[out++] = fmt[i];
                }
            }
            processed[out] = '\0';

            Value sv = makeString(processed);
            int cidx = addConstantToChunk(chunk, &sv);
            freeValue(&sv);
            free(processed);
            size_t written = out;

            Value nl = makeInt(0);
            int nlidx = addConstantToChunk(chunk, &nl);
            freeValue(&nl);
            emitConstant(chunk, nlidx, line);
            emitConstant(chunk, cidx, line);
            int write_arg_count = 2;

            for (int i = 1; i < node->child_count; i++) {
                AST* arg = node->children[i];
                compileRValue(arg, chunk, getLine(arg));
                write_arg_count++;
            }

            emitBuiltinProcedureCall(chunk, "write", (uint8_t)write_arg_count, line);

            Value count = makeInt(frontendIsPascal() ? 0 : (long long)written);
            int zidx = addConstantToChunk(chunk, &count);
            freeValue(&count);
            emitConstant(chunk, zidx, line);
            return;
        }
    }

    for (int i = 0; i < node->child_count; i++) {
        compileRValue(node->children[i], chunk, getLine(node->children[i]));
    }
    Value cnt = makeInt(node->child_count);
    int idx = addConstantToChunk(chunk, &cnt);
    freeValue(&cnt);
    emitConstant(chunk, idx, line);
    writeBytecodeChunk(chunk, CALL_HOST, line);
    writeBytecodeChunk(chunk, (uint8_t)HOST_FN_PRINTF, line);
}

/* Inc(x[, n]) / Dec(x[, n]) of an integer variable under {$R+} or {$Q+}:
 * x := x + n with the checks an assignment has, x's address taken once. */
static bool compileIncDecChecked(AST* node, BytecodeChunk* chunk, int line) {
    if (!frontendIsPascal() || !node || !node->token || !node->token->value || node->left ||
        (node->child_count != 1 && node->child_count != 2) ||
        !(node->pas_checks & (PSCAL_LEXER_CHECK_OVERFLOW | PSCAL_LEXER_CHECK_RANGE))) {
        return false;
    }
    const char* name = node->token->value;
    bool is_inc = strcasecmp(name, "inc") == 0;
    if ((!is_inc && strcasecmp(name, "dec") != 0) || !isBuiltin(name)) {
        return false;
    }
    AST* arg = node->children[0];
    long long first = 0, last = 0;
    bool member = arg && (node->pas_checks & PSCAL_LEXER_CHECK_RANGE) && pascalMemberRange(arg->type_def, arg->var_type, &first, &last);
    if (!arg || !(member || pascalIsIntOperand(arg)) || findReadOnlyLoopControlTarget(arg)) {
        return false;
    }
    AST* delta = node->child_count == 2 ? node->children[1] : NULL;
    if (delta && !pascalIsIntOperand(delta)) {
        return false;
    }
    if (member) {
        /* A Char, a Boolean or an enumeration's value: its ordinal moved, then checked. */
        compileLValue(arg, chunk, line);
        writeBytecodeChunk(chunk, DUP, line);
        writeBytecodeChunk(chunk, GET_INDIRECT, line);
        emitPascalCastBuiltin(chunk, "ord", 1, line);
        if (delta) compileRValue(delta, chunk, getLine(delta));
        else emitConstant(chunk, addIntConstant(chunk, 1), line);
        writeBytecodeChunk(chunk, is_inc ? ADD : SUBTRACT, line);
        emitPascalRange(first, last, 0, chunk, line);
        if (arg->var_type == TYPE_CHAR) emitPascalCastBuiltin(chunk, "chr", 1, line);
        writeBytecodeChunk(chunk, SET_INDIRECT, line); /* a number is the member's or the Boolean's ordinal there */
        return true;
    }
    compileLValue(arg, chunk, line);
    writeBytecodeChunk(chunk, DUP, line);
    writeBytecodeChunk(chunk, GET_INDIRECT, line);
    if (delta) {
        compileRValue(delta, chunk, getLine(delta));
    } else {
        emitConstant(chunk, addIntConstant(chunk, 1), line);
    }
    bool q = (node->pas_checks & PSCAL_LEXER_CHECK_OVERFLOW) && pascalIs64BitInt(arg);
    if (q) emitPascalQArith(chunk, is_inc ? 0 : 1, line);
    else writeBytecodeChunk(chunk, is_inc ? ADD : SUBTRACT, line);
    if (node->pas_checks & PSCAL_LEXER_CHECK_RANGE) {
        long long lo = 0, hi = 0;
        int kind = 0;
        if (pascalStoreRange(arg->type_def, arg->var_type, &lo, &hi, &kind) && kind != 2) {
            emitPascalRange(lo, hi, kind, chunk, line);
        }
    }
    writeBytecodeChunk(chunk, SET_INDIRECT, line);
    return true;
}

// Inc(x) / Dec(x) where x is an Integer or Int64 local of the routine being
// compiled: INC_LOCAL / DEC_LOCAL instead of the address and a CALL_BUILTIN_PROC
// to the inc/dec builtin. For those two types the opcode and the builtin do the
// same thing (one add, narrowed by SET_INT_VALUE) except on Int64 overflow
// under {$Q+}, so a program that turns overflow checks on keeps the call.
// Off under -O0, and whenever the argument does not compile to exactly one
// GET_LOCAL_ADDRESS (a VAR parameter, a captured variable, a field of a
// `with`): then the normal path compiles the call.
static bool compileIncDecLocalDirect(AST* node, BytecodeChunk* chunk, int line) {
    if (gPscalOptDisabled || !frontendIsPascal() || !current_function_compiler ||
        !node || !node->token || !node->token->value || node->left || node->child_count != 1) {
        return false;
    }
    const char* name = node->token->value;
    bool is_inc = strcasecmp(name, "inc") == 0;
    if (!is_inc && strcasecmp(name, "dec") != 0) {
        return false;
    }
    AST* arg = node->children[0];
    if (!arg || arg->type != AST_VARIABLE || arg->left || !arg->token || !arg->token->value ||
        (arg->var_type != TYPE_INT32 && arg->var_type != TYPE_INT64)) {
        return false;
    }
    if ((node->pas_checks & (PSCAL_LEXER_CHECK_OVERFLOW | PSCAL_LEXER_CHECK_RANGE)) ||
        !isBuiltin(name) || findReadOnlyLoopControlTarget(arg)) {
        return false;
    }
    // A routine of the program's own named Inc or Dec is called instead.
    char lower[MAX_SYMBOL_LENGTH];
    strncpy(lower, name, sizeof(lower) - 1);
    lower[sizeof(lower) - 1] = '\0';
    toLowerString(lower);
    if (lookupProcedure(lower)) {
        return false;
    }
    if (current_compilation_unit_name) {
        char qualified[MAX_SYMBOL_LENGTH * 2 + 2];
        snprintf(qualified, sizeof(qualified), "%s.%s", current_compilation_unit_name, lower);
        toLowerString(qualified);
        if (lookupProcedure(qualified)) {
            return false;
        }
    }
    int start = chunk->count;
    bool had_error = compiler_had_error;
    compileLValue(arg, chunk, line);
    if (compiler_had_error != had_error || chunk->count != start + 2 ||
        chunk->code[start] != GET_LOCAL_ADDRESS) {
        chunk->count = start;
        compiler_had_error = had_error;
        return false;
    }
    chunk->code[start] = is_inc ? INC_LOCAL : DEC_LOCAL;
    return true;
}

/* Pascal's {$I+} (on unless switched off, as in Free Pascal): a call of an
 * I/O routine that sets IOResult is followed by __pas_iocheck, which ends
 * the program with the error (or raises EInOutError in a try) instead of
 * leaving it in IOResult. Under {$I-} the error waits in IOResult. Only the
 * routines themselves: a program's own Close or Reset is not checked. */
static bool pascalIoCheckedCall(AST* node) {
    if (!node || !frontendIsPascal() || !(node->pas_checks & PSCAL_LEXER_CHECK_IO)) return false;
    switch (node->type) {
        case AST_WRITE: case AST_WRITELN:
        /* Writes to standard output too, as in Free Pascal: after
         * Close(Output) a Writeln is I/O error 103. */
        case AST_READ: case AST_READLN:
            return true;
        case AST_PROCEDURE_CALL: break;
        default: return false;
    }
    if (!node->token || !node->token->value) return false;
    static const char* const kIoRoutines[] = {
        "reset", "rewrite", "append", "close", "rename", "erase", "seek",
        "filepos", "filesize", "blockread", "blockwrite", "write", "writeln",
        "read", "readln", "readstr", "mkdir", "chdir", "rmdir", "eof", "eoln", "seekeof", "seekeoln", NULL
    };
    const char* name = node->token->value;
    bool listed = false;
    for (int i = 0; kIoRoutines[i]; i++) {
        if (strcasecmp(name, kIoRoutines[i]) == 0) { listed = true; break; }
    }
    if (!listed) return false;
    char lower[16];
    size_t n = strlen(name);
    if (n >= sizeof(lower)) return false;
    for (size_t i = 0; i <= n; i++) lower[i] = (char)tolower((unsigned char)name[i]);
    return !lookupProcedure(lower) && isBuiltin(name);
}

/* Pascal {$R+} under {$H+}: `string` is an AnsiString, whose characters run
 * from 1 to its length, so s[0] or s[i] past the length is a range error
 * (under {$H-} s is a ShortString: s[0] is its length, and positions up to
 * its size are its buffer). __pas_ansi_index, just before the indexing
 * instruction, has the VM check that index so. */
static void pascalEmitAnsiIndexCheck(AST* node, BytecodeChunk* chunk, int line) {
    if (!node || !frontendIsPascal()) return;
    const unsigned char want = PSCAL_LEXER_CHECK_RANGE | PSCAL_LEXER_LONG_STRINGS;
    if ((node->pas_checks & want) != want) return;
    emitBuiltinProcedureCall(chunk, "__pas_ansi_index", 0, line);
}

/* C's switch (AST_CASE_C_SWITCH): the value is compared with each label in turn, which picks
 * where to enter the bodies, and those follow one another, each running on into the next. */
static void compileCSwitch(AST* node, BytecodeChunk* chunk, int line) {
    int branches = node->child_count;
    int* entry_jumps = (int*)malloc(sizeof(int) * (size_t)(branches > 0 ? branches : 1));
    if (!entry_jumps) {
        fprintf(stderr, "%s: Compiler error: memory allocation failed for a switch.\n", pscalLineName(line));
        compiler_had_error = true;
        return;
    }
    if (!startLoop(-1)) return;
    loop_stack[loop_depth].is_switch = true;

    compileRValue(node->left, chunk, line);
    int default_branch = -1;
    for (int i = 0; i < branches; i++) {
        AST* branch = node->children[i];
        entry_jumps[i] = -1;
        if (!branch || !branch->left) {
            if (branch) default_branch = i;
            continue;
        }
        int label_line = getLine(branch->left) > 0 ? getLine(branch->left) : line;
        writeBytecodeChunk(chunk, DUP, label_line);
        compileRValue(branch->left, chunk, label_line);
        writeBytecodeChunk(chunk, EQUAL, label_line);
        writeBytecodeChunk(chunk, JUMP_IF_FALSE, label_line);
        int next_label = chunk->count;
        emitInt32(chunk, 0xFFFFFFFF, label_line);
        writeBytecodeChunk(chunk, POP, label_line);
        writeBytecodeChunk(chunk, JUMP, label_line);
        entry_jumps[i] = chunk->count;
        emitInt32(chunk, 0xFFFFFFFF, label_line);
        patchInt32(chunk, next_label, (uint32_t)(chunk->count - (next_label + 4)));
    }
    writeBytecodeChunk(chunk, POP, line);
    if (default_branch >= 0) {
        writeBytecodeChunk(chunk, JUMP, line);
        entry_jumps[default_branch] = chunk->count;
        emitInt32(chunk, 0xFFFFFFFF, line);
    } else {
        addBreakJump(chunk, line);
    }

    for (int i = 0; i < branches; i++) {
        if (entry_jumps[i] >= 0) {
            patchInt32(chunk, entry_jumps[i], (uint32_t)(chunk->count - (entry_jumps[i] + 4)));
        }
        AST* body = node->children[i] ? node->children[i]->right : NULL;
        if (body) compileStatement(body, chunk, getLine(body));
    }
    free(entry_jumps);
    patchBreaks(chunk);
    endLoop();
}

/* The operator of a compound assignment `target op= value`, from its token; false for `=`. */
static bool compoundAssignOpcode(const AST* node, OpCode* out) {
    if (!node->token) return false;
    switch (node->token->type) {
        case TOKEN_PLUS:    *out = ADD; return true;
        case TOKEN_MINUS:   *out = SUBTRACT; return true;
        case TOKEN_MUL:     *out = MULTIPLY; return true;
        case TOKEN_SLASH:   *out = DIVIDE; return true;
        case TOKEN_INT_DIV: *out = INT_DIV; return true;
        case TOKEN_MOD:     *out = MOD; return true;
        case TOKEN_AND:     *out = AND; return true;
        case TOKEN_OR:      *out = OR; return true;
        case TOKEN_XOR:     *out = XOR; return true;
        case TOKEN_SHL:     *out = SHL; return true;
        case TOKEN_SHR:     *out = SHR; return true;
        default: return false;
    }
}

/* A compound assignment's two operands: [addr] on the stack becomes [value there, right side]. */
static void compileCompoundOperands(AST* node, AST* rvalue, BytecodeChunk* chunk, int line) {
    if (node->i_val != AST_ASSIGN_RIGHT_FIRST) {
        writeBytecodeChunk(chunk, GET_INDIRECT, line);
        compileRValue(rvalue, chunk, getLine(rvalue));
        return;
    }
    compileRValue(rvalue, chunk, getLine(rvalue)); // [addr, rhs]
    writeBytecodeChunk(chunk, SWAP, line);         // [rhs, addr]
    writeBytecodeChunk(chunk, GET_INDIRECT, line); // [rhs, value]
    writeBytecodeChunk(chunk, SWAP, line);         // [value, rhs]
}

static void compileStatementBody(AST* node, BytecodeChunk* chunk, int current_line_approx);
static void compileStatement(AST* node, BytecodeChunk* chunk, int current_line_approx) {
    if (pscalStackLow()) {
        reportNestedTooDeeply(node && getLine(node) > 0 ? getLine(node) : current_line_approx);
        return;
    }
    compileStatementBody(node, chunk, current_line_approx);
    if (pascalIoCheckedCall(node)) {
        int line = getLine(node);
        emitBuiltinProcedureCall(chunk, "__pas_iocheck", 0, line > 0 ? line : current_line_approx);
    }
}

static void compileStatementBody(AST* node, BytecodeChunk* chunk, int current_line_approx) {
    if (!node) return;
    int line = getLine(node);
    if (line <= 0) line = current_line_approx;

    switch (node->type) {
        case AST_NOOP:
            break;
        case AST_RETURN: { // its children, if any, run once the value is known: each closes a try that it leaves
            if (inline_routine_active) {
                if (node->left) {
                    AST* func_decl = (current_function_compiler && current_function_compiler->function_symbol)
                                         ? current_function_compiler->function_symbol->type_def
                                         : NULL;
                    AST* return_type = NULL;
                    if (func_decl && func_decl->type == AST_FUNCTION_DECL) {
                        return_type = func_decl->right;
                    }
                    if (return_type && isEmptyArrayLiteral(node->left)) {
                        emitEmptyArrayLiteralForType(return_type, chunk, getLine(node->left));
                    } else {
                        compileRValue(node->left, chunk, getLine(node->left));
                    }
                    maybeAutoBoxInterfaceForType(return_type, node->left, chunk, getLine(node->left), true, false);
                    if (inline_routine_result_slot != -1) {
                        noteLocalSlotUse(current_function_compiler, inline_routine_result_slot);
                        emitLocalOp(chunk, SET_LOCAL, inline_routine_result_slot, line);
                    } else {
                        writeBytecodeChunk(chunk, POP, line);
                    }
                }
                int jump_to_end = chunk->count;
                writeBytecodeChunk(chunk, JUMP, line);
                emitInt32(chunk, 0xFFFFFFFF, line);
                recordInlineRoutineExitJump(jump_to_end);
                break;
            }
            if (node->left) {
                AST* func_decl = (current_function_compiler && current_function_compiler->function_symbol)
                                     ? current_function_compiler->function_symbol->type_def
                                     : NULL;
                AST* return_type = NULL;
                if (func_decl && func_decl->type == AST_FUNCTION_DECL) {
                    return_type = func_decl->right;
                }
                if (return_type && isEmptyArrayLiteral(node->left)) {
                    emitEmptyArrayLiteralForType(return_type, chunk, getLine(node->left));
                } else {
                    compileRValue(node->left, chunk, getLine(node->left));
                }
                maybeAutoBoxInterfaceForType(return_type, node->left, chunk, getLine(node->left), true, false);
            }
            for (int i = 0; i < node->child_count; i++) compileStatement(node->children[i], chunk, line);
            writeBytecodeChunk(chunk, RETURN, line);
            break;
        }
        case AST_LABEL: {
            if (node->token) {
                defineLabel(node->token, chunk, line);
            }
            if (node->left) {
                compileStatement(node->left, chunk, getLine(node->left));
            }
            break;
        }
        case AST_LABEL_DECL:
            break;
        case AST_GOTO: {
            compileGotoStatement(node, chunk, line);
            break;
        }
        case AST_CONTINUE: {
            addContinueJump(chunk, line);
            break;
        }
        case AST_BREAK: {
            addBreakJump(chunk, line);
            break;
        }
        case AST_THREAD_SPAWN: {
            compileRValue(node, chunk, line);
            writeBytecodeChunk(chunk, POP, line);
            break;
        }
        case AST_THREAD_JOIN: {
            if (node->left) {
                compileRValue(node->left, chunk, getLine(node->left));
            }
            writeBytecodeChunk(chunk, THREAD_JOIN, line);
            break;
        }
        case AST_EXPR_STMT: {
            if (node->left) {
                if (node->left->type == AST_PROCEDURE_CALL ||
                    node->left->type == AST_WRITE ||
                    node->left->type == AST_WRITELN) {
                    // Compile as a statement to avoid treating procedures as R-values
                    compileNode(node->left, chunk, getLine(node->left));
                } else {
                    compileRValue(node->left, chunk, getLine(node->left));
                    writeBytecodeChunk(chunk, POP, line);
                }
            }
            break;
        }
        case AST_VAR_DECL: {
            if (current_function_compiler != NULL) {
                registerVarDeclLocals(node, true);
            }
            /*
             * After registering locals (if any), delegate to compileNode so that
             * type-specific initialization opcodes (e.g. INIT_LOCAL_ARRAY) and
             * per-variable initializers are emitted for each declared variable.
             * This ensures both global and local variables receive proper
             * backing storage and zeroing before first use.
             */
            compileNode(node, chunk, line);
            break;
        }
        case AST_CONST_DECL: {
            // Local constant declarations do not emit bytecode but must be recorded
            // in the local symbol table so they can be referenced in subsequent
            // expressions within the same scope.
            if (current_function_compiler != NULL && node->token) {
                unsigned mistakes = gConstantMistakes;
                AST *type_node = node->right ? node->right : node->left;
                AST *actual_type_def_node = type_node;
                if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE &&
                    actual_type_def_node->token) {
                    AST *resolved = lookupTypeChain(actual_type_def_node->token->value);
                    if (resolved) actual_type_def_node = resolved;
                }

                // Fixed-size array constants (e.g. `const int xs[3] = [1,2,3];`)
                // must be materialised from the array literal. evaluateCompileTimeValue
                // does not handle AST_ARRAY_LITERAL and would yield a VOID value,
                // leaving the local const symbol unindexable at runtime. Mirror the
                // array-building logic used by the AST_CONST_DECL path in compileNode.
                Value const_val;
                if (node->left && (((node->left->type == AST_ARRAY_LITERAL || node->var_type == TYPE_ARRAY) &&
                                    pascalArrayLiteralNeedsBuilder(actual_type_def_node)) ||
                                   pascalCharArrayFromString(actual_type_def_node, node->left))) {
                    if (!buildPascalArrayLiteral(actual_type_def_node, node->left, getLine(node), &const_val)) {
                        const_val = makeVoid();
                        gConstantMistakes++;
                    }
                } else if (node->var_type == TYPE_ARRAY && node->left &&
                    node->left->type == AST_ARRAY_LITERAL &&
                    !arrayLiteralRequiresRuntimeInit(node->left) &&
                    makeArrayForLiteral(actual_type_def_node, node->left, &const_val)) {
                    if (!populateCompileTimeArrayLiteral(&const_val, node->left, getLine(node->left))) {
                        freeValue(&const_val);
                        break;
                    }
                } else {
                    // Falls here for non-array consts, and also (since the
                    // branch above now excludes it) for an array literal
                    // with a non-constant element -- evaluateCompileTimeValue
                    // does not handle AST_ARRAY_LITERAL, so this yields
                    // TYPE_VOID and the check below reports it instead of
                    // silently storing a void element (pscal-core#4).
                    const_val = constDeclValue(node);
                }

                if (!constantHasValue(node, &const_val, mistakes)) {
                    freeValue(&const_val);
                    break;
                }

                Symbol *sym = insertLocalSymbol(node->token->value,
                                                const_val.type,
                                                actual_type_def_node ? actual_type_def_node : type_node,
                                                false);
                if (sym && sym->value) {
                    freeValue(sym->value);
                    *(sym->value) = makeCopyOfValue(&const_val);
                    sym->is_const = true;
                }
                freeValue(&const_val);
            } else if (frontendIsRea() && inTopLevelBlockScope()) {
                compileNode(node, chunk, line);
            }
            break;
        }
        case AST_TYPE_DECL: {
            /*
             * Type declarations are compile-time declarations. They should not
             * fall through to the generic statement warning path when they
             * appear inside Aether-generated compound blocks.
             */
            compileNode(node, chunk, line);
            break;
        }
        case AST_FUNCTION_DECL:
        case AST_PROCEDURE_DECL: {
            /*
             * Aether-generated code can place helper declarations inside a
             * compound scope. Reuse the normal declaration compiler path
             * instead of warning on them as unknown statements.
             */
            compileNode(node, chunk, line);
            break;
        }
        case AST_WRITELN: {
            int argCount = node->child_count;
            int hasFileArg = (argCount > 0 && node->children[0] && node->children[0]->var_type == TYPE_FILE) ? 1 : 0;
            int payloadStart = hasFileArg ? 1 : 0;
            const int kWriteChunk = pascalWriteNeedsArgOrder(node, payloadStart) ? 1 : 12;
            int payloadCount = argCount - payloadStart;
            pascalCheckWriteArgs(node, payloadStart, line);

            if (payloadCount <= kWriteChunk) {
                Value nl = makeInt(1);
                int nlidx = addConstantToChunk(chunk, &nl);
                freeValue(&nl);
                emitConstant(chunk, nlidx, line);
                for (int i = 0; i < argCount; i++) {
                    compileRValue(node->children[i], chunk, getLine(node->children[i]));
                }
                emitBuiltinProcedureCall(chunk, "write", (uint8_t)(argCount + 1), line);
            } else {
                int emitted = 0;
                while (emitted < payloadCount) {
                    int take = payloadCount - emitted;
                    if (take > kWriteChunk) take = kWriteChunk;

                    Value flags = makeInt((emitted + take >= payloadCount) ? VM_WRITE_FLAG_NEWLINE : 0);
                    int flidx = addConstantToChunk(chunk, &flags);
                    freeValue(&flags);
                    emitConstant(chunk, flidx, line);

                    int callArgs = 1;
                    if (hasFileArg) {
                        compileRValue(node->children[0], chunk, getLine(node->children[0]));
                        callArgs++;
                    }
                    for (int i = 0; i < take; i++) {
                        AST *argNode = node->children[payloadStart + emitted + i];
                        compileRValue(argNode, chunk, getLine(argNode));
                        callArgs++;
                    }
                    emitBuiltinProcedureCall(chunk, "write", (uint8_t)callArgs, line);
                    emitted += take;
                }
            }
            break;
        }
        case AST_WHILE: {
            if (!startLoop(chunk->count)) break;

            int loopStart = chunk->count;
            // In WHILE, 'continue' jumps to re-evaluate the condition. C's for keeps its step
            // in `extra`, and there 'continue' jumps to the step, which follows the body.
            if (!node->extra) loop_stack[loop_depth].continue_target = loopStart;

            pascalTakesValue("the condition", TYPE_BOOLEAN, node->left, line);
            compileRValue(node->left, chunk, line);

            writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
            int exitJumpOffset = chunk->count;
            emitInt32(chunk, 0xFFFFFFFF, line);

            compileStatement(node->right, chunk, getLine(node->right));

            if (node->extra) {
                patchContinuesTo(chunk, chunk->count);
                compileStatement(node->extra, chunk, getLine(node->extra));
            } else {
                // All 'continue' statements in the body should jump to loopStart to re-evaluate condition
                patchContinuesTo(chunk, loopStart);
            }

            writeBytecodeChunk(chunk, JUMP, line);
            int backwardJumpOffset = loopStart - (chunk->count + 4);
            emitInt32(chunk, (uint32_t)backwardJumpOffset, line);

            patchInt32(chunk, exitJumpOffset, (uint32_t)(chunk->count - (exitJumpOffset + 4)));

            patchBreaks(chunk); // <<< MODIFIED: Patch any breaks inside the loop
            endLoop(); // <<< MODIFIED: End loop context
            break;
        }
        case AST_CASE: {
            int line = getLine(node);
            if (line <= 0) line = current_line_approx;

            if (node->i_val == AST_CASE_C_SWITCH) {
                compileCSwitch(node, chunk, line);
                break;
            }

            // 1. Compile the main expression to be tested. Its value is now on the stack.
            compileRValue(node->left, chunk, line);

            int *end_jumps = NULL;
            int end_jumps_count = 0;
            int fallthrough_jump = -1;

            // 2. Iterate through each CASE branch
            for (int i = 0; i < node->child_count; i++) {
                AST* branch = node->children[i];
                if (!branch || branch->type != AST_CASE_BRANCH) continue;

                if (fallthrough_jump != -1) {
                    patchInt32(chunk, fallthrough_jump, chunk->count - (fallthrough_jump + 4));
                    fallthrough_jump = -1;
                }

                AST* labels_node = branch->left;
                AST** labels_to_check = &labels_node;
                int num_labels = 1;
                if (labels_node->type == AST_COMPOUND) {
                    labels_to_check = labels_node->children;
                    num_labels = labels_node->child_count;
                }

                bool share_branch_body = (num_labels > 1);
                int* match_jumps = NULL;
                int match_jumps_count = 0;

                // 3. For each label within the current branch.
                for (int j = 0; j < num_labels; j++) {
                    AST* label = labels_to_check[j];

                    writeBytecodeChunk(chunk, DUP, line);

                    if (label->type == AST_SUBRANGE) {
                        // Logic for range: (case_val >= lower) AND (case_val <= upper)
                        // This is a more direct and correct translation.

                        // Comparisons pop b then a and compute a OP b, so the
                        // case value must sit BELOW the bound on the stack.

                        // Check lower bound
                        writeBytecodeChunk(chunk, DUP, line);                   // Stack: [case, case, case]
                        compileRValue(label->left, chunk, getLine(label));      // Stack: [case, case, case, lower]
                        writeBytecodeChunk(chunk, GREATER_EQUAL, line);          // Stack: [case, case, bool1]

                        // Check upper bound
                        writeBytecodeChunk(chunk, SWAP, line);                   // Stack: [case, bool1, case]
                        compileRValue(label->right, chunk, getLine(label));     // Stack: [case, bool1, case, upper]
                        writeBytecodeChunk(chunk, LESS_EQUAL, line);           // Stack: [case, bool1, bool2]

                        // Combine the two boolean results
                        writeBytecodeChunk(chunk, AND, line);                    // Stack: [case, final_bool]

                    } else {
                        // For single labels
                        compileRValue(label, chunk, getLine(label));
                        writeBytecodeChunk(chunk, EQUAL, line);                  // Stack: [case, bool]
                    }

                    // If the comparison is false, skip the branch body.
                    int false_jump = chunk->count;
                    writeBytecodeChunk(chunk, JUMP_IF_FALSE, line); emitInt32(chunk, 0xFFFFFFFF, line);

                    // When the label matches, pop the case value.
                    writeBytecodeChunk(chunk, POP, line);

                    if (share_branch_body) {
                        // For multi-label branches, jump to the shared branch body.
                        int match_jump = chunk->count;
                        writeBytecodeChunk(chunk, JUMP, line); emitInt32(chunk, 0xFFFFFFFF, line);

                        compilerAppendJump(&match_jumps, &match_jumps_count, match_jump);

                        // Patch the false jump to point to the next label check.
                        patchInt32(chunk, false_jump + 1, chunk->count - (false_jump + 5));
                        fallthrough_jump = false_jump + 1;
                        continue;
                    }

                    // Single-label branches emit their body inline like the original implementation.
                    compileStatement(branch->right, chunk, getLine(branch->right));

                    // After body, jump to the end of the CASE.
                    compilerAppendJump(&end_jumps, &end_jumps_count, chunk->count);
                    writeBytecodeChunk(chunk, JUMP, line); emitInt32(chunk, 0xFFFFFFFF, line);

                    // Patch the false jump to point to the next label / branch.
                    patchInt32(chunk, false_jump + 1, chunk->count - (false_jump + 5));
                    fallthrough_jump = false_jump + 1;

                    // Move to the next CASE branch.
                    goto next_branch;
                }

                if (share_branch_body) {
                    int branch_body_start = chunk->count;
                    for (int j = 0; j < match_jumps_count; j++) {
                        patchInt32(chunk, match_jumps[j] + 1, branch_body_start - (match_jumps[j] + 5));
                    }
                    if (match_jumps) free(match_jumps);

                    compileStatement(branch->right, chunk, getLine(branch->right));

                    // After body, jump to the end of the CASE.
                    compilerAppendJump(&end_jumps, &end_jumps_count, chunk->count);
                    writeBytecodeChunk(chunk, JUMP, line); emitInt32(chunk, 0xFFFFFFFF, line);
                }

            next_branch:;
            }

            // After all branches, if an 'else' exists, compile it.
            if (fallthrough_jump != -1) {
                patchInt32(chunk, fallthrough_jump, chunk->count - (fallthrough_jump + 4));
            }
            writeBytecodeChunk(chunk, POP, line); // Pop the case value if no branch was taken.

            if (node->extra) {
                compileStatement(node->extra, chunk, getLine(node->extra));
            }

            // End of the CASE. Patch all jumps from successful branches to here.
            for (int i = 0; i < end_jumps_count; i++) {
                patchInt32(chunk, end_jumps[i] + 1, chunk->count - (end_jumps[i] + 5));
            }
            if (end_jumps) free(end_jumps);

            break;
        }
        case AST_REPEAT: {
            if (!startLoop(chunk->count)) break;
            int loopStart = chunk->count;

            if (node->left) {
                compileStatement(node->left, chunk, getLine(node->left));
            }

            // In REPEAT..UNTIL, 'continue' jumps to the condition check point (here)
            patchContinuesTo(chunk, chunk->count);

            if (node->right) {
                pascalTakesValue("the condition", TYPE_BOOLEAN, node->right, getLine(node->right));
                compileRValue(node->right, chunk, getLine(node->right));
            } else {
                int falseConstIdx = addBooleanConstant(chunk, false);
                emitConstant(chunk, falseConstIdx, line);
            }

            writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
            int backward_jump_offset = loopStart - (chunk->count + 4);
            emitInt32(chunk, (uint32_t)backward_jump_offset, line);

            patchBreaks(chunk); // <<< MODIFIED
            endLoop(); // <<< MODIFIED
            break;
        }
        case AST_READ: {
            int line = getLine(node);

            int var_start_index = 0;
            // If first argument is a file variable, compile as R-value
            if (node->child_count > 0 && node->children[0]->var_type == TYPE_FILE) {
                compileRValue(node->children[0], chunk, getLine(node->children[0]));
                var_start_index = 1;
            }

            // Remaining arguments are destinations (L-values)
            for (int i = var_start_index; i < node->child_count; i++) {
                AST* arg_node = node->children[i];
                compileVarArgument(arg_node, chunk, getLine(arg_node), true);
            }

            // Call built-in 'read'
            emitBuiltinProcedureCall(chunk, "read", (uint8_t)node->child_count, line);
            break;
        }
        case AST_READLN: {
            int line = getLine(node);
            
            int var_start_index = 0;
            // Check if the first argument is a file variable. We can guess based on its type,
            // which the annotation pass should have set on the AST node.
            if (node->child_count > 0 && node->children[0]->var_type == TYPE_FILE) {
                // If the first arg is a file, compile it as an R-Value.
                compileRValue(node->children[0], chunk, getLine(node->children[0]));
                var_start_index = 1; // The rest of the args are variables to read into.
            }

            // Compile all subsequent arguments as L-Values (addresses).
            for (int i = var_start_index; i < node->child_count; i++) {
                AST* arg_node = node->children[i];
                compileVarArgument(arg_node, chunk, getLine(arg_node), true);
            }

            // Call the built-in `readln` procedure.
            emitBuiltinProcedureCall(chunk, "readln", (uint8_t)node->child_count, line);
            break;
        }
        case AST_WRITE: {
            int argCount = node->child_count;
            int hasFileArg = (argCount > 0 && node->children[0] && node->children[0]->var_type == TYPE_FILE) ? 1 : 0;
            int payloadStart = hasFileArg ? 1 : 0;
            const int kWriteChunk = pascalWriteNeedsArgOrder(node, payloadStart) ? 1 : 12;
            int payloadCount = argCount - payloadStart;
            pascalCheckWriteArgs(node, payloadStart, line);

            if (payloadCount <= kWriteChunk) {
                Value nl = makeInt(0);
                int nlidx = addConstantToChunk(chunk, &nl);
                freeValue(&nl);
                emitConstant(chunk, nlidx, line);
                for (int i = 0; i < argCount; i++) {
                    compileRValue(node->children[i], chunk, getLine(node->children[i]));
                }
                emitBuiltinProcedureCall(chunk, "write", (uint8_t)(argCount + 1), line);
            } else {
                int emitted = 0;
                while (emitted < payloadCount) {
                    int take = payloadCount - emitted;
                    if (take > kWriteChunk) take = kWriteChunk;

                    Value flags = makeInt(0);
                    int flidx = addConstantToChunk(chunk, &flags);
                    freeValue(&flags);
                    emitConstant(chunk, flidx, line);

                    int callArgs = 1;
                    if (hasFileArg) {
                        compileRValue(node->children[0], chunk, getLine(node->children[0]));
                        callArgs++;
                    }
                    for (int i = 0; i < take; i++) {
                        AST *argNode = node->children[payloadStart + emitted + i];
                        compileRValue(argNode, chunk, getLine(argNode));
                        callArgs++;
                    }
                    emitBuiltinProcedureCall(chunk, "write", (uint8_t)callArgs, line);
                    emitted += take;
                }
            }
            break;
        }
        case AST_ASSIGN: {
            AST* lvalue = node->left;
            AST* rvalue = node->right;
            const LoopControlTarget* read_only_target = findReadOnlyLoopControlTarget(lvalue);

            if (read_only_target) {
                reportReadOnlyLoopControlError(line, read_only_target, "assign to");
                break;
            }

            if (frontendIsPascal() && rvalue && rvalue->type == AST_NIL && lvalue &&
                lvalue->var_type == TYPE_ARRAY) {
                /* a := nil on a dynamic array empties it, as SetLength(a, 0)
                 * does; storing a nil value lost the array's element type
                 * and a later SetLength(a, n) refused the target. */
                AST* td = lvalue->type_def;
                for (int hops = 0; td && hops < 16; hops++) {
                    if (td->type == AST_TYPE_DECL && td->left) td = td->left;
                    else if (td->type == AST_TYPE_REFERENCE && td->right && td->right != td) td = td->right;
                    else if ((td->type == AST_TYPE_REFERENCE || td->type == AST_VARIABLE) && td->token &&
                             td->token->value && lookupType(td->token->value) &&
                             lookupType(td->token->value) != td) td = lookupType(td->token->value);
                    else break;
                }
                if (td && td->type == AST_ARRAY_TYPE && td->child_count == 0) {
                    Token* st = newToken(TOKEN_IDENTIFIER, "setlength", line, 0);
                    Token* zt = newToken(TOKEN_INTEGER_CONST, "0", line, 0);
                    AST* call = newASTNode(AST_PROCEDURE_CALL, st);
                    AST* zero = newASTNode(AST_NUMBER, zt);
                    freeToken(st);
                    freeToken(zt);
                    zero->i_val = 0;
                    setTypeAST(zero, TYPE_INTEGER);
                    addChild(call, copyAST(lvalue));
                    addChild(call, zero);
                    call->parent = node->parent;
                    compileStatement(call, chunk, line);
                    call->parent = NULL;
                    freeAST(call);
                    break;
                }
            }

            if (isIntlikeType(lvalue->var_type) && isIntlikeType(rvalue->var_type)) {
                /* A WideChar target holds any code point, so a Char or a
                 * small integer widens into it. */
                int lrank = lvalue->var_type == TYPE_WIDECHAR ? 32 : intTypeRank(lvalue->var_type);
                int rrank = intTypeRank(rvalue->var_type);
                /* Free Pascal and C compilers say nothing here by default: an
                 * ordinary FPC program compiles without this line. */
                if (rrank > lrank && !frontendHasMachineArithmetic() &&
                    !constantFitsInIntType(rvalue, lvalue->var_type)) {
                    fprintf(stderr, "%s: Compiler warning: assigning %s to %s may lose precision.\n",
                            pscalLineName(line), varTypeToString(rvalue->var_type), varTypeToString(lvalue->var_type));
                }
            }

            if (rvalue && !pascalTakesValue("the variable assigned to", lvalue->var_type, rvalue, line)) break;

            OpCode compound_op;
            if (compoundAssignOpcode(node, &compound_op)) {
                int lvalue_start = chunk->count;
                compileLValue(lvalue, chunk, getLine(lvalue));
                // A plain local or global cell (its address one
                // GET_LOCAL_ADDRESS or GET_GSLOT_ADDRESS): take the address
                // again for the store instead of keeping a copy of it on the
                // stack across the right-hand side, so the VM runs both ends
                // without a pointer object (its borrowed-address read and its
                // fused address-SWAP-SET_INDIRECT store).
                int lvalue_len = chunk->count - lvalue_start;
                bool cell_lvalue = !gPscalOptDisabled &&
                    ((lvalue_len == 2 && chunk->code[lvalue_start] == GET_LOCAL_ADDRESS) ||
                     (lvalue_len == 3 && chunk->code[lvalue_start] == GET_GSLOT_ADDRESS));
                uint8_t lvalue_code[3] = {0, 0, 0};
                if (cell_lvalue) {
                    memcpy(lvalue_code, &chunk->code[lvalue_start], (size_t)lvalue_len);
                } else {
                    writeBytecodeChunk(chunk, DUP, line);
                }
                compileCompoundOperands(node, rvalue, chunk, line);
                writeBytecodeChunk(chunk, (uint8_t)compound_op, line);
                if (pascalRangeChecked(node)) {
                    emitPascalRangeCheck(lvalue->type_def, lvalue->var_type, node, chunk, line);
                }
                if (cell_lvalue) {
                    for (int i = 0; i < lvalue_len; i++) {
                        writeBytecodeChunk(chunk, lvalue_code[i], line);
                    }
                    writeBytecodeChunk(chunk, SWAP, line);
                }
                writeBytecodeChunk(chunk, SET_INDIRECT, line);
            } else {
                if (lvalue->var_type == TYPE_ARRAY &&
                    rvalue && rvalue->type == AST_ARRAY_LITERAL &&
                    rvalue->child_count == 0) {
                    emitEmptyArrayLiteralForType(lvalue->type_def, chunk, getLine(rvalue));
                } else {
                    compileRValue(rvalue, chunk, getLine(rvalue));
                    if (pascalRangeChecked(node)) {
                        AST* checkType = lvalue->type_def;
                        /* `F := x` inside function F stores the result, whose
                         * type is the function's (a subrange is checked as
                         * for `Result := x`). */
                        if (!checkType && lvalue->type == AST_VARIABLE && lvalue->token &&
                            lvalue->token->value && current_function_compiler &&
                            current_function_compiler->returns_value &&
                            current_function_compiler->name &&
                            strcasecmp(lvalue->token->value, current_function_compiler->name) == 0 &&
                            current_function_compiler->function_symbol &&
                            current_function_compiler->function_symbol->type_def &&
                            current_function_compiler->function_symbol->type_def->type == AST_FUNCTION_DECL) {
                            checkType = current_function_compiler->function_symbol->type_def->right;
                        }
                        emitPascalRangeCheck(checkType, lvalue->var_type, rvalue, chunk, line);
                    }
                    /* Pascal PChar conversions: p := 'text' / p := s points p
                     * at the characters; s := p takes them up to the #0. */
                    if (frontendIsPascal() && rvalue) {
                        if (lvalue->var_type == TYPE_POINTER && pascalIsPCharExpr(lvalue) &&
                            pascalIsPCharSource(rvalue)) {
                            emitPascalToPChar(chunk, rvalue, line);
                        } else if ((lvalue->var_type == TYPE_STRING || lvalue->var_type == TYPE_UNICODE_STRING) &&
                                   pascalIsPCharExpr(rvalue)) {
                            emitPascalCastBuiltin(chunk, "__pas_pchar_to_string", 1, line);
                        }
                    }
                }
                maybeAutoBoxInterfaceForExpression(lvalue, rvalue, chunk, line, false);

                if (current_function_compiler && current_function_compiler->returns_value &&
                    current_function_compiler->name && lvalue->type == AST_VARIABLE &&
                    lvalue->token && lvalue->token->value &&
                    isCurrentFunctionResultIdentifier(current_function_compiler, lvalue->token->value)) {

                    int return_slot = resolveFunctionResultLocal(current_function_compiler);
                    if (return_slot != -1 && pascalResultIsRoutine(current_function_compiler)) {
                        /* A routine's address is a number, which nil can follow: as in a variable of the type. */
                        noteLocalSlotUse(current_function_compiler, return_slot);
                        emitLocalOp(chunk, GET_LOCAL_ADDRESS, return_slot, line);
                        writeBytecodeChunk(chunk, SWAP, line);
                        writeBytecodeChunk(chunk, SET_INDIRECT, line);
                    } else if (return_slot != -1) {
                        noteLocalSlotUse(current_function_compiler, return_slot);
                        emitLocalOp(chunk, SET_LOCAL, return_slot, line);
                        // The POP instruction that was here has been removed.
                    } else {
                        fprintf(stderr, "%s: Compiler internal error: could not resolve slot for function return value '%s'.\n", pscalLineName(line), pscalPlainName(current_function_compiler->name));
                        compiler_had_error = true;
                    }
                } else {
                    int store_line = getLine(lvalue);
                    if (!emitDirectStoreForVariable(lvalue, chunk, store_line)) {
                        compileLValue(lvalue, chunk, store_line);
                        writeBytecodeChunk(chunk, SWAP, line);
                        writeBytecodeChunk(chunk, SET_INDIRECT, line);
                    }
                }
            }
            break;
        }
        case AST_FOR_TO:
        case AST_FOR_DOWNTO: {
            bool is_downto = node->type == AST_FOR_DOWNTO;
            AST* var_node = node->children[0];
            AST* inline_decl = node->child_count > 1 ? node->children[1] : NULL;
            AST* start_node = node->left;
            AST* end_node = node->right;
            AST* body_node = node->extra;
            bool enters_scope = inline_decl && current_function_compiler != NULL;
            SymbolEnvSnapshot scope_snapshot;
            int starting_local = -1;

            if (enters_scope) {
                compilerBeginScope(current_function_compiler);
                starting_local = current_function_compiler->local_count;
                saveLocalEnv(&scope_snapshot);
                compileNode(inline_decl, chunk, getLine(inline_decl));
            }

            if (!validateForLoopControlTarget(var_node, line)) {
                if (enters_scope) {
                    for (int i = current_function_compiler->local_count - 1; i >= starting_local; i--) {
                        if (current_function_compiler->locals[i].name) {
                            free(current_function_compiler->locals[i].name);
                            current_function_compiler->locals[i].name = NULL;
                        }
                    }
                    current_function_compiler->local_count = starting_local;
                    compilerEndScope(current_function_compiler);
                    restoreLocalEnv(&scope_snapshot);
                }
                break;
            }

            if (!validateLoopBodyReadOnlyWrites(body_node, var_node)) {
                if (enters_scope) {
                    for (int i = current_function_compiler->local_count - 1; i >= starting_local; i--) {
                        if (current_function_compiler->locals[i].name) {
                            free(current_function_compiler->locals[i].name);
                            current_function_compiler->locals[i].name = NULL;
                        }
                    }
                    current_function_compiler->local_count = starting_local;
                    compilerEndScope(current_function_compiler);
                    restoreLocalEnv(&scope_snapshot);
                }
                break;
            }

            if (frontendIsPascal()) {
                // Free Pascal's loop: the bounds are evaluated once, a loop
                // that runs no times leaves the variable as it was, and one
                // that runs to its bound leaves it at the bound (break and
                // exit leave it where they were). Under {$R+} a bound outside
                // the variable's type is an error, once the loop runs.
                bool checked = pascalRangeChecked(node);
                pascalTakesValue("the loop's first value", var_node->var_type, start_node, getLine(start_node));
                pascalTakesValue("the loop's last value", var_node->var_type, end_node, getLine(end_node));
                pascalWarnConstantArgRange(var_node->type_def, start_node, getLine(start_node));
                pascalWarnConstantArgRange(var_node->type_def, end_node, getLine(end_node));
                compileRValue(start_node, chunk, getLine(start_node));
                if (!checked) forBoundInType(var_node, start_node, is_downto, chunk, line);
                ForBound bound;
                if (!forBoundSetup(&bound, var_node, end_node, is_downto, checked, chunk, line)) {
                    bound.mode = 0;
                    bound.end_node = end_node;
                }
                writeBytecodeChunk(chunk, DUP, line);
                forBoundLoad(&bound, chunk, line);
                writeBytecodeChunk(chunk, is_downto ? GREATER_EQUAL : LESS_EQUAL, line);
                writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
                int noPassJump = chunk->count;
                emitInt32(chunk, 0xFFFFFFFF, line);
                if (checked) emitPascalRangeCheck(var_node->type_def, var_node->var_type, start_node, chunk, line);
                if (checked && emitPascalRangeCheck(var_node->type_def, var_node->var_type, end_node, NULL, line)) {
                    forBoundLoad(&bound, chunk, line);
                    emitPascalRangeCheck(var_node->type_def, var_node->var_type, end_node, chunk, line);
                    writeBytecodeChunk(chunk, POP, line);
                }
                compileLoopControlStore(var_node, chunk, line);

                if (!startLoop(-1)) break;
                bool pushed_target = pushLoopControlTarget(var_node);
                int body_start = chunk->count;
                compileStatement(body_node, chunk, getLine(body_node));

                // The step: leave at the bound, before stepping past it
                // (which also never wraps a variable at its type's end).
                loop_stack[loop_depth].continue_target = chunk->count;
                patchContinuesTo(chunk, chunk->count);
                compileRValue(var_node, chunk, getLine(var_node));
                forBoundLoad(&bound, chunk, line);
                writeBytecodeChunk(chunk, is_downto ? GREATER : LESS, line);
                writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
                int doneJump = chunk->count;
                emitInt32(chunk, 0xFFFFFFFF, line);
                compileRValue(var_node, chunk, getLine(var_node));
                emitConstant(chunk, addIntConstant(chunk, 1), line);
                writeBytecodeChunk(chunk, is_downto ? SUBTRACT : ADD, line);
                compileLoopControlStore(var_node, chunk, line);
                writeBytecodeChunk(chunk, JUMP, line);
                emitInt32(chunk, (uint32_t)(body_start - (chunk->count + 4)), line);

                // No pass: drop the start value the test kept.
                patchInt32(chunk, noPassJump, (uint32_t)(chunk->count - (noPassJump + 4)));
                writeBytecodeChunk(chunk, POP, line);

                patchInt32(chunk, doneJump, (uint32_t)(chunk->count - (doneJump + 4)));
                patchBreaks(chunk);
                if (pushed_target) {
                    popLoopControlTarget();
                }
                endLoop();
                forBoundRelease(&bound);
                if (enters_scope) {
                    for (int i = current_function_compiler->local_count - 1; i >= starting_local; i--) {
                        if (current_function_compiler->locals[i].name) {
                            free(current_function_compiler->locals[i].name);
                            current_function_compiler->locals[i].name = NULL;
                        }
                    }
                    current_function_compiler->local_count = starting_local;
                    compilerEndScope(current_function_compiler);
                    restoreLocalEnv(&scope_snapshot);
                }
                break;
            }

            // 1. Initial assignment of the loop variable
            compileRValue(start_node, chunk, getLine(start_node));
            compileLoopControlStore(var_node, chunk, line);

            // 2. Setup loop context for handling 'break'
            if (!startLoop(-1)) break; // Start address is not needed for FOR loop's break handling
            bool pushed_loop_target = pushLoopControlTarget(var_node);

            // 3. Enter the loop only if start <= end (>= for downto).
            compileRValue(var_node, chunk, getLine(var_node));
            compileRValue(end_node, chunk, getLine(end_node));
            writeBytecodeChunk(chunk, is_downto ? GREATER_EQUAL : LESS_EQUAL, line);
            writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
            int entryExitJump = chunk->count;
            emitInt32(chunk, 0xFFFFFFFF, line);

            int bodyStart = chunk->count;

            // 4. Compile the loop body
            compileStatement(body_node, chunk, getLine(body_node));

            // 5. The post step. Any 'continue' in the body lands here, not at
            // the entry check. It leaves once the variable has reached the
            // bound, before stepping it: stepping first and then comparing
            // with `<=` never ended a loop to the type's last value
            // (`for b := 250 to 255` on a byte, `for i := ... to maxint`),
            // since the step wrapped or overflowed instead of passing it.
            // `var < end` before the step is `var + 1 <= end` after it, so
            // every other loop runs as before, a bound the body changes
            // included.
            loop_stack[loop_depth].continue_target = chunk->count;
            patchContinuesTo(chunk, chunk->count);
            compileRValue(var_node, chunk, getLine(var_node));
            compileRValue(end_node, chunk, getLine(end_node));
            writeBytecodeChunk(chunk, is_downto ? GREATER : LESS, line);
            writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
            int stepExitJump = chunk->count;
            emitInt32(chunk, 0xFFFFFFFF, line);
            compileRValue(var_node, chunk, getLine(var_node));
            int one_const_idx = addIntConstant(chunk, 1);
            emitConstant(chunk, one_const_idx, line);
            writeBytecodeChunk(chunk, is_downto ? SUBTRACT : ADD, line);
            compileLoopControlStore(var_node, chunk, line);

            // 6. Jump back to the body.
            writeBytecodeChunk(chunk, JUMP, line);
            int backward_jump_offset = bodyStart - (chunk->count + 4);
            emitInt32(chunk, (uint32_t)backward_jump_offset, line);

            // 7. A loop that ran to its bound still leaves the variable one
            // past it, as stepping first always did (`for i := 1 to 3` leaves
            // i = 4), where the type can hold that value; at the type's last
            // value it stays there.
            patchInt32(chunk, stepExitJump, (uint32_t)(chunk->count - (stepExitJump + 4)));
            int limitSkipJump = -1;
            if (emitForLoopTypeLimit(var_node, is_downto, NULL, line)) {
                compileRValue(var_node, chunk, getLine(var_node));
                emitForLoopTypeLimit(var_node, is_downto, chunk, line);
                writeBytecodeChunk(chunk, is_downto ? GREATER : LESS, line);
                writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
                limitSkipJump = chunk->count;
                emitInt32(chunk, 0xFFFFFFFF, line);
            }
            compileRValue(var_node, chunk, getLine(var_node));
            emitConstant(chunk, one_const_idx, line);
            writeBytecodeChunk(chunk, is_downto ? SUBTRACT : ADD, line);
            compileLoopControlStore(var_node, chunk, line);
            if (limitSkipJump >= 0) {
                patchInt32(chunk, limitSkipJump, (uint32_t)(chunk->count - (limitSkipJump + 4)));
            }

            // 8. This is the exit point for the loop: no pass at all, or a
            // break, leaves the variable as it is.
            patchInt32(chunk, entryExitJump, (uint32_t)(chunk->count - (entryExitJump + 4)));
            
            // Patch any 'break' statements that occurred inside the loop body.
            patchBreaks(chunk);
            if (pushed_loop_target) {
                popLoopControlTarget();
            }
            endLoop();

            if (enters_scope) {
                for (int i = current_function_compiler->local_count - 1; i >= starting_local; i--) {
                    if (current_function_compiler->locals[i].name) {
                        free(current_function_compiler->locals[i].name);
                        current_function_compiler->locals[i].name = NULL;
                    }
                }
                current_function_compiler->local_count = starting_local;
                compilerEndScope(current_function_compiler);
                restoreLocalEnv(&scope_snapshot);
            }
            
            break;
        }
        case AST_IF: {
            if (!node->left || !node->right) { return; }
            pascalTakesValue("the condition", TYPE_BOOLEAN, node->left, line);
            compileRValue(node->left, chunk, line);
            int jump_to_else_or_end_addr = chunk->count;
            writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
            emitInt32(chunk, 0xFFFFFFFF, line);
            compileStatement(node->right, chunk, getLine(node->right));
            if (node->extra) {
                int jump_over_else_addr = chunk->count;
                writeBytecodeChunk(chunk, JUMP, line);
                emitInt32(chunk, 0xFFFFFFFF, line);
                uint32_t offsetToElse = (uint32_t)(chunk->count - (jump_to_else_or_end_addr + 5));
                patchInt32(chunk, jump_to_else_or_end_addr + 1, offsetToElse);
                compileStatement(node->extra, chunk, getLine(node->extra));
                uint32_t offsetToEndOfIf = (uint32_t)(chunk->count - (jump_over_else_addr + 5));
                patchInt32(chunk, jump_over_else_addr + 1, offsetToEndOfIf);
            } else {
                uint32_t offsetToEndOfThen = (uint32_t)(chunk->count - (jump_to_else_or_end_addr + 5));
                patchInt32(chunk, jump_to_else_or_end_addr + 1, offsetToEndOfThen);
            }
            break;
        }
        case AST_PROCEDURE_CALL: {
            if (compileIncDecChecked(node, chunk, line)) {
                break;
            }
            if (compileIncDecLocalDirect(node, chunk, line)) {
                break;
            }
            bool treat_as_literal = false;
            if (node->child_count == 0 && node->token && node->token->value) {
                if (node->type_def &&
                           (node->type_def->type == AST_PROC_PTR_TYPE ||
                            (node->type_def->type == AST_TYPE_REFERENCE && node->type_def->right &&
                             node->type_def->right->type == AST_PROC_PTR_TYPE))) {
                    treat_as_literal = true;
                } else if (node->parent && node->parent->type == AST_ASSIGN && node->parent->left) {
                    AST *lhs = node->parent->left;
                    AST *lhsType = lhs->type_def;
                    // Only a procedure-pointer lvalue makes a bare zero-argument
                    // name a routine reference. Any TYPE_POINTER lvalue used to
                    // count, and record-typed lvalues are TYPE_POINTER, so
                    // `r = mk();` stored mk's address instead of calling it.
                    if (lhsType && (lhsType->type == AST_PROC_PTR_TYPE ||
                                    (lhsType->type == AST_TYPE_REFERENCE && lhsType->right &&
                                     lhsType->right->type == AST_PROC_PTR_TYPE))) {
                        treat_as_literal = true;
                    }
                }
            }
            if (treat_as_literal) {
                Symbol *closure_sym = resolveProcedureSymbolInScope(node->token->value, node, gCurrentProgramRoot);
                // A parameterless function whose result is itself a
                // procedure value is called (`f := MakeFn`), as in Free
                // Pascal; `@MakeFn` takes its address.
                if (pascalRoutineReturnsProcValue(closure_sym)) {
                    closure_sym = NULL;
                }
                if (closure_sym) {
                    if (!emitClosureLiteral(closure_sym, chunk, line)) {
                        break;
                    }
                    break;
                }
            }
            if (compilePascalMoveCall(node, chunk, line, false) ||
                compileReaStringMethodCall(node, chunk, line)) {
                break;
            }
            if (compilePascalExpressionCall(node, chunk, line, false)) break;
            const char* calleeName = (node->token && node->token->value)
                                         ? node->token->value
                                         : NULL;
            const char* methodIdentifier = calleeName;
            bool isCallQualified = (node->left && node->token && node->token->value &&
                                    node->token->type == TOKEN_IDENTIFIER);
            bool usesReceiverGlobal = false;
            AST* callReceiver = isCallQualified ? node->left : NULL;
            char receiverMethodName[MAX_SYMBOL_LENGTH * 2 + 2];
            receiverMethodName[0] = '\0';
            if (!callReceiver && isCallQualified && node->child_count > 0) {
                callReceiver = node->children[0];
            }
            if (callReceiver && node->token && node->token->value) {
                buildReceiverMethodName(callReceiver, node->token->value,
                                        receiverMethodName, sizeof(receiverMethodName));
            }

            // --- NEW, MORE ROBUST LOOKUP LOGIC ---
            Symbol* proc_symbol_lookup = NULL;
            char callee_lower[MAX_SYMBOL_LENGTH];
            if (calleeName) {
                strncpy(callee_lower, calleeName, sizeof(callee_lower) - 1);
                callee_lower[sizeof(callee_lower) - 1] = '\0';
                toLowerString(callee_lower);
            } else {
                callee_lower[0] = '\0';
            }

            // Unit.Routine names the unit's routine, even when the program
            // has one of the same name.
            if (callee_lower[0] != '\0' && node->left && node->left->type == AST_VARIABLE &&
                node->left->token && node->left->token->value && !strchr(callee_lower, '.')) {
                char unit_qualified[MAX_SYMBOL_LENGTH * 2 + 2];
                snprintf(unit_qualified, sizeof(unit_qualified), "%s.%s",
                         node->left->token->value, callee_lower);
                toLowerString(unit_qualified);
                if (!lookupGlobalSymbol(node->left->token->value) &&
                    !lookupLocalSymbol(node->left->token->value)) {
                    proc_symbol_lookup = lookupProcedure(unit_qualified);
                }
            }
            // r.Method(...) is the record's method even when a routine of the
            // same name exists.
            if (!proc_symbol_lookup && node->left && receiverMethodName[0] != '\0') {
                proc_symbol_lookup = lookupProcedure(receiverMethodName);
            }
            // First, try direct (unqualified) lookup
            if (!proc_symbol_lookup && callee_lower[0] != '\0') {
                proc_symbol_lookup = lookupProcedure(callee_lower);
            }

            // If it fails and we are inside a unit, try a qualified lookup
            if (!proc_symbol_lookup && current_compilation_unit_name && callee_lower[0] != '\0') {
                char qualified_name_lower[MAX_SYMBOL_LENGTH * 2 + 2];
                snprintf(qualified_name_lower, sizeof(qualified_name_lower), "%s.%s", current_compilation_unit_name, callee_lower);
                toLowerString(qualified_name_lower);
                proc_symbol_lookup = lookupProcedure(qualified_name_lower);
            }
            if (!proc_symbol_lookup && receiverMethodName[0] != '\0') {
                proc_symbol_lookup = lookupProcedure(receiverMethodName);
            }
            
            // This is the variable that will hold the symbol we actually work with.
            Symbol* proc_symbol = proc_symbol_lookup;

            // <<<< THIS IS THE CRITICAL FIX: Follow the alias to the real symbol >>>>
            if (proc_symbol && proc_symbol->is_alias) {
                proc_symbol = proc_symbol->real_symbol;
            }
            if (proc_symbol && proc_symbol->name) {
                calleeName = proc_symbol->name;   // ensure emitted call uses canonical lowercase
                methodIdentifier = proc_symbol->name;
            }

            if (!proc_symbol && callee_lower[0] != '\0') {
                const char* dot = strrchr(callee_lower, '.');
                if (dot && *(dot + 1)) {
                    Symbol* alt = lookupProcedure(dot + 1);
                    if (alt && alt->is_alias) {
                        alt = alt->real_symbol;
                    }
                    if (alt) {
                        proc_symbol = alt;
                        if (proc_symbol->name) {
                            calleeName = proc_symbol->name;
                            methodIdentifier = proc_symbol->name;
                        } else {
                            calleeName = dot + 1;
                            methodIdentifier = dot + 1;
                        }
                        if (node->child_count > 0) {
                            usesReceiverGlobal = true;
                        }
                    }
                }
            }

            bool isReceiverStyleMethod = (callReceiver && receiverMethodName[0] != '\0' &&
                                          proc_symbol && proc_symbol->name &&
                                          strcasecmp(proc_symbol->name, receiverMethodName) == 0);

            if (!calleeName) {
                calleeName = "";
            }
            /* AssignFile and CloseFile are Assign and Close, unless the
             * program declares its own (as with Printf, Mutex ... below). */
            bool ownFileRoutine = frontendIsPascal() &&
                resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot);
            if (!ownFileRoutine && strcasecmp(calleeName, "assignfile") == 0) {
                calleeName = "assign";
            } else if (!ownFileRoutine && strcasecmp(calleeName, "closefile") == 0) {
                calleeName = "close";
            }
            if (!methodIdentifier) {
                methodIdentifier = calleeName;
            }

            // Ensure the target procedure is compiled so its address is available.
            // The body lands here, mid-statement, so it must be jumped over:
            // compileDefinedFunction emits that JUMP itself only inside another
            // routine, and top-level code would otherwise run straight into it.
            if (proc_symbol && !proc_symbol->is_defined && proc_symbol->type_def &&
                !proc_symbol->type_def->is_forward_decl) {
                int jump_over_body_operand_offset = -1;
                if (current_function_compiler == NULL) {
                    writeBytecodeChunk(chunk, JUMP, line);
                    jump_over_body_operand_offset = chunk->count;
                    emitInt32(chunk, 0xFFFFFFFF, line);
                }
                compileDefinedFunction(proc_symbol->type_def, chunk,
                                      getLine(proc_symbol->type_def));
                if (jump_over_body_operand_offset >= 0) {
                    patchInt32(chunk, jump_over_body_operand_offset,
                               (uint32_t)(chunk->count - (jump_over_body_operand_offset + 4)));
                }
            }

            AST* interfaceReceiver = NULL;
            AST* interfaceType = NULL;
            int interfaceArgStart = 0;

            if (isCallQualified) {
                /* With the receiver in node->left (a.Link(b)), the first
                 * argument is an argument even when it is an interface. */
                if (node->child_count > 0 && !node->left) {
                    AST* candidate = node->children[0];
                    AST* candidateType = getInterfaceTypeFromExpression(candidate);
                    if (candidateType || candidate->var_type == TYPE_INTERFACE) {
                        interfaceReceiver = candidate;
                        interfaceType = candidateType;
                        interfaceArgStart = 1;
                    }
                }
                if (!interfaceReceiver && node->left) {
                    AST* candidateType = getInterfaceTypeFromExpression(node->left);
                    if (candidateType || node->left->var_type == TYPE_INTERFACE) {
                        interfaceReceiver = node->left;
                        interfaceType = candidateType;
                        interfaceArgStart = 0;

                        if (node->child_count > 0) {
                            AST* firstChild = node->children[0];
                            if (firstChild == interfaceReceiver ||
                                (firstChild && firstChild->type == AST_FIELD_ACCESS &&
                                 firstChild->left == interfaceReceiver)) {
                                interfaceArgStart = 1;
                            }
                        }
                    }
                }
            }
            if (!interfaceType && interfaceReceiver) {
                interfaceType = getInterfaceTypeFromExpression(interfaceReceiver);
            }

            bool isVirtualMethod = (isCallQualified && callReceiver && node->i_val == 0 &&
                                    proc_symbol && proc_symbol->type_def &&
                                    proc_symbol->type_def->is_virtual &&
                                    interfaceReceiver == NULL);
            bool isInterfaceDispatch = (isCallQualified && interfaceReceiver != NULL);
            if (isReceiverStyleMethod && !isVirtualMethod && !isInterfaceDispatch) {
                /*
                 * Receiver-style helpers collected from top-level declarations
                 * carry the receiver as an explicit leading parameter, so the
                 * receiver flows through the normal argument list. A true class
                 * method instead reads the hidden `myself` global and does not
                 * list the receiver among its parameters; route the receiver to
                 * `myself` only for that case. (Forcing one convention for both
                 * regressed the other: see receiverIsExplicitMethodParam.)
                 */
                usesReceiverGlobal = !receiverIsExplicitMethodParam(proc_symbol, node, callReceiver);
            }

            bool receiverInFirstChild = firstChildIsReceiver(node, callReceiver);
            int receiver_offset = (usesReceiverGlobal && receiverInFirstChild) ? 1 : 0;

            if (frontendIsRea() && !proc_symbol && node->child_count > 0 && node->children[0]) {
                AST* recv = node->children[0];
                AST* tdef = recv->type_def;
                // Resolve TYPE_REFERENCE chain
                while (tdef && tdef->type == AST_TYPE_REFERENCE) tdef = tdef->right;
                const char* cls_name = NULL;
                if (tdef && tdef->token && tdef->token->value &&
                    (tdef->type == AST_TYPE_IDENTIFIER || tdef->type == AST_VARIABLE || tdef->type == AST_RECORD_TYPE)) {
                    // Prefer explicit type identifier token value
                    if (tdef->type == AST_TYPE_IDENTIFIER || tdef->type == AST_VARIABLE) {
                        cls_name = tdef->token->value;
                    } else if (recv->token && recv->token->value &&
                               (strcasecmp(recv->token->value, "myself") == 0 ||
                                strcasecmp(recv->token->value, "my") == 0) &&
                               current_function_compiler && current_function_compiler->function_symbol) {
                        // Derive from current function name 'Class.method' if available
                        const char* fname = current_function_compiler->function_symbol->name;
                        const char* dot = fname ? strchr(fname, '.') : NULL;
                        static PSCAL_THREAD_LOCAL char buf[256];
                        if (fname && dot && (dot - fname) < (int)sizeof(buf)) {
                            size_t n = (size_t)(dot - fname);
                            memcpy(buf, fname, n); buf[n] = '\0';
                            cls_name = buf;
                        }
                    }
                }
                if (cls_name && calleeName) {
                    size_t cls_len = strlen(cls_name);
                    size_t callee_len = strlen(calleeName);
                    bool alreadyQualified = false;
                    if (callee_len > cls_len &&
                        strncasecmp(calleeName, cls_name, cls_len) == 0 &&
                        calleeName[cls_len] == '.') {
                        alreadyQualified = true;
                    }

                    const char* lookup_name = calleeName;
                    char mangled[MAX_SYMBOL_LENGTH * 2 + 2];
                    if (!alreadyQualified) {
                        snprintf(mangled, sizeof(mangled), "%s.%s", cls_name, calleeName);
                        lookup_name = mangled;
                    }

                    char mangled_lower[MAX_SYMBOL_LENGTH * 2 + 2];
                    strncpy(mangled_lower, lookup_name, sizeof(mangled_lower) - 1);
                    mangled_lower[sizeof(mangled_lower) - 1] = '\0';
                    toLowerString(mangled_lower);
                    Symbol* m = lookupProcedure(mangled_lower);
                    if (m && m->is_alias) m = m->real_symbol;
                    if (m) {
                        proc_symbol = m;
                        calleeName = m->name; // use resolved name for emission
                    }
                }
            }

            /* A Pascal program's own Printf is called, not the VM's. */
            if (strcasecmp(calleeName, "printf") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot))) {
                compilePrintf(node, chunk, line);
                writeBytecodeChunk(chunk, POP, line);
                break;
            }

            if (strcasecmp(calleeName, "lock") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot))) {
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: lock expects 1 argument.\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, MUTEX_LOCK, line);
                break;
            }
            if (strcasecmp(calleeName, "unlock") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot))) {
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: unlock expects 1 argument.\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, MUTEX_UNLOCK, line);
                break;
            }
            if (strcasecmp(calleeName, "destroy") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot))) {
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: destroy expects 1 argument.\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, MUTEX_DESTROY, line);
                break;
            }
            if (strcasecmp(calleeName, "mutex") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot))) {
                if (node->child_count != 0) {
                    fprintf(stderr, "%s: Compiler Error: mutex expects no arguments.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                writeBytecodeChunk(chunk, MUTEX_CREATE, line);
                writeBytecodeChunk(chunk, POP, line);
                break;
            }
            if (strcasecmp(calleeName, "rcmutex") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(calleeName, node, gCurrentProgramRoot))) {
                if (node->child_count != 0) {
                    fprintf(stderr, "%s: Compiler Error: rcmutex expects no arguments.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                writeBytecodeChunk(chunk, RCMUTEX_CREATE, line);
                writeBytecodeChunk(chunk, POP, line);
                break;
            }

            if (!proc_symbol && frontendIsPascal() && compilePascalThreadCall(node, calleeName, chunk, line, false)) {
                break;
            }

            // A user routine that shares a builtin's name (an Aether `fn rename(xs:
            // Int[])`, a Pascal `procedure Swap`) keeps its own parameter modes:
            // the by-name VAR-parameter table below describes the builtins only.
            // Applying it to the user routine passed `rename(a)`'s array by
            // address, and the callee then failed with "SetLength expects a
            // string or dynamic array target".
            bool is_read_proc = !proc_symbol &&
                                (strcasecmp(calleeName, "read") == 0 || strcasecmp(calleeName, "readln") == 0 ||
                                 strcasecmp(calleeName, "__scanf") == 0);
            bool host_thread_helper = (strcasecmp(calleeName, "createthread") == 0 ||
                                       strcasecmp(calleeName, "waitforthread") == 0);
            bool callee_is_builtin = isBuiltin(calleeName) && !proc_symbol && !host_thread_helper;

            AST* procPtrSignature = NULL;
            AST* procPtrParams = NULL;
            if (!proc_symbol) {
                procPtrSignature = findProcPointerSignatureForCall(node);
                if (procPtrSignature && procPtrSignature->child_count > 0) {
                    procPtrParams = procPtrSignature->children[0];
                }
            }
            if (procPtrSignature) {
                is_read_proc = false;
                host_thread_helper = false;
                callee_is_builtin = false;
            }
            if (host_thread_helper && !proc_symbol) {
                /* As in an expression, with the value dropped. It had code of its own after
                 * the loop that compiles a call's arguments, which compiled them again:
                 * `WaitForThread(spawn w)` started two threads. */
                compileRValue(node, chunk, line);
                writeBytecodeChunk(chunk, POP, line);
                break;
            }

            int arg_start = receiver_offset;
            int arg_count = node->child_count - receiver_offset;
            if (arg_count < 0) arg_count = 0;

            bool param_mismatch = false;
            if (!proc_symbol && procPtrSignature) {
                const char* pointerName = NULL;
                if (node->token && node->token->value) {
                    pointerName = node->token->value;
                } else if (calleeName && calleeName[0] != '\0') {
                    pointerName = calleeName;
                } else {
                    pointerName = "<procedure pointer>";
                }

                int expected = procPtrParams ? procPtrParams->child_count : 0;
                if (arg_count != expected) {
                    fprintf(stderr,
                            "%s: Compiler Error: '%s' expects %d argument(s) but %d were provided.\n",
                            pscalLineName(line), pscalPlainName(pointerName), expected, arg_count);
                    compiler_had_error = true;
                    param_mismatch = true;
                }

                if (!param_mismatch) {
                    for (int i = 0; i < expected; i++) {
                        AST* param_node = procPtrParams ? procPtrParams->children[i] : NULL;
                        AST* arg_node = node->children[i + arg_start];
                        if (!param_node || !arg_node) {
                            continue;
                        }

                        AST* param_type = getParameterTypeAST(param_node);
                        AST* param_actual = resolveTypeAlias(param_type);
                        if (param_actual && param_actual->type == AST_PROC_PTR_TYPE) {
                            if (!validateCompilerProcPointerArgument(param_actual, arg_node)) {
                                param_mismatch = true;
                                break;
                            }
                        }
                        if (isInterfaceParameterNode(param_node, param_type)) {
                            continue;
                        }
                        bool match = typesMatch(param_type, arg_node, false) || isReaTypeParameter(param_actual) ||
                                 pascalPCharArgMatches(param_type, param_node, arg_node);
                        if (!match && frontendIsPascal() && arg_node) {
                            /* Craft(Sword) for Craft(what: TMade), TMade = Sword..Ring:
                             * a value of the enumeration a subrange is of. */
                            const char* pb = pascalEnumBaseName(param_type);
                            const char* ab = pascalEnumBaseName(arg_node->type_def);
                            if (pb && ab && strcasecmp(pb, ab) == 0) continue;
                        }
                        if (!match) {
                            /* Integer-family coercion for arguments: a value of one
                             * integer type (e.g. length()'s INTEGER == INT32) passed to
                             * a param of another (an Int == INT64) is safe -- the VM
                             * coerces integers -- and is the common f(..., length(x))
                             * pattern. Builtins already coerce; allow user calls too. */
                            {
                                AST *pa_i = resolveTypeAlias(param_type);
                                AST *aa_i = arg_node ? resolveTypeAlias(arg_node->type_def) : NULL;
                                VarType pvt_i = pa_i ? pa_i->var_type : (param_type ? param_type->var_type : TYPE_UNKNOWN);
                                VarType avt_i = aa_i ? aa_i->var_type : (arg_node ? arg_node->var_type : TYPE_UNKNOWN);
                                if (isIntlikeType(pvt_i) && isIntlikeType(avt_i)) {
                                    continue;
                                }
                            }
                            if (getInterfaceASTForParam(param_node, param_type)) {
                                continue;
                            }
                            param_actual = resolveTypeAlias(param_type);
                            AST* arg_actual   = resolveTypeAlias(arg_node->type_def);
                            if (param_actual && param_actual->var_type == TYPE_INTERFACE) {
                                continue;
                            }
                            if (param_actual && arg_actual) {
                                if (param_actual->var_type == TYPE_ARRAY && arg_actual->var_type != TYPE_ARRAY) {
                                    fprintf(stderr,
                                            "%s: Compiler Error: argument %lld to '%s' expects an array but got %s.\n",
                                            pscalLineName(line), (long long)i + 1, pscalPlainName(pointerName),
                                            varTypeToString(arg_actual->var_type));
                                } else if (param_actual->var_type != TYPE_ARRAY && arg_actual->var_type == TYPE_ARRAY) {
                                    fprintf(stderr,
                                            "%s: Compiler Error: argument %lld to '%s' expects %s but got an array.\n",
                                            pscalLineName(line), (long long)i + 1, pscalPlainName(pointerName),
                                            varTypeToString(param_actual->var_type));
                                } else if (param_actual->var_type == TYPE_ARRAY && arg_actual->var_type == TYPE_ARRAY) {
                                    AST* param_elem = resolveTypeAlias(param_actual->right);
                                    AST* arg_elem   = resolveTypeAlias(arg_actual->right);
                                    const char* exp_str = param_elem ? varTypeToString(param_elem->var_type) : "UNKNOWN";
                                    const char* got_str = arg_elem ? varTypeToString(arg_elem->var_type) : "UNKNOWN";
                                    fprintf(stderr,
                                            "%s: Compiler Error: argument %lld to '%s' expects type ARRAY OF %s but got ARRAY OF %s.\n",
                                            pscalLineName(line), (long long)i + 1, pscalPlainName(pointerName),
                                            exp_str,
                                            got_str);
                                } else {
                                    fprintf(stderr,
                                            "%s: Compiler Error: argument %lld to '%s' expects type %s but got %s.\n",
                                            pscalLineName(line), (long long)i + 1, pscalPlainName(pointerName),
                                            varTypeToString(param_actual->var_type),
                                            varTypeToString(arg_actual->var_type));
                                }
                            } else {
                                VarType expected_vt = param_actual ? param_actual->var_type : param_type->var_type;
                                VarType actual_vt   = arg_actual ? arg_actual->var_type : arg_node->var_type;
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' expects type %s but got %s.\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(pointerName),
                                        varTypeToString(expected_vt),
                                        varTypeToString(actual_vt));
                            }
                            compiler_had_error = true;
                            param_mismatch = true;
                            break;
                        }

                        if (param_node->by_ref) {
                            bool is_lvalue = (arg_node->type == AST_VARIABLE ||
                                              arg_node->type == AST_FIELD_ACCESS ||
                                              arg_node->type == AST_ARRAY_ACCESS ||
                                              arg_node->type == AST_DEREFERENCE);
                            if (!is_lvalue) {
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' must be a variable (VAR parameter).\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(pointerName));
                                compiler_had_error = true;
                                param_mismatch = true;
                                break;
                            }
                            const LoopControlTarget* read_only_target = findReadOnlyLoopControlTarget(arg_node);
                            if (read_only_target) {
                                reportReadOnlyLoopControlError(line, read_only_target, "pass as a VAR parameter");
                                param_mismatch = true;
                                break;
                            }
                        }
                    }
                }
            } else if (proc_symbol && proc_symbol->type_def) {
                int expected = proc_symbol->type_def->child_count;
                bool is_inc_dec = callee_is_builtin &&
                                   (strcasecmp(calleeName, "inc") == 0 || strcasecmp(calleeName, "dec") == 0);
                bool is_halt = callee_is_builtin && (strcasecmp(calleeName, "halt") == 0);
                if (expected == 0 && arg_count > 0) {
                    int idx = arg_start;
                    if (idx < node->child_count) {
                        AST* maybe_self = node->children[idx];
                        if (maybe_self && maybe_self->type == AST_VARIABLE &&
                            maybe_self->token && maybe_self->token->value &&
                            (strcasecmp(maybe_self->token->value, "myself") == 0 ||
                             strcasecmp(maybe_self->token->value, "my") == 0)) {
                            arg_start = idx + 1;
                            arg_count--;
                        }
                    }
                }
                if (is_inc_dec) {
                    if (!(arg_count == 1 || arg_count == 2)) {
                        fprintf(stderr, "%s: Compiler Error: '%s' expects 1 or 2 argument(s) but %d were provided.\n",
                                pscalLineName(line), pscalPlainName(calleeName), arg_count);
                        compiler_had_error = true;
                        param_mismatch = true;
                    }
                    if (!param_mismatch && arg_count >= 1) {
                        AST* loop_arg = node->children[arg_start];
                        const LoopControlTarget* read_only_target = findReadOnlyLoopControlTarget(loop_arg);
                        if (read_only_target) {
                            reportReadOnlyLoopControlError(line, read_only_target, "modify with Inc/Dec");
                            param_mismatch = true;
                        }
                    }
                } else if (is_halt) {
                    if (!(arg_count == 0 || arg_count == 1)) {
                        fprintf(stderr, "%s: Compiler Error: '%s' expects 0 or 1 argument(s) but %d were provided.\n",
                                pscalLineName(line), pscalPlainName(calleeName), arg_count);
                        compiler_had_error = true;
                        param_mismatch = true;
                    }
                } else if (arg_count != expected) {
                    fprintf(stderr, "%s: Compiler Error: '%s' expects %d argument(s) but %d were provided.\n",
                            pscalLineName(line), pscalPlainName(calleeName), expected, arg_count);
                    compiler_had_error = true;
                    param_mismatch = true;
                }

            if (!param_mismatch) {
                for (int i = 0; i < arg_count; i++) {
                    AST* param_node = proc_symbol->type_def->children[i];
                    AST* arg_node = node->children[i + arg_start];
                    if (!param_node || !arg_node) continue;

                        // VAR parameters preserve their full TYPE_ARRAY node so that
                        // structural comparisons (like array bounds) remain possible.
                    AST* param_type = getParameterTypeAST(param_node);
                    AST* param_actual = resolveTypeAlias(param_type);
                    if (param_actual && param_actual->type == AST_PROC_PTR_TYPE) {
                        if (!validateCompilerProcPointerArgument(param_actual, arg_node)) {
                            param_mismatch = true;
                            break;
                        }
                    }
                    if (isInterfaceParameterNode(param_node, param_type)) {
                        continue;
                    }
                    if (!param_node->by_ref && !callee_is_builtin) {
                        pascalWarnConstantArgRange(param_type, arg_node, line);
                    }
                    bool match = typesMatch(param_type, arg_node, callee_is_builtin) || isReaTypeParameter(param_actual) ||
                                 pascalPCharArgMatches(param_type, param_node, arg_node);
                    /* Aether: `show(quarter(p));` and `show(split(t, ","));`. A list
                     * from another call carries no declared type here, so the statement
                     * call was refused, "expects type ARRAY but got ARRAY". The front
                     * end's typed pass has judged the argument already. */
                    if (!match && frontendIsAether() && arg_node->type == AST_PROCEDURE_CALL &&
                        param_actual && param_actual->var_type == TYPE_ARRAY &&
                        !resolveTypeAlias(arg_node->type_def) &&
                        (arg_node->var_type == TYPE_ARRAY || arg_node->var_type == TYPE_VOID ||
                         arg_node->var_type == TYPE_UNKNOWN)) {
                        match = true;
                    }
                    /* The same for `show(if b { mk(1) } else { mk(2) });`: a list picked
                     * from calls or literals has no declared type either, and for
                     * `show([t[0], t]);`, whose first element has none. */
                    if (!match && frontendIsAether() &&
                        (arg_node->type == AST_TERNARY || arg_node->type == AST_ARRAY_LITERAL) &&
                        param_actual && param_actual->var_type == TYPE_ARRAY &&
                        arg_node->var_type == TYPE_ARRAY) {
                        match = true;
                    }
                    if (!match && frontendIsAether() && aetherStatementArgPasses(param_actual, arg_node)) {
                        match = true;
                    }
                    if (!match) {
                        /* Integer-family coercion for arguments (see note above): one
                         * integer type into a param of another is safe and is the common
                         * f(..., length(x)) pattern. Builtins already coerce; allow user
                         * function calls the same allowance. */
                        {
                            AST *pa_i = resolveTypeAlias(param_type);
                            AST *aa_i = arg_node ? resolveTypeAlias(arg_node->type_def) : NULL;
                            VarType pvt_i = pa_i ? pa_i->var_type : (param_type ? param_type->var_type : TYPE_UNKNOWN);
                            VarType avt_i = aa_i ? aa_i->var_type : (arg_node ? arg_node->var_type : TYPE_UNKNOWN);
                            /* widening only: a narrower int into a wider param is
                             * safe; never narrow a wider int (would truncate) --
                             * except in Pascal, which passes any integer to a
                             * narrower value parameter and converts it on the way
                             * (pascalNarrowedArgType). */
                            if (pscalIntWidthRank(avt_i) > 0 &&
                                (pscalIntWidthRank(pvt_i) >= pscalIntWidthRank(avt_i) ||
                                 (frontendIsPascal() && !param_node->by_ref && pscalIntWidthRank(pvt_i) > 0))) {
                                continue;
                            }
                        }
                        /* f(@b[k]) for a value parameter w: PWord: @ is an
                         * untyped pointer in Free Pascal (compiled as a view,
                         * compileCallArgumentRValueForParam). */
                        if (frontendIsPascal() && !param_node->by_ref && arg_node && arg_node->type == AST_ADDR_OF &&
                            pascalPointerViewType(param_type) != TYPE_UNKNOWN) {
                            continue;
                        }
                        if (getInterfaceASTForParam(param_node, param_type)) {
                            continue;
                        }
                        if (frontendIsPascal() && arg_node) {
                            /* Craft(Sword) for Craft(what: TMade), TMade = Sword..Ring. */
                            const char* pb = pascalEnumBaseName(param_type);
                            const char* ab = pascalEnumBaseName(arg_node->type_def);
                            if (pb && ab && strcasecmp(pb, ab) == 0) continue;
                        }
                        param_actual = resolveTypeAlias(param_type);
                        AST* arg_actual   = resolveTypeAlias(arg_node->type_def);
                            if (param_actual && param_actual->var_type == TYPE_INTERFACE) {
                                continue;
                            }
                            if (param_actual && arg_actual) {
                                if (param_actual->var_type == TYPE_ARRAY && arg_actual->var_type != TYPE_ARRAY) {
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' expects an array but got %s.\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(calleeName),
                                        varTypeToString(arg_actual->var_type));
                                } else if (param_actual->var_type != TYPE_ARRAY && arg_actual->var_type == TYPE_ARRAY) {
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' expects %s but got an array.\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(calleeName),
                                        varTypeToString(param_actual->var_type));
                                } else if (param_actual->var_type == TYPE_ARRAY && arg_actual->var_type == TYPE_ARRAY) {
                                    AST* param_elem = resolveTypeAlias(param_actual->right);
                                    AST* arg_elem   = resolveTypeAlias(arg_actual->right);
                                    const char* exp_str = param_elem ? varTypeToString(param_elem->var_type) : "UNKNOWN";
                                    const char* got_str = arg_elem ? varTypeToString(arg_elem->var_type) : "UNKNOWN";
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' expects type ARRAY OF %s but got ARRAY OF %s.\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(calleeName),
                                        exp_str,
                                        got_str);
                                } else if (!reportRecordArgumentMismatch(line, (long long)i + 1, calleeName,
                                                                         param_type, arg_node)) {
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' expects type %s but got %s.\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(calleeName),
                                        varTypeToString(param_actual->var_type),
                                        varTypeToString(arg_actual->var_type));
                                }
                            } else if (!reportRecordArgumentMismatch(line, (long long)i + 1, calleeName,
                                                                     param_type, arg_node)) {
                                VarType expected_vt = param_actual ? param_actual->var_type : param_type->var_type;
                                VarType actual_vt   = arg_actual ? arg_actual->var_type : arg_node->var_type;
                            fprintf(stderr,
                                    "%s: Compiler Error: argument %lld to '%s' expects type %s but got %s.\n",
                                    pscalLineName(line), (long long)i + 1, pscalPlainName(calleeName),
                                    varTypeToString(expected_vt),
                                    varTypeToString(actual_vt));
                            }
                            compiler_had_error = true;
                            param_mismatch = true;
                            break;
                        }
                        if (param_node->by_ref) {
                            bool is_lvalue = (arg_node->type == AST_VARIABLE ||
                                              arg_node->type == AST_FIELD_ACCESS ||
                                              arg_node->type == AST_ARRAY_ACCESS ||
                                              arg_node->type == AST_DEREFERENCE);
                            if (!is_lvalue) {
                                fprintf(stderr,
                                        "%s: Compiler Error: argument %lld to '%s' must be a variable (VAR parameter).\n",
                                        pscalLineName(line), (long long)i + 1, pscalPlainName(calleeName));
                                compiler_had_error = true;
                                param_mismatch = true;
                                break;
                            }
                            const LoopControlTarget* read_only_target = findReadOnlyLoopControlTarget(arg_node);
                            if (read_only_target) {
                                reportReadOnlyLoopControlError(line, read_only_target, "pass as a VAR parameter");
                                param_mismatch = true;
                                break;
                            }
                        }
                    }
                }
            }

            if (param_mismatch) {
                break;
            }

            int call_arg_count = getFormatOpenArrayExpandedArgCount(calleeName, node, receiver_offset);
            if (call_arg_count < 0) call_arg_count = 0;

            // Inline routine bodies directly when possible.
            /* Not in the main program's code: it has no frame for the
             * routine's locals ("Local slot index out of range"). */
            if (proc_symbol && proc_symbol->type_def && proc_symbol->type_def->is_inline &&
                inlineRoutineAllowed(proc_symbol)) {
                compileInlineRoutine(proc_symbol, node, chunk, line, false);
                break;
            }

            if (isVirtualMethod) {
                AST* recv = callReceiver;
                compileRValue(recv, chunk, getLine(recv));
                writeBytecodeChunk(chunk, DUP, line);
                int arg_start_index = receiverInFirstChild ? 1 : 0;
                /* The signature's first parameter is the receiver (`myself`),
                 * which is passed separately: argument i's mode is in the
                 * parameter after it, as in the interface path below. */
                int self_slots = 0;
                if (proc_symbol->type_def && proc_symbol->type_def->child_count > 0) {
                    AST* first = proc_symbol->type_def->children[0];
                    AST* firstVar = (first && first->child_count > 0) ? first->children[0] : NULL;
                    if (firstVar && firstVar->token && firstVar->token->value &&
                        strcasecmp(firstVar->token->value, "myself") == 0)
                        self_slots = 1;
                }
                for (int i = arg_start_index; i < node->child_count; i++) {
                    AST* arg_node = node->children[i];
                    bool is_var_param = false;
                    int param_index = i - arg_start_index + self_slots;
                    if (proc_symbol->type_def && param_index < proc_symbol->type_def->child_count) {
                        AST* param_node = proc_symbol->type_def->children[param_index];
                        if (param_node && param_node->by_ref) is_var_param = true;
                    }
                    if (is_var_param) {
                        compileVarArgument(arg_node, chunk, getLine(arg_node), true);
                    } else {
                        compileRValue(arg_node, chunk, getLine(arg_node));
                    }
                    writeBytecodeChunk(chunk, SWAP, line);
                }
                writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                writeBytecodeChunk(chunk, (uint8_t)0, line);
                writeBytecodeChunk(chunk, GET_INDIRECT, line);
                emitConstant(chunk, addIntConstant(chunk, proc_symbol->type_def->i_val), line);
                writeBytecodeChunk(chunk, SWAP, line);
                writeBytecodeChunk(chunk, GET_ELEMENT_ADDRESS, line);
                writeBytecodeChunk(chunk, (uint8_t)1, line);
                writeBytecodeChunk(chunk, GET_INDIRECT, line);
                writeBytecodeChunk(chunk, PROC_CALL_INDIRECT, line);
                int virtual_arg_count = node->child_count - arg_start_index + 1;
                if (virtual_arg_count < 1) virtual_arg_count = 1;
                writeBytecodeChunk(chunk, (uint8_t)virtual_arg_count, line);
                break;
            }

            if (isInterfaceDispatch) {
                const char* slotName = methodIdentifier ? methodIdentifier : calleeName;
                AST* methodSignature = (proc_symbol && proc_symbol->type_def)
                                           ? proc_symbol->type_def
                                           : NULL;

                if (!methodSignature && interfaceType) {
                    for (int i = 0; i < interfaceType->child_count; i++) {
                        AST* child = interfaceType->children[i];
                        if (!child) continue;
                        if (child->token && child->token->value &&
                            strcasecmp(child->token->value, slotName) == 0 &&
                            (child->type == AST_PROCEDURE_DECL || child->type == AST_FUNCTION_DECL)) {
                            methodSignature = child;
                            break;
                        }
                    }
                }

                int method_slot = methodSignature ? methodSignature->i_val : -1;
                if (interfaceType) {
                    int resolved_slot = ensureInterfaceMethodSlot(interfaceType, slotName);
                    if (resolved_slot >= 0) {
                        method_slot = resolved_slot;
                        if (proc_symbol && proc_symbol->type_def) {
                            proc_symbol->type_def->i_val = method_slot;
                        } else if (methodSignature) {
                            methodSignature->i_val = method_slot;
                        }
                    }
                }

                if (method_slot < 0) {
                    fprintf(stderr,
                            "%s: Compiler Error: Interface method '%s' missing slot index.\n",
                            pscalLineName(line), pscalPlainName(calleeName ? calleeName : "<anonymous>"));
                    compiler_had_error = true;
                    break;
                }

                int ifaceMyselfSaveSlot = beginMyselfSave(chunk, line);
                AST* recv = interfaceReceiver;
                compileRValue(recv, chunk, getLine(recv));
                int slotConst = addIntConstant(chunk, method_slot);
                emitConstant(chunk, slotConst, line);
                writeBytecodeChunk(chunk, CALL_HOST, line);
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_INTERFACE_LOOKUP, line);

                MethodParameter* ifaceParams = NULL;
                int ifaceParamCount = 0;
                bool haveParamMetadata = false;
                if (methodSignature &&
                    (methodSignature->type == AST_PROCEDURE_DECL ||
                     methodSignature->type == AST_FUNCTION_DECL)) {
                    if (buildMethodParameterList(methodSignature, &ifaceParams, &ifaceParamCount)) {
                        haveParamMetadata = true;
                    } else {
                        ifaceParams = NULL;
                        ifaceParamCount = 0;
                    }
                }

                for (int i = interfaceArgStart; i < node->child_count; i++) {
                    AST* arg_node = node->children[i];
                    bool is_var_param = false;
                    bool is_const_param = false;
                    AST* param_type_hint = NULL;

                    if (haveParamMetadata) {
                        int arg_index = i - interfaceArgStart;
                        if (arg_index >= 0 && arg_index < ifaceParamCount) {
                            AST* paramGroup = ifaceParams[arg_index].group;
                            if (paramGroup && paramGroup->by_ref) {
                                is_var_param = true;
                            }
                            if (paramGroup) {
                                param_type_hint = paramGroup->right ? paramGroup->right : paramGroup;
                            }
                        }
                    } else if (methodSignature) {
                        int suppliedArgs = node->child_count - interfaceArgStart;
                        int metaBase = methodSignature->child_count == suppliedArgs + 1 ? 1 : 0;
                        int meta_index = i - interfaceArgStart + metaBase;
                        if (meta_index >= 0 && meta_index < methodSignature->child_count) {
                            AST* param_node = methodSignature->children[meta_index];
                            if (param_node && param_node->by_ref) {
                                is_var_param = true;
                            }
                            if (param_node) {
                                is_const_param = param_node->is_const_param;
                                param_type_hint = param_node->type_def ? param_node->type_def
                                                                      : (param_node->right ? param_node->right : param_node);
                            }
                        }
                    }

                    if (is_var_param) {
                        const LoopControlTarget* read_only_target = findReadOnlyLoopControlTarget(arg_node);
                        if (read_only_target) {
                            if (calleeName &&
                                (strcasecmp(calleeName, "inc") == 0 || strcasecmp(calleeName, "dec") == 0)) {
                                reportReadOnlyLoopControlError(line, read_only_target, "modify with Inc/Dec");
                            } else {
                                reportReadOnlyLoopControlError(line, read_only_target, "pass as a VAR parameter");
                            }
                            break;
                        }
                        compileVarArgument(arg_node, chunk, getLine(arg_node), true);
                    } else {
                        compileCallArgumentRValueForParam(arg_node, param_type_hint, is_const_param, chunk, getLine(arg_node));
                        maybeAutoBoxInterfaceForType(param_type_hint, arg_node, chunk, getLine(arg_node), true, false);
                    }
                    writeBytecodeChunk(chunk, SWAP, line);
                }

                if (haveParamMetadata) {
                    free(ifaceParams);
                }

                writeBytecodeChunk(chunk, PROC_CALL_INDIRECT, line);
                int total_args = node->child_count - interfaceArgStart;
                if (total_args < 0) total_args = 0;
                writeBytecodeChunk(chunk, (uint8_t)total_args, line);
                endMyselfSave(chunk, ifaceMyselfSaveSlot, line);
                break;
            }

            // (Argument compilation logic remains the same...)
            /* Pascal sets the receiver after the arguments (an argument may
             * read the caller's own `myself`) and keeps the caller's value. */
            bool deferReceiverSet = usesReceiverGlobal && callReceiver && frontendIsPascal() &&
                                    proc_symbol && !callee_is_builtin;
            if (usesReceiverGlobal && callReceiver && !deferReceiverSet) {
                int myself_idx = ensureMyselfGlobalNameIndex(chunk);
                AST* recv_node = callReceiver;
                compileMethodReceiverReference(recv_node, chunk, line);
                emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, myself_idx, line);
            }

            if (isFormatOpenArrayCall(calleeName, node, receiver_offset)) {
                compileFormatOpenArrayArgs(node, chunk, receiver_offset);
            } else {
                for (int i = receiver_offset; i < node->child_count; i++) {
                    AST* arg_node = node->children[i];
                    int param_index = i - receiver_offset;
                    bool is_var_param = false;
                    bool is_const_param = false;
                    AST* param_type_hint = NULL;
                    if (is_read_proc && (param_index > 0 || (param_index == 0 && arg_node->var_type != TYPE_FILE))) {
                        is_var_param = true;
                    }
                    else if (calleeName && !proc_symbol && !procPtrSignature &&
                             builtinChangesArgument(calleeName, param_index, node->child_count - receiver_offset, arg_node)) {
                        is_var_param = true;
                    }
                    else if (!proc_symbol && procPtrParams && param_index < procPtrParams->child_count) {
                        AST* param_node = procPtrParams->children[param_index];
                        if (param_node && param_node->by_ref) {
                            is_var_param = true;
                        }
                        if (param_node) {
                            is_const_param = param_node->is_const_param;
                            param_type_hint = param_node->right ? param_node->right : param_node;
                        }
                    }
                    else if (proc_symbol && proc_symbol->type_def && param_index < proc_symbol->type_def->child_count) {
                        AST* param_node = proc_symbol->type_def->children[param_index];
                        if (param_node && param_node->by_ref) {
                            is_var_param = true;
                        }
                        if (param_node) {
                            is_const_param = param_node->is_const_param;
                            param_type_hint = param_node->type_def ? param_node->type_def
                                                                   : (param_node->right ? param_node->right : param_node);
                        }
                    }

                    if (is_var_param) {
                        compileVarArgument(arg_node, chunk, getLine(arg_node), proc_symbol || procPtrParams);
                    } else {
                        compileCallArgumentRValueForParam(arg_node, param_type_hint, is_const_param, chunk, getLine(arg_node));
                        if (!proc_symbol && !procPtrSignature) emitPascalTextArgument(calleeName, arg_node, chunk, getLine(arg_node));
                        maybeAutoBoxInterfaceForType(param_type_hint, arg_node, chunk, getLine(arg_node), true, false);
                    }
                }
            }


            int myselfSaveSlot = -1;
            if (deferReceiverSet) {
                myselfSaveSlot = beginMyselfSave(chunk, line);
                int myself_idx = ensureMyselfGlobalNameIndex(chunk);
                compileMethodReceiverReference(callReceiver, chunk, line);
                emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, myself_idx, line);
            }

            if (callee_is_builtin) {
                if (strcasecmp(calleeName, "exit") == 0) {
                    if (node->child_count > 1) {
                        fprintf(stderr, "%s: Exit accepts at most one argument.\n", pscalLineName(line));
                        compiler_had_error = true;
                        for (int i = 0; i < node->child_count; i++) {
                            writeBytecodeChunk(chunk, POP, line);
                        }
                        break;
                    }

                    int slot = inline_routine_active ? inline_routine_result_slot : -1;
                    if (!inline_routine_active && current_function_compiler) {
                        slot = resolveFunctionResultLocal(current_function_compiler);
                    }

                    if (node->child_count == 1) {
                        if (!current_function_compiler || !current_function_compiler->returns_value || slot == -1) {
                            fprintf(stderr, "%s: Exit(value) is only valid inside functions that return a value.\n", pscalLineName(line));
                            compiler_had_error = true;
                            writeBytecodeChunk(chunk, POP, line);
                            break;
                        }

                        AST* func_decl = current_function_compiler->function_symbol
                                             ? current_function_compiler->function_symbol->type_def
                                             : NULL;
                        AST* return_type = NULL;
                        if (func_decl && func_decl->type == AST_FUNCTION_DECL) {
                            return_type = func_decl->right;
                        }
                        if (return_type) pascalTakesValue("the function's result", return_type->var_type, node->children[0], line);
                        maybeAutoBoxInterfaceForType(return_type, node->children[0], chunk, getLine(node->children[0]), true, false);
                        noteLocalSlotUse(current_function_compiler, slot);
                        emitLocalOp(chunk, SET_LOCAL, slot, line);
                        if (!inline_routine_active) {
                            noteLocalSlotUse(current_function_compiler, slot);
                            emitLocalOp(chunk, GET_LOCAL, slot, line);
                        }
                    } else if (slot != -1) {
                        if (!inline_routine_active) {
                            noteLocalSlotUse(current_function_compiler, slot);
                            emitLocalOp(chunk, GET_LOCAL, slot, line);
                        }
                    }
                    if (inline_routine_active) {
                        int jump_to_end = chunk->count;
                        writeBytecodeChunk(chunk, JUMP, line);
                        emitInt32(chunk, 0xFFFFFFFF, line);
                        recordInlineRoutineExitJump(jump_to_end);
                    } else {
                        writeBytecodeChunk(chunk, EXIT, line);
                    }
                } else {
                    BuiltinRoutineType type = getBuiltinType(calleeName);
                    if (type == BUILTIN_TYPE_PROCEDURE) {
                        emitBuiltinProcedureCall(chunk, calleeName, (uint8_t)call_arg_count, line);
                    } else if (type == BUILTIN_TYPE_FUNCTION) {
                        int nameIndex = ensureBuiltinStringConstants(chunk, calleeName, NULL);
                        writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                        emitShort(chunk, (uint16_t)nameIndex, line);
                        writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);
                        writeBytecodeChunk(chunk, POP, line);
                    } else {
                        // This case handles if a name is in the isBuiltin list but not in getBuiltinType,
                        // which would be an internal inconsistency.
                        fprintf(stderr, "%s: Compiler Error: '%s' is not a recognized built-in procedure or function.\n", pscalLineName(line), pscalPlainName(calleeName));
                        compiler_had_error = true;
                    }
                }
            } else if (proc_symbol) { // If a symbol was found (either defined or forward-declared)
                captureForNestedCall(proc_symbol);
                int nameIndex = addStringConstant(chunk, calleeName);
                writeBytecodeChunk(chunk, CALL_USER_PROC, line);
                emitShort(chunk, (uint16_t)nameIndex, line);
                writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);

                // This logic for user-defined functions is already correct.
                if (proc_symbol->type != TYPE_VOID) {
                    writeBytecodeChunk(chunk, POP, line);
                }
                endMyselfSave(chunk, myselfSaveSlot, line);
            } else {
                // Indirect call through a procedure pointer expression: arguments are already on stack.
                AST calleeExpr;
                memset(&calleeExpr, 0, sizeof(AST));
                AST *exprToCompile = NULL;

                if (node->left) {
                    if (node->token) {
                        calleeExpr.type = AST_FIELD_ACCESS;
                        calleeExpr.token = node->token;
                        calleeExpr.left = node->left;
                        calleeExpr.var_type = node->var_type;
                        calleeExpr.type_def = node->type_def;
                        exprToCompile = &calleeExpr;
                    } else {
                        exprToCompile = node->left;
                    }
                } else {
                    calleeExpr.type = AST_VARIABLE;
                    calleeExpr.token = node->token;
                    calleeExpr.var_type = node->var_type;
                    calleeExpr.type_def = node->type_def;
                    exprToCompile = &calleeExpr;
                }

                if (!exprToCompile) {
                    fprintf(stderr, "%s: Compiler error: Unable to resolve procedure pointer call target.\n", pscalLineName(line));
                    compiler_had_error = true;
                    break;
                }

                AST *savedParent = NULL;
                if (exprToCompile == &calleeExpr && calleeExpr.left) {
                    savedParent = calleeExpr.left->parent;
                    calleeExpr.left->parent = &calleeExpr;
                }

                compiling_call_target = (exprToCompile == &calleeExpr && calleeExpr.type == AST_VARIABLE);
                bool errorsBefore = compiler_had_error;
                compileRValue(exprToCompile, chunk, line);
                compiling_call_target = false;
                if (!errorsBefore && compiler_had_error) {
                    if (savedParent) calleeExpr.left->parent = savedParent;
                    break;
                }

                if (savedParent) {
                    calleeExpr.left->parent = savedParent;
                }

                writeBytecodeChunk(chunk, PROC_CALL_INDIRECT, line);
                writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);
            }
            break;
        }
        case AST_COMPOUND: {
            bool enters_scope = current_function_compiler != NULL && !node->is_global_scope;
            bool enters_top_level_scope = current_function_compiler == NULL && !node->is_global_scope;
            SymbolEnvSnapshot scope_snapshot;
            int starting_local = -1;
            int top_level_mark = 0;
            if (enters_scope) {
                compilerBeginScope(current_function_compiler);
                starting_local = current_function_compiler->local_count;
                saveLocalEnv(&scope_snapshot);
            }
            if (enters_top_level_scope) {
                top_level_mark = beginTopLevelBlockScope(node);
            }
            for (int i = 0; i < node->child_count; i++) {
                if (node->children[i]) {
                    compileStatement(node->children[i], chunk, getLine(node->children[i]));
                }
            }
            if (enters_scope) {
                for (int i = current_function_compiler->local_count - 1; i >= starting_local; i--) {
                    if (current_function_compiler->locals[i].name) {
                        free(current_function_compiler->locals[i].name);
                        current_function_compiler->locals[i].name = NULL;
                    }
                }
                current_function_compiler->local_count = starting_local;
                compilerEndScope(current_function_compiler);
                restoreLocalEnv(&scope_snapshot);
            }
            if (enters_top_level_scope) {
                endTopLevelBlockScope(node, top_level_mark);
            }
            break;
        }
        case AST_USES_CLAUSE:
            // Uses clauses are processed by the REA front end and don't emit code
            break;
        default: {
            // This case should now only be hit for unhandled statement types, not expressions.
            fprintf(stderr, "%s: Compiler WARNING: Unhandled AST node type %s in compileStatement's default case.\n", pscalLineName(line), astTypeToString(node->type));
            break;
        }
    }
}

/* One argument of a `spawn` call. A VAR (by-reference) parameter gets the
 * argument's address, as an ordinary call passes it; compiling every argument
 * as an rvalue handed the thread a value where it expects an address, and the
 * callee's first access failed with "GET_INDIRECT requires an address on the
 * stack". The address is the spawning frame's slot: the front ends join every
 * thread before that frame ends (Aether's `par` lowering joins at the end of
 * the block). */
static void compileSpawnArgument(Symbol* proc_symbol, AST* call, int index, BytecodeChunk* chunk) {
    AST* arg = call->children[index];
    AST* param = (proc_symbol && proc_symbol->type_def && index < proc_symbol->type_def->child_count)
                     ? proc_symbol->type_def->children[index]
                     : NULL;
    if (param && param->by_ref) {
        compileLValue(arg, chunk, getLine(arg));
    } else {
        compileRValue(arg, chunk, getLine(arg));
    }
}

static void compileRValueBody(AST* node, BytecodeChunk* chunk, int current_line_approx);
/* FilePos(F), FileSize(F) in an expression: the {$I+} check runs after the
 * call, its result left on the stack. */
static void compileRValue(AST* node, BytecodeChunk* chunk, int current_line_approx) {
    if (pscalStackLow()) {
        reportNestedTooDeeply(node && getLine(node) > 0 ? getLine(node) : current_line_approx);
        return;
    }
    compileRValueBody(node, chunk, current_line_approx);
    if (node && node->type == AST_PROCEDURE_CALL && pascalIoCheckedCall(node)) {
        int line = getLine(node);
        emitBuiltinProcedureCall(chunk, "__pas_iocheck", 0, line > 0 ? line : current_line_approx);
    }
}

static void compileRValueBody(AST* node, BytecodeChunk* chunk, int current_line_approx) {
    if (!node) return;
    int line = getLine(node);
    if (line <= 0) line = current_line_approx;

    Token* node_token = node->token;

    switch (node->type) {
        case AST_NEW: {
            if (!node || !node->token || !node->token->value) { break; }
            const char* className = node->token->value;
            char lowerClassName[MAX_SYMBOL_LENGTH];
            strncpy(lowerClassName, className, sizeof(lowerClassName) - 1);
            lowerClassName[sizeof(lowerClassName) - 1] = '\0';
            toLowerString(lowerClassName);
            AST* classType = lookupType(lowerClassName);

            bool hasVTable = recordTypeHasVTable(classType);
            int fieldCount = getRecordFieldCount(classType) + slotsBeforeFields(classType);

            global_init_new_depth++;
            bool defer_vtable = compiling_global_var_init && global_init_new_depth == 1;

            if (fieldCount <= 0xFF) {
                writeBytecodeChunk(chunk, ALLOC_OBJECT, line);
                writeBytecodeChunk(chunk, (uint8_t)fieldCount, line);
            } else {
                writeBytecodeChunk(chunk, ALLOC_OBJECT16, line);
                emitShort(chunk, (uint16_t)fieldCount, line);
            }

            if (hasVTable) {
                if (defer_vtable) {
                    // See compileLValue(): global initialisers still require the vtable
                    // immediately so constructors can dispatch virtual calls safely.
                }
                // Store class vtable pointer into hidden __vtable field (offset 0)
                writeBytecodeChunk(chunk, DUP, line);
                writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                writeBytecodeChunk(chunk, (uint8_t)0, line);
                char vtName[512];
                snprintf(vtName, sizeof(vtName), "%s_vtable", lowerClassName);
                int vtNameIdx = addStringConstant(chunk, vtName);
                emitGlobalNameIdx(chunk, GET_GSLOT_ADDRESS, GET_GSLOT_ADDRESS, vtNameIdx, line);
                writeBytecodeChunk(chunk, SET_INDIRECT, line);
            }

            emitDefaultFieldInitializers(classType, chunk, line);
            emitArrayFieldInitializers(classType, chunk, line);

            emitConstructorCall(node, lowerClassName, chunk, line);
            // Record-literal initializer (`new T { field: value, ... }`): set the
            // named fields on the constructed object, which is left on the stack.
            emitNewFieldInitializers(node, classType, chunk, line);
            global_init_new_depth--;
            break;
        }
        case AST_TYPE_ASSERT: {
            if (!node->left || !node->right) {
                fprintf(stderr, "%s: Compiler Error: Type assertion requires an expression and a target type.\n", pscalLineName(line));
                compiler_had_error = true;
                emitConstant(chunk, addNilConstant(chunk), line);
                break;
            }

            compileRValue(node->left, chunk, getLine(node->left));

            AST* targetRef = node->right;
            AST* resolvedTarget = NULL;
            if (targetRef) {
                if (targetRef->type_def) {
                    resolvedTarget = resolveTypeAlias(targetRef->type_def);
                } else if (targetRef->right) {
                    resolvedTarget = resolveTypeAlias(targetRef->right);
                }
            }
            if (!resolvedTarget && targetRef) {
                resolvedTarget = resolveTypeAlias(targetRef);
            }

            const char* typeName = resolvedTarget ? getTypeNameFromAST(resolvedTarget) : NULL;
            if ((!typeName || !*typeName) && targetRef && targetRef->token && targetRef->token->value) {
                typeName = targetRef->token->value;
            }

            if (!typeName || !*typeName) {
                fprintf(stderr, "%s: Compiler Error: Unable to resolve target type for assertion.\n", pscalLineName(line));
                compiler_had_error = true;
                writeBytecodeChunk(chunk, POP, line);
                emitConstant(chunk, addNilConstant(chunk), line);
                break;
            }

            int typeConstIndex = addStringConstant(chunk, typeName);
            emitConstant(chunk, typeConstIndex, line);
            writeBytecodeChunk(chunk, CALL_HOST, line);
            if (node->token && node->token->type == TOKEN_IS) {
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_INTERFACE_IS, line);
            } else {
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_INTERFACE_ASSERT, line);
            }
            break;
        }
        case AST_SET: {
            if (node->child_count == 0) {
                Value empty_set = makeValueForType(TYPE_SET, NULL, NULL);
                int constIndex = addConstantToChunk(chunk, &empty_set);
                freeValue(&empty_set);
                emitConstant(chunk, constIndex, line);
                break;
            }

            {
                Value folded_set;
                if (foldConstantSetLiteral(node, &folded_set)) {
                    int constIndex = addConstantToChunk(chunk, &folded_set);
                    freeValue(&folded_set);
                    emitConstant(chunk, constIndex, line);
                    break;
                }
            }
            for (int i = 0; i < node->child_count; i++) {
                AST* member = node->children[i];
                if (member->type == AST_SUBRANGE) {
                    compileRValue(member->left, chunk, getLine(member->left));
                    compileRValue(member->right, chunk, getLine(member->right));
                    writeBytecodeChunk(chunk, MAKE_SET_RANGE, getLine(member));
                } else {
                    compileRValue(member, chunk, getLine(member));
                    writeBytecodeChunk(chunk, MAKE_SET_SINGLETON, getLine(member));
                }
                if (i > 0) {
                    writeBytecodeChunk(chunk, ADD, getLine(member));
                }
            }
            break;
        }
        case AST_RECORD_LITERAL: {
            AST *recordType = resolveTypeAlias(node->type_def);
            if (!recordType || recordType->type != AST_RECORD_TYPE) {
                fprintf(stderr, "%s: Compiler error: record constructor is missing a target record type.\n", pscalLineName(line));
                compiler_had_error = true;
                emitConstant(chunk, addNilConstant(chunk), line);
                break;
            }

            emitDefaultValue(chunk, TYPE_RECORD, recordType, line);

            for (int i = 0; i < node->child_count; i++) {
                AST *fieldAssign = node->children[i];
                if (!fieldAssign || fieldAssign->type != AST_ASSIGN ||
                    !fieldAssign->left || !fieldAssign->right ||
                    !fieldAssign->left->token || !fieldAssign->left->token->value) {
                    fprintf(stderr, "%s: Compiler error: malformed record constructor field.\n", pscalLineName(line));
                    compiler_had_error = true;
                    continue;
                }

                int nameIndex = addStringConstant(chunk, fieldAssign->left->token->value);
                emitGlobalNameIdx(chunk, GET_FIELD_ADDRESS_KEEP, GET_FIELD_ADDRESS_KEEP16, nameIndex, line);
                compileRValue(fieldAssign->right, chunk, getLine(fieldAssign->right));
                writeBytecodeChunk(chunk, SET_INDIRECT, line);
            }
            break;
        }
        case AST_ARRAY_LITERAL: {
            if (!emitArrayLiteralConstant(node, chunk, line)) {
                fprintf(stderr, "%s: Compiler error: array literal must be compile-time evaluable.\n", pscalLineName(line));
                compiler_had_error = true;
                emitConstant(chunk, addNilConstant(chunk), line);
            }
            break;
        }
        case AST_NUMBER: {
            if (!node_token || !node_token->value) { /* error */ break; }
            int constIndex;
            if (node_token->type == TOKEN_REAL_CONST && node->var_type == TYPE_FLOAT && frontendHasMachineArithmetic()) {
                Value single = makeFloat((float)atof(node_token->value));
                constIndex = addConstantToChunk(chunk, &single);
            } else if (node->var_type == TYPE_LONG_DOUBLE) {
                Value wide = makeLongDouble(strtold(node_token->value, NULL));
                constIndex = addConstantToChunk(chunk, &wide);
                freeValue(&wide);
            } else if (node_token->type == TOKEN_REAL_CONST) {
                constIndex = addRealConstant(chunk, atof(node_token->value));
            } else if (node_token->type == TOKEN_HEX_CONST) {
                unsigned long long v = strtoull(node_token->value, NULL, 16);
                constIndex = addIntConstant(chunk, (long long)v);
            } else if (node->var_type == TYPE_UINT64 && (frontendIsClike() || frontendIsRea())) {
                // C's 5UL is unsigned itself: 5UL - x and 5UL > -1 are unsigned too
                Value unsignedVal = makeUInt64(strtoull(node_token->value, NULL, 10));
                constIndex = addConstantToChunk(chunk, &unsignedVal);
            } else {
                unsigned long long big = 0;
                if (decimalLiteralAboveInt64(node_token->value, &big)) {
                    Value bigVal = makeUInt64(big);
                    constIndex = addConstantToChunk(chunk, &bigVal);
                } else {
                    constIndex = addIntConstant(chunk, atoll(node_token->value));
                }
            }
            emitConstant(chunk, constIndex, line);
            break;
        }
        case AST_FORMATTED_EXPR: {
            if (node->child_count > 0) {
                /* A width or decimals that is not a constant: children[0]
                 * is the width, children[1] the decimals (if given). */
                compileRValue(node->left, chunk, getLine(node->left));
                compileRValue(node->children[0], chunk, line);
                if (node->child_count > 1 && node->children[1]) {
                    compileRValue(node->children[1], chunk, line);
                } else {
                    emitConstant(chunk, addIntConstant(chunk, -1), line);
                }
                int nameIndex = ensureBuiltinStringConstants(chunk, "__pas_format_field", NULL);
                writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                emitShort(chunk, (uint16_t)nameIndex, line);
                writeBytecodeChunk(chunk, 3, line);
                break;
            }
            // First, compile the expression to be formatted. Its value will be on the stack.
            compileRValue(node->left, chunk, getLine(node->left));

            // Now, parse the width and precision from the token
            int width = 0, decimals = -1; // -1 indicates not specified
            if (node->token && node->token->value) {
                sscanf(node->token->value, "%d,%d", &width, &decimals);
            }

            // Emit the format opcode and its operands. FORMAT_VALUE's are
            // bytes (precision 0xFF meaning "not specified"); a width or
            // precision past them takes FORMAT_VALUE16 (`s:300` used to
            // print with width 300 & 0xFF = 44).
            /* width -1: no width at all, the text Write gives the value
             * alone (WriteStr's plain arguments); FORMAT_VALUE16 carries it
             * as 0xFFFF. A real's text differs from its `:0` text. */
            if (width < -1 || decimals < -1 || width > 0xFFFE || decimals > 0xFFFE) {
                fprintf(stderr, "%s: Compiler error: field width and precision must be between 0 and 65534.\n", pscalLineName(line));
                compiler_had_error = true;
                break;
            }
            if (width >= 0 && width <= 0xFF && decimals < 0xFF) {
                writeBytecodeChunk(chunk, FORMAT_VALUE, line);
                writeBytecodeChunk(chunk, (uint8_t)width, line);
                writeBytecodeChunk(chunk, (uint8_t)decimals, line);
            } else {
                writeBytecodeChunk(chunk, FORMAT_VALUE16, line);
                emitShort(chunk, (uint16_t)width, line);
                emitShort(chunk, (uint16_t)decimals, line);
            }
            break;
        }
        case AST_STRING: {
            if (!node_token || !node_token->value) { /* error */ break; }
            Value text = literalText(node);
            emitConstant(chunk, addConstantToChunk(chunk, &text), line);
            freeValue(&text);
            break;
        }
        case AST_NIL: {
            int constIndex = addNilConstant(chunk);
            emitConstant(chunk, constIndex, line);
            break;
        }
        case AST_ADDR_OF: {
            if (!node->left) {
                fprintf(stderr, "%s: Compiler error: '@' requires addressable operand.\n", pscalLineName(line));
                compiler_had_error = true;
                break;
            }

            // Support closure literals for procedures via @ProcName while preserving
            // regular address-of semantics for addressable l-values such as fields,
            // array elements, and dereferences.
            if (node->left->type == AST_VARIABLE && node->left->token && node->left->token->value) {
                const char* pname = node->left->token->value;
                Symbol* psym = resolveProcedureSymbolInScope(pname, node, gCurrentProgramRoot);
                /* That lookup falls back to the global symbols, where the
                 * standard files (Pascal's Input and Output, stdin...) are
                 * variables: @Input is the file's address, not a routine. */
                if (psym && psym->type == TYPE_FILE) {
                    psym = NULL;
                }
                /* Nor is a unit's variable (@DefaultFormatSettings): it is
                 * there as a global symbol, and was compiled as a routine
                 * at address 0. */
                if (psym) {
                    char lowered[MAX_SYMBOL_LENGTH];
                    snprintf(lowered, sizeof(lowered), "%s", pname);
                    toLowerString(lowered);
                    Symbol* gsym = lookupGlobalSymbol(lowered);
                    if (!lookupProcedure(lowered) && gsym && resolveSymbolAlias(gsym) == psym &&
                        !(psym->type_def && (psym->type_def->type == AST_PROCEDURE_DECL ||
                                             psym->type_def->type == AST_FUNCTION_DECL))) {
                        psym = NULL;
                    }
                }
                if (psym) {
                    if (!emitProcedureReferenceLiteral(psym, chunk, line, node)) {
                        break;
                    }
                    break;
                }
            }

            /* @a[i] may name the place just past a one-dimensional array's
             * last element in Free Pascal. Only when nothing in the index can
             * run code that takes another element address first. */
            if (frontendIsPascal() && node->left->type == AST_ARRAY_ACCESS &&
                node->left->child_count == 1 && !expressionHasCall(node->left)) {
                emitPascalCastBuiltin(chunk, "__pas_addr_one_past", 0, line);
            }
            compileLValue(node->left, chunk, line);
            emitPascalElementPointerOwner(node->left, chunk, line);
            if (pascalIsInteriorLValue(node->left)) pascal_interior_refs = true;
            break;
        }
        case AST_THREAD_SPAWN: {
            AST *call = node->left;
            if (!call || call->type != AST_PROCEDURE_CALL) {
                fprintf(stderr, "%s: Compiler error: spawn expects procedure call.\n", pscalLineName(line));
                compiler_had_error = true;
                break;
            }
            const char *calleeName = (call->token && call->token->value) ? call->token->value : NULL;
            Symbol *proc_symbol = calleeName ? resolveProcedureSymbolInScope(calleeName, call, gCurrentProgramRoot) : NULL;
            if (!proc_symbol && calleeName) {
                proc_symbol = lookupProcedure(calleeName);
            }
            // A nested target spawned by name binds its upvalues through the
            // spawning routine (vmThreadCaptureUpvaluesForJob).
            captureForNestedCall(proc_symbol);
            if (!proc_symbol || !proc_symbol->is_defined || !proc_symbol->is_body_compiled) {
                // Forward reference: the target's bytecode address isn't
                // known yet (its body compiles later in the program). Emit
                // the callee name as a string; vmHostCreateThreadAddr
                // resolves it via the procedure table at spawn time, when
                // every routine is defined.
                //
                // is_defined alone is NOT sufficient: a frontend whose prototypes
                // reach the backend as declaration nodes (Aether appends one per
                // top-level fn) sets is_defined on an empty stub, so both branches
                // below would bake in the stub's address and the spawned thread would
                // return immediately -- the branch silently doing nothing, exit 0, no
                // diagnostic. is_body_compiled is the flag that actually means
                // "bytecode_address is final". Rea and CLike never emitted prototypes
                // and Pascal's `forward` emits no stub, so all three already took this
                // path and their bytecode is unchanged.
                if (calleeName) {
                    char lowerName[MAX_SYMBOL_LENGTH];
                    strncpy(lowerName, calleeName, sizeof(lowerName) - 1);
                    lowerName[sizeof(lowerName) - 1] = '\0';
                    toLowerString(lowerName);
                    emitConstant(chunk, addStringConstant(chunk, lowerName), line);
                    for (int i = 0; i < call->child_count; i++) {
                        compileSpawnArgument(proc_symbol, call, i, chunk);
                    }
                    emitConstant(chunk, addIntConstant(chunk, call->child_count), line);
                    writeBytecodeChunk(chunk, CALL_HOST, line);
                    writeBytecodeChunk(chunk, (uint8_t)HOST_FN_CREATE_THREAD_ADDR, line);
                    break;
                }
                fprintf(stderr, "%s: Compiler error: Undefined procedure '%s' in spawn.\n", pscalLineName(line), pscalPlainName(calleeName ? calleeName : "<anonymous>"));
                compiler_had_error = true;
                break;
            }
            bool needs_closure = proc_symbol->closure_captures || proc_symbol->closure_escapes || proc_symbol->upvalue_count > 0;
            if (call->child_count == 0 && !needs_closure) {
                writeBytecodeChunk(chunk, THREAD_CREATE, line);
                emitInt32(chunk, (uint32_t)proc_symbol->bytecode_address, line);
            } else {
                // Support spawning with multiple arguments (including receiver for methods).
                // Stack layout for host: [addr, arg0, arg1, ..., argc]
                if (needs_closure) {
                    if (!emitClosureLiteral(proc_symbol, chunk, line)) {
                        break;
                    }
                } else {
                    int addrConstIndex = addAddressConstant(chunk);
                    recordAddressConstant(addrConstIndex, proc_symbol->bytecode_address);
                    emitConstantNoImmediate(chunk, addrConstIndex, line);
                }
                for (int i = 0; i < call->child_count; i++) {
                    compileSpawnArgument(proc_symbol, call, i, chunk);
                }
                emitConstant(chunk, addIntConstant(chunk, call->child_count), line);
                writeBytecodeChunk(chunk, CALL_HOST, line);
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_CREATE_THREAD_ADDR, line);
            }
            break;
        }
        case AST_DEREFERENCE: {
            // A dereference on the right-hand side means we get the value.
            // First, get the pointer value itself onto the stack by compiling the l-value.
            compileRValue(node->left, chunk, getLine(node->left));
            // Then, use GET_INDIRECT to replace the pointer with the value it points to.
            writeBytecodeChunk(chunk, GET_INDIRECT, line);
            break;
        }
        case AST_VARIABLE: {
            if (!node_token || !node_token->value) { /* error */ break; }
            const char* varName = node_token->value;

            int local_slot = -1;
            bool is_ref = false;
            if (current_function_compiler) {
                // Check if it's an assignment to the function name itself
                if (isCurrentFunctionResultIdentifier(current_function_compiler, varName)) {
                    local_slot = resolveFunctionResultLocal(current_function_compiler);
                } else {
                    local_slot = resolveLocal(current_function_compiler, varName);
                }

                if (local_slot != -1) {
                    is_ref = current_function_compiler->locals[local_slot].is_ref;
                }
                // Robust fallback for locals not yet registered in the function state.
                if (compiler_dynamic_locals && local_slot == -1 && current_function_compiler->function_symbol &&
                    current_function_compiler->function_symbol->type_def) {
                    AST* func_decl = current_function_compiler->function_symbol->type_def;
                    AST* decl_in_scope = findDeclarationInScope(varName, func_decl, node);
                    if (decl_in_scope && astNodeIsDescendant(func_decl, decl_in_scope)) {
                        addLocal(current_function_compiler, varName, line, false);
                        local_slot = current_function_compiler->local_count - 1;
                        is_ref = false;
                    }
                }
            }
            
            if (strcasecmp(varName, "break_requested") == 0) {
                // This is a special host-provided variable.
                // Instead of treating it as a global, we call a host function.
                writeBytecodeChunk(chunk, CALL_HOST, line);
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_QUIT_REQUESTED, line);
                break; // We are done compiling this node.
            }
            
            bool treat_as_local = (local_slot != -1);
            if (treat_as_local && current_function_compiler) {
                int param_count = 0;
                if (current_function_compiler->function_symbol) {
                    param_count = current_function_compiler->function_symbol->arity;
                }
                bool is_param = (local_slot < param_count);
                if (!is_param) {
                    Symbol *local_sym = lookupLocalSymbol(varName);
                    if (local_sym && !local_sym->is_local_var) {
                        treat_as_local = false;
                    }
                }
                if (treat_as_local) {
                    CompilerLocal* local = &current_function_compiler->locals[local_slot];
                    if (local->decl_node && pscalIsLineBelow(getLine(local->decl_node), line)) {
                        treat_as_local = false;
                    }
                }
            }

            if (treat_as_local) {
                DBG_PRINTF("[dbg] RV %s -> local[%d] line=%d\n", varName, local_slot, line);
                noteLocalSlotUse(current_function_compiler, local_slot);
                emitLocalOp(chunk, GET_LOCAL, local_slot, line);
                if (is_ref) writeBytecodeChunk(chunk, GET_INDIRECT, line);
            } else {
                // Check if the identifier refers to a local constant recorded in the
                // symbol table before resolving upvalues or globals. These constants do
                // not occupy a slot in the function's locals array, so `resolveLocal`
                // does not detect them.
                Symbol *local_const_sym = lookupLocalSymbol(varName);
                if (local_const_sym && local_const_sym->is_const && local_const_sym->value) {
                    emitConstant(chunk, addConstantToChunk(chunk, local_const_sym->value), line);
                } else {
                    int upvalue_slot = -1;
                    if (current_function_compiler) {
                        upvalue_slot = resolveUpvalue(current_function_compiler, varName);
                    }
                    if (upvalue_slot != -1) {
                        writeBytecodeChunk(chunk, GET_UPVALUE, line);
                        writeBytecodeChunk(chunk, (uint8_t)upvalue_slot, line);
                        // A captured VAR parameter holds the referent's
                        // address, read through as for a by-ref local.
                        if (current_function_compiler->upvalues[upvalue_slot].source_is_ref) {
                            writeBytecodeChunk(chunk, GET_INDIRECT, line);
                        }
                    } else {
                        // Check if it's a compile-time constant first.
                        Value* const_val_ptr = findCompilerConstant(varName);
                        if (const_val_ptr) {
                            emitConstant(chunk, addConstantToChunk(chunk, const_val_ptr), line);
                        } else {
                            if (emitImplicitMyselfFieldValue(chunk, line, varName)) {
                                break;
                            }
                            if (frontendIsPascal() && strcasecmp(varName, "pi") == 0 &&
                                !lookupGlobalSymbol(varName) && pascalGlobalNameUndeclared(varName, node)) {
                                /* Free Pascal's Pi, when the program declares no Pi of its own. */
                                Value piVal = makeDouble(3.14159265358979323846);
                                emitConstant(chunk, addConstantToChunk(chunk, &piVal), line);
                                break;
                            }
                            if (pascalGlobalNameUndeclared(varName, node)) {
                                fprintf(stderr, "%s: Undefined %s '%s'.\n", pscalLineName(line),
                                        compiling_call_target ? "procedure or function" : "variable",
                                        pscalPlainName(varName));
                                compiler_had_error = true;
                                break;
                            }
                            DBG_PRINTF("[dbg] RV %s -> global line=%d\n", varName, line);
                            int nameIndex = addStringConstant(chunk, topLevelBlockSlotName(varName, node));
                            emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT,
                                               nameIndex, line);
                        }
                    }
                }
            }
            break;
        }
        case AST_FIELD_ACCESS: {
            // Interface method calls generated by the Pascal front end keep the
            // qualified selector (e.g. `logger.Log`) as the first child of the
            // call expression.  When we compile that synthetic child we only
            // want the receiver value on the stack—not to treat the selector as
            // a real record field.  Otherwise the regular record lookup path
            // below fires and produces an "Unknown field" error because
            // interfaces do not expose concrete fields.
            AST* interfaceRecv = NULL;
            if (node->parent && node->parent->type == AST_PROCEDURE_CALL &&
                node->parent->child_count > 0 &&
                node->parent->children[0] == node) {
                interfaceRecv = node->parent->left;
            }
            if (!interfaceRecv && node->left) {
                interfaceRecv = node->left;
            }
            if (interfaceRecv) {
                AST* ifaceType = getInterfaceTypeFromExpression(interfaceRecv);
                if (ifaceType) {
                    compileRValue(interfaceRecv, chunk, getLine(interfaceRecv));
                    break;
                }
            }

            char qualified_name[MAX_SYMBOL_LENGTH * 2 + 2];
            Symbol* resolved_symbol = NULL;
            if (resolveUnitQualifiedGlobal(node, qualified_name, sizeof(qualified_name), &resolved_symbol)) {
                if (resolved_symbol && resolved_symbol->is_const && resolved_symbol->value) {
                    emitConstant(chunk, addConstantToChunk(chunk, resolved_symbol->value), line);
                } else {
                    int nameIndex = addStringConstant(chunk, qualified_name);
                    emitGlobalNameIdx(chunk, GET_GSLOT, GET_GSLOT,
                                       nameIndex, line);
                }
                break;
            }

            int fieldOffset = -1;
            AST* fieldRecordType = NULL;
            if (!pushFieldBaseAndResolveOffset(node, chunk, line, &fieldOffset, &fieldRecordType)) {
                break;
            }

            if (fieldRecordType && recordUsesExplicitFieldSlots(fieldRecordType) &&
                node->token && node->token->value) {
                int nameIndex = addStringConstant(chunk, node->token->value);
                emitGlobalNameIdx(chunk, LOAD_FIELD_VALUE_BY_NAME, LOAD_FIELD_VALUE_BY_NAME16,
                                   nameIndex, line);
            } else {
                if (fieldOffset <= 0xFF) {
                    writeBytecodeChunk(chunk, LOAD_FIELD_VALUE, line);
                    writeBytecodeChunk(chunk, (uint8_t)fieldOffset, line);
                } else {
                    writeBytecodeChunk(chunk, LOAD_FIELD_VALUE16, line);
                    emitShort(chunk, (uint16_t)fieldOffset, line);
                }
            }
            break;
        }
        case AST_ARRAY_ACCESS: {
            AST* nested_access = buildNestedArrayAccessChain(node);
            if (nested_access) {
                compileRValue(nested_access, chunk, line);
                freeAST(nested_access);
                break;
            }

            // This logic correctly distinguishes between accessing a string/char vs. a regular array.
            if (node->left && (isPascalStringType(node->left->var_type) || isPascalCharType(node->left->var_type))) {
                compileRValue(node->left, chunk, getLine(node->left));      // Push the string or char
                compileRValue(node->children[0], chunk, getLine(node->children[0])); // Push the index
                if (isPascalStringType(node->left->var_type)) pascalEmitAnsiIndexCheck(node, chunk, line);
                writeBytecodeChunk(chunk, GET_CHAR_FROM_STRING, line); // Use the specialized opcode
                break;
            }

            ConstArrayAccessInfo const_info;
            if (computeConstantArrayAccess(node, &const_info)) {
                bool emitted_base = false;
                AST* base_expr = const_info.base_expr;
                if (base_expr && base_expr->type == AST_VARIABLE &&
                    base_expr->token && base_expr->token->value) {
                    const char* base_name = base_expr->token->value;
                    Symbol* local_const = lookupLocalSymbol(base_name);
                    if (local_const && local_const->is_const && local_const->value) {
                        emitConstant(chunk, addConstantToChunk(chunk, local_const->value), line);
                        emitted_base = true;
                    } else {
                        Symbol* global_const = lookupGlobalSymbol(base_name);
                        if (global_const && global_const->is_const && global_const->value) {
                            emitConstant(chunk, addConstantToChunk(chunk, global_const->value), line);
                            emitted_base = true;
                        } else {
                            Value* const_val_ptr = findCompilerConstant(base_name);
                            if (const_val_ptr) {
                                emitConstant(chunk, addConstantToChunk(chunk, const_val_ptr), line);
                                emitted_base = true;
                            }
                        }
                    }
                }
                if (!emitted_base) {
                    compileArrayReadBase(base_expr, chunk, getLine(base_expr));
                }
                writeBytecodeChunk(chunk, LOAD_ELEMENT_VALUE_CONST, line);
                emitInt32(chunk, (uint32_t)const_info.offset, line);
                break;
            }

            for (int i = 0; i < node->child_count; i++) {
                pascalCheckIndex(node->children[i], line);
                compileRValue(node->children[i], chunk, getLine(node->children[i]));
            }

            AST* base = node->left;
            if (!base) {
                fprintf(stderr, "%s: Compiler error: Array access missing base expression.\n", pscalLineName(line));
                compiler_had_error = true;
                break;
            }

            compileArrayReadBase(base, chunk, line);
            writeBytecodeChunk(chunk, LOAD_ELEMENT_VALUE, line);
            writeBytecodeChunk(chunk, (uint8_t)node->child_count, line);
            break;
        }
        case AST_ASSIGN: {
            AST* lvalue = node->left;
            AST* rvalue = node->right;

            if (isIntlikeType(lvalue->var_type) && isIntlikeType(rvalue->var_type)) {
                /* A WideChar target holds any code point, so a Char or a
                 * small integer widens into it. */
                int lrank = lvalue->var_type == TYPE_WIDECHAR ? 32 : intTypeRank(lvalue->var_type);
                int rrank = intTypeRank(rvalue->var_type);
                /* Free Pascal and C compilers say nothing here by default: an
                 * ordinary FPC program compiles without this line. */
                if (rrank > lrank && !frontendHasMachineArithmetic() &&
                    !constantFitsInIntType(rvalue, lvalue->var_type)) {
                    fprintf(stderr, "%s: Compiler warning: assigning %s to %s may lose precision.\n",
                            pscalLineName(line), varTypeToString(rvalue->var_type), varTypeToString(lvalue->var_type));
                }
            }

            OpCode compound_op;
            if (compoundAssignOpcode(node, &compound_op) && node->i_val == AST_ASSIGN_VALUE_BEFORE) {
                compileLValue(lvalue, chunk, getLine(lvalue));            // stack: [addr]
                writeBytecodeChunk(chunk, DUP, line);                     // [addr, addr]
                writeBytecodeChunk(chunk, GET_INDIRECT, line);            // [addr, before]
                writeBytecodeChunk(chunk, SWAP, line);                    // [before, addr]
                writeBytecodeChunk(chunk, DUP, line);                     // [before, addr, addr]
                writeBytecodeChunk(chunk, GET_INDIRECT, line);            // [before, addr, before]
                compileRValue(rvalue, chunk, getLine(rvalue));            // [before, addr, before, rhs]
                writeBytecodeChunk(chunk, (uint8_t)compound_op, line);    // [before, addr, after]
                writeBytecodeChunk(chunk, SET_INDIRECT, line);            // [before]
            } else if (compoundAssignOpcode(node, &compound_op)) {
                // Compound assignment: evaluate LHS once and preserve result on the stack
                compileLValue(lvalue, chunk, getLine(lvalue));            // stack: [addr]
                writeBytecodeChunk(chunk, DUP, line);                     // [addr, addr]
                writeBytecodeChunk(chunk, DUP, line);                     // [addr, addr, addr]
                compileCompoundOperands(node, rvalue, chunk, line);       // [addr, addr, value, rhs]
                writeBytecodeChunk(chunk, (uint8_t)compound_op, line);
                writeBytecodeChunk(chunk, SET_INDIRECT, line);            // [addr]
                writeBytecodeChunk(chunk, GET_INDIRECT, line);            // [result]
            } else {
                if (lvalue->var_type == TYPE_ARRAY &&
                    rvalue && rvalue->type == AST_ARRAY_LITERAL &&
                    rvalue->child_count == 0) {
                    emitEmptyArrayLiteralForType(lvalue->type_def, chunk, getLine(rvalue));
                } else {
                    compileRValue(rvalue, chunk, getLine(rvalue));
                }
                maybeAutoBoxInterfaceForExpression(lvalue, rvalue, chunk, line, true);
                writeBytecodeChunk(chunk, DUP, line); // Preserve assigned value as the expression result

                if (current_function_compiler && current_function_compiler->returns_value &&
                    current_function_compiler->name && lvalue->type == AST_VARIABLE &&
                    lvalue->token && lvalue->token->value &&
                    isCurrentFunctionResultIdentifier(current_function_compiler, lvalue->token->value)) {

                    int return_slot = resolveFunctionResultLocal(current_function_compiler);
                    if (return_slot != -1) {
                        noteLocalSlotUse(current_function_compiler, return_slot);
                        emitLocalOp(chunk, SET_LOCAL, return_slot, line);
                    } else {
                        fprintf(stderr, "%s: Compiler internal error: could not resolve slot for function return value '%s'.\n", pscalLineName(line), pscalPlainName(current_function_compiler->name));
                        compiler_had_error = true;
                    }
                } else {
                    int store_line = getLine(lvalue);
                    if (!emitDirectStoreForVariable(lvalue, chunk, store_line)) {
                        compileLValue(lvalue, chunk, store_line);
                        writeBytecodeChunk(chunk, SWAP, line);
                        writeBytecodeChunk(chunk, SET_INDIRECT, line);
                    }
                }
            }
            break;
        }
        case AST_BINARY_OP: {
            OpCode ordered_op;
            if (node->i_val == AST_BINARY_RIGHT_FIRST && compoundAssignOpcode(node, &ordered_op)) {
                compileRValue(node->right, chunk, getLine(node->right));
                compileRValue(node->left, chunk, getLine(node->left));
                writeBytecodeChunk(chunk, SWAP, line);
                writeBytecodeChunk(chunk, (uint8_t)ordered_op, line);
                break;
            }
            if (frontendIsPascal() && node->i_val == 1 && node->right &&
                node->right->type == AST_PROCEDURE_CALL && node->right->child_count == 1) {
                /* BitSizeOf (the parser's 8 * SizeOf(x)) of a field of a
                 * bitpacked record or an element of a bitpacked array: the
                 * member's own bits, as in Free Pascal. */
                long long bits = pascalBitpackedMemberBits(node->right->children[0]);
                if (bits > 0) {
                    Value bv = makeInt64(bits);
                    emitConstant(chunk, addConstantToChunk(chunk, &bv), line);
                    freeValue(&bv);
                    break;
                }
            }
            if (frontendIsPascal() && node_token && node_token->type == TOKEN_SLASH &&
                pascalIsNumberLiteral(node->left) && pascalIsNumberLiteral(node->right)) {
                /* A literal divided by a literal is folded, as Free Pascal
                 * folds it; by zero it is the IEEE value (1.0/0.0 is +Inf),
                 * where a division at run time raises EZeroDivide. */
                Value folded = evaluateCompileTimeValue(node);
                if (isRealType(folded.type)) {
                    int index = addConstantToChunk(chunk, &folded);
                    freeValue(&folded);
                    emitConstant(chunk, index, line);
                    break;
                }
                freeValue(&folded);
            }
            if (frontendIsPascal() && node_token && node_token->type == TOKEN_PLUS &&
                gShortConcatInProgress != node && pascalShortConcatKind(node) == 2) {
                /* A ShortString concatenation: compile it, then cut the
                 * result to 255 characters (see pascalShortConcatKind). */
                AST* saved = gShortConcatInProgress;
                gShortConcatInProgress = node;
                compileRValue(node, chunk, line);
                gShortConcatInProgress = saved;
                emitConstant(chunk, addIntConstant(chunk, 1), line);
                emitConstant(chunk, addIntConstant(chunk, 255), line);
                int nameIndex = ensureBuiltinStringConstants(chunk, "copy", NULL);
                writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                emitShort(chunk, (uint16_t)nameIndex, line);
                writeBytecodeChunk(chunk, 3, line);
                break;
            }
            if (node_token && node_token->type == TOKEN_AND) {
                // Check annotated type to decide between bitwise and logical AND.
                // An integer left operand makes it bitwise whatever the node
                // says: an inlined body can arrive here typed Boolean.
                if (andOrIsBitwise(node)) {
                    // Bitwise AND for integer types
                    compileRValue(node->left, chunk, getLine(node->left));
                    compileRValue(node->right, chunk, getLine(node->right));
                    writeBytecodeChunk(chunk, AND, line);
                } else {
                    // Logical AND for booleans (with short-circuiting)
                    compileRValue(node->left, chunk, getLine(node->left)); // stack: [A]
                    int jump_if_false = chunk->count;
                    writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);     // Pops A. Jumps if A is false.
                    emitInt32(chunk, 0xFFFFFFFF, line);

                    // If A was true, result is B.
                    compileRValue(node->right, chunk, getLine(node->right)); // stack: [B]
                    writeBytecodeChunk(chunk, TO_BOOL, line);
                    int jump_over_false_case = chunk->count;
                    writeBytecodeChunk(chunk, JUMP, line);
                    emitInt32(chunk, 0xFFFFFFFF, line);
                    // If A was false, jump here and push 'false' as the result.
                    patchInt32(chunk, jump_if_false + 1, chunk->count - (jump_if_false + 5));
                    int false_const_idx = addBooleanConstant(chunk, false);
                    emitConstant(chunk, false_const_idx, line); // stack: [false]

                    // End of the expression for both paths.
                    patchInt32(chunk, jump_over_false_case + 1, chunk->count - (jump_over_false_case + 5));
                }
            } else if (node_token && node_token->type == TOKEN_OR) {
                // Check annotated type for bitwise vs. logical OR
                if (andOrIsBitwise(node)) {
                    // Bitwise OR for integer types
                    compileRValue(node->left, chunk, getLine(node->left));
                    compileRValue(node->right, chunk, getLine(node->right));
                    writeBytecodeChunk(chunk, OR, line);
                } else {
                    // Logical OR for booleans (with short-circuiting)
                compileRValue(node->left, chunk, getLine(node->left)); // stack: [A]
                int jump_if_false = chunk->count;
                writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);     // Pops A. Jumps if A is false.
                emitInt32(chunk, 0xFFFFFFFF, line);

                // If we get here, A was true. Stack is empty. The result must be 'true'.
                int true_const_idx = addBooleanConstant(chunk, true);
                emitConstant(chunk, true_const_idx, line);
                int jump_to_end = chunk->count;
                writeBytecodeChunk(chunk, JUMP, line);
                emitInt32(chunk, 0xFFFFFFFF, line);

                // This is where we land if A was false. Stack is empty.
                // The result of the expression is the result of B.
                patchInt32(chunk, jump_if_false + 1, chunk->count - (jump_if_false + 5));
                compileRValue(node->right, chunk, getLine(node->right));
                writeBytecodeChunk(chunk, TO_BOOL, line);

                // The end for both paths.
                patchInt32(chunk, jump_to_end + 1, chunk->count - (jump_to_end + 5));
                }
            }
            else if (node_token && node_token->type == TOKEN_XOR) {
                compileRValue(node->left, chunk, getLine(node->left));
                compileRValue(node->right, chunk, getLine(node->right));
                writeBytecodeChunk(chunk, XOR, line);
            }
            else { // Original logic for all other operators
                /* Pascal: a PChar beside a string or a Char (s + p, p = 'x')
                 * stands for its characters up to the #0. */
                bool pchar_text = frontendIsPascal() && node_token &&
                    (node_token->type == TOKEN_PLUS || node_token->type == TOKEN_EQUAL ||
                     node_token->type == TOKEN_NOT_EQUAL || node_token->type == TOKEN_LESS ||
                     node_token->type == TOKEN_GREATER || node_token->type == TOKEN_LESS_EQUAL ||
                     node_token->type == TOKEN_GREATER_EQUAL);
                bool left_text = node->left && (node->left->var_type == TYPE_STRING || node->left->var_type == TYPE_CHAR);
                bool right_text = node->right && (node->right->var_type == TYPE_STRING || node->right->var_type == TYPE_CHAR);
                compileRValue(node->left, chunk, getLine(node->left));
                if (pchar_text && right_text && pascalIsPCharExpr(node->left))
                    emitPascalCastBuiltin(chunk, "__pas_pchar_to_string", 1, line);
                compileRValue(node->right, chunk, getLine(node->right));
                if (pchar_text && (left_text || pascalIsPCharExpr(node->left)) && pascalIsPCharExpr(node->right) &&
                    !(pascalIsPCharExpr(node->left) && node_token->type != TOKEN_PLUS))
                    emitPascalCastBuiltin(chunk, "__pas_pchar_to_string", 1, line);
                if (node_token) { // node_token is the operator
                    switch (node_token->type) {
                        case TOKEN_PLUS:
                            if (pascalNeedsOverflowCheck(node, node->left, node->right)) emitPascalQArith(chunk, 0, line);
                            else writeBytecodeChunk(chunk, ADD, line);
                            break;
                        case TOKEN_MINUS:
                            if (pascalNeedsOverflowCheck(node, node->left, node->right)) emitPascalQArith(chunk, 1, line);
                            else writeBytecodeChunk(chunk, SUBTRACT, line);
                            break;
                        case TOKEN_MUL:
                            if (pascalNeedsOverflowCheck(node, node->left, node->right)) emitPascalQArith(chunk, 2, line);
                            else writeBytecodeChunk(chunk, MULTIPLY, line);
                            break;
                        case TOKEN_SLASH:         writeBytecodeChunk(chunk, DIVIDE, line); break;
                        case TOKEN_INT_DIV:
                            writeBytecodeChunk(chunk, INT_DIV, line);
                            break;
                        case TOKEN_MOD:           writeBytecodeChunk(chunk, MOD, line); break;
                        // AND and OR are now handled above
                        case TOKEN_SHL:
                        case TOKEN_SHR: {
                            /* Pascal: fpc's widths and logical shr (__pas_shift). */
                            AST *lt_node = node->left ? resolveTypeAlias(node->left->type_def) : NULL;
                            VarType lt = lt_node ? lt_node->var_type : (node->left ? node->left->var_type : TYPE_UNKNOWN);
                            if (!isIntegerFamilyType(lt) && node->left) lt = node->left->var_type;
                            /* not, and, or and xor keep their operands' width:
                             * (not QWord(0)) shl 36 shifts 64 bits. */
                            if (frontendIsPascal() && node->left && lt != TYPE_INT64 && lt != TYPE_UINT64) {
                                VarType wt = pasBitOpWidth(node->left);
                                if (wt == TYPE_INT64 || wt == TYPE_UINT64) lt = wt;
                            }
                            /* Free Pascal on a 64-bit CPU computes +, -, *, div,
                             * mod and unary minus in Int64 when both operands
                             * are narrower, so (i + j) shr 1 shifts 64 bits
                             * even when i and j are Longints. */
                            if (frontendIsPascal() && node->left && lt != TYPE_INT64 && lt != TYPE_UINT64) {
                                AST *ln = node->left;
                                TokenType lop = ln->token ? ln->token->type : TOKEN_UNKNOWN;
                                bool widened = false;
                                if (ln->type == AST_BINARY_OP &&
                                    (lop == TOKEN_PLUS || lop == TOKEN_MINUS || lop == TOKEN_MUL ||
                                     lop == TOKEN_INT_DIV || lop == TOKEN_MOD)) {
                                    widened = true;
                                } else if (ln->type == AST_UNARY_OP && lop == TOKEN_MINUS) {
                                    widened = true;
                                }
                                if (widened) {
                                    AST *a = ln->left ? resolveTypeAlias(ln->left->type_def) : NULL;
                                    AST *b = ln->right ? resolveTypeAlias(ln->right->type_def) : NULL;
                                    VarType at = a ? a->var_type : (ln->left ? ln->left->var_type : TYPE_UNKNOWN);
                                    VarType bt = b ? b->var_type : (ln->right ? ln->right->var_type : TYPE_UNKNOWN);
                                    if (at == TYPE_UINT64 || bt == TYPE_UINT64) lt = TYPE_UINT64;
                                    else if (isIntegerFamilyType(lt) && lt != TYPE_BOOLEAN) lt = TYPE_INT64;
                                }
                            }
                            /* Free Pascal folds a shift of two constants (1 shl 62)
                             * in 64 bits; only a variable operand narrows it. */
                            bool both_const = false;
                            if (frontendIsPascal()) {
                                Value cl = evaluateCompileTimeValue(node->left);
                                Value cr = evaluateCompileTimeValue(node->right);
                                both_const = IS_INTLIKE(cl) && IS_INTLIKE(cr);
                                freeValue(&cl);
                                freeValue(&cr);
                            }
                            if (frontendIsPascal() && lt != TYPE_BOOLEAN &&
                                (both_const || isIntegerFamilyType(lt) || lt == TYPE_UNKNOWN || lt == TYPE_VOID)) {
                                /* A Byte or Word shifts as a Cardinal, a ShortInt
                                 * or SmallInt as a Longint; two constants, or an
                                 * operand of no known width, in 64 bits (a
                                 * logical shift still: -16 shr 2 is
                                 * 4611686018427387900, as in Free Pascal). */
                                VarType shift_t = lt;
                                if (both_const || !isIntegerFamilyType(lt)) {
                                    shift_t = (lt == TYPE_UINT64) ? TYPE_UINT64 : TYPE_INT64;
                                }
                                if (shift_t == TYPE_BYTE || shift_t == TYPE_UINT8 || shift_t == TYPE_WORD || shift_t == TYPE_UINT16) shift_t = TYPE_UINT32;
                                else if (shift_t == TYPE_INT8 || shift_t == TYPE_INT16) shift_t = TYPE_INT32;
                                long long kind = (long long)shift_t + (node_token->type == TOKEN_SHR ? 256 : 0);
                                emitConstant(chunk, addIntConstant(chunk, kind), line);
                                emitPascalCastBuiltin(chunk, "__pas_shift", 3, line);
                            } else {
                                writeBytecodeChunk(chunk, node_token->type == TOKEN_SHL ? SHL : SHR, line);
                            }
                            break;
                        }
                        case TOKEN_EQUAL:         writeBytecodeChunk(chunk, EQUAL, line); break;
                        case TOKEN_NOT_EQUAL:     writeBytecodeChunk(chunk, NOT_EQUAL, line); break;
                        case TOKEN_LESS:          writeBytecodeChunk(chunk, LESS, line); break;
                        case TOKEN_LESS_EQUAL:    writeBytecodeChunk(chunk, LESS_EQUAL, line); break;
                        case TOKEN_GREATER:       writeBytecodeChunk(chunk, GREATER, line); break;
                        case TOKEN_GREATER_EQUAL: writeBytecodeChunk(chunk, GREATER_EQUAL, line); break;
                        case TOKEN_IN:            writeBytecodeChunk(chunk, IN, line); break;
                        default:
                            fprintf(stderr, "%s: Compiler error: Unknown binary operator %s\n", pscalLineName(line), tokenTypeToString(node_token->type));
                            compiler_had_error = true;
                            break;
                    }
                }
            }
            break;
        }
        case AST_UNARY_OP: {
            compileRValue(node->left, chunk, getLine(node->left)); // Operand
            if (node_token) { // node_token is the operator
                switch (node_token->type) {
                    case TOKEN_MINUS: writeBytecodeChunk(chunk, NEGATE, line); break;
                    case TOKEN_NOT:   writeBytecodeChunk(chunk, NOT, line);    break;
                    case TOKEN_PLUS:  break;
                    default:
                        fprintf(stderr, "%s: Compiler error: Unknown unary operator %s\n", pscalLineName(line), tokenTypeToString(node_token->type));
                        compiler_had_error = true;
                        break;
                }
            }
            break;
        }
        case AST_TERNARY: {
            if (!node->left || !node->right || !node->extra) {
                fprintf(stderr, "%s: Compiler error: Incomplete ternary expression.\n", pscalLineName(line));
                compiler_had_error = true;
                break;
            }
            compileRValue(node->left, chunk, getLine(node->left));
            int jumpToElse = chunk->count;
            writeBytecodeChunk(chunk, JUMP_IF_FALSE, line);
            emitInt32(chunk, 0xFFFFFFFF, line);

            compileRValue(node->right, chunk, getLine(node->right));
            int jumpToEnd = chunk->count;
            writeBytecodeChunk(chunk, JUMP, line);
            emitInt32(chunk, 0xFFFFFFFF, line);

            uint32_t elseOffset = (uint32_t)(chunk->count - (jumpToElse + 5));
            patchInt32(chunk, jumpToElse + 1, elseOffset);

            compileRValue(node->extra, chunk, getLine(node->extra));
            uint32_t endOffset = (uint32_t)(chunk->count - (jumpToEnd + 5));
            patchInt32(chunk, jumpToEnd + 1, endOffset);
            break;
        }
        case AST_SEQUENCE: {
            for (int i = 0; i < node->child_count; i++) compileStatement(node->children[i], chunk, getLine(node->children[i]));
            compileRValue(node->left, chunk, line);
            break;
        }
        case AST_BOOLEAN: {
            // The check for node_token is still useful for malformed ASTs,
            // though the first 'if' condition was unusual. We can simplify the check.
            if (!node_token) {
                 // This case might be hit for certain internally generated boolean values.
                 // Let's trust node->i_val. The old code did this as well.
            }

            // Use the new helper to add the boolean constant and get its index.
            // The node->i_val for booleans is 0 for false and 1 for true.
            emitConstant(chunk, addBooleanConstant(chunk, (node->i_val != 0)), line);
            break;
        }
        case AST_PROCEDURE_CALL: {
            int line = getLine(node);
            if (line <= 0) line = current_line_approx;

            /* Aether (D147): a map literal is aether_map_of(code, k1, v1, ...), and a
             * call carries at most 255 values, so a literal of 128 entries or more
             * kept only the last `n mod 128`. Build it in pieces: each call after
             * the first adds its pairs to the map the one before returned. */
            if (frontendIsAether() && node->token && node->token->value && !node->left &&
                strcmp(node->token->value, "aether_map_of") == 0 && node->child_count > 255) {
                int nameIndex = ensureBuiltinStringConstants(chunk, "aether_map_of", NULL);
                int n = node->child_count;
                int i = 0;
                int take = 255;
                while (i < n) {
                    for (int j = 0; j < take; j++) compileRValue(node->children[i + j], chunk, line);
                    writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                    emitShort(chunk, (uint16_t)nameIndex, line);
                    writeBytecodeChunk(chunk, (uint8_t)(i == 0 ? take : take + 1), line);
                    i += take;
                    take = n - i < 254 ? n - i : 254;
                }
                break;
            }

            /* [a, b, c] as a dynamic array: in pieces too, each call adding to the array before. */
            if (frontendIsPascal() && node->token && node->token->value && !node->left &&
                strcmp(node->token->value, "__pas_array") == 0) {
                emitEmptyArrayLiteralForType(node->type_def, chunk, line);
                int nameIndex = ensureBuiltinStringConstants(chunk, "__pas_array", NULL);
                for (int i = 0; i < node->child_count; i += 254) {
                    int take = node->child_count - i < 254 ? node->child_count - i : 254;
                    for (int j = 0; j < take; j++) compileRValue(node->children[i + j], chunk, line);
                    writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                    emitShort(chunk, (uint16_t)nameIndex, line);
                    writeBytecodeChunk(chunk, (uint8_t)(take + 1), line);
                }
                break;
            }
            if ((frontendIsPascal() || frontendIsClike()) && node->right && node->token && node->token->value && !node->left &&
                strcasecmp(node->token->value, "default") == 0) {
                emitDefaultValue(chunk, node->var_type, node->right, line);
                break;
            }

            const char* reaStrMethod = reaStringMethodBuiltin(node);
            if (reaStrMethod) {
                fprintf(stderr,
                        "%s: Compiler error: '%s' changes the string in place and returns nothing; "
                        "use %s() for a new string.\n",
                        pscalLineName(line), pscalPlainName(node->token->value), reaStrMethod);
                compiler_had_error = true;
                emitConstant(chunk, addNilConstant(chunk), line);
                break;
            }

            const char* sizeof_type_name = NULL;
            long long sizeof_type_bytes = 0;
            if (pascalSizeOfTypeArgument(node, &sizeof_type_name) &&
                pscalSizeOfTypeName(sizeof_type_name, &sizeof_type_bytes)) {
                Value sz = makeInt64(sizeof_type_bytes);
                emitConstant(chunk, addConstantToChunk(chunk, &sz), line);
                freeValue(&sz);
                break;
            }
            /* SizeOf(TSetType): the set type's size. */
            if (pascalSizeOfTypeArgument(node, &sizeof_type_name)) {
                char set_lower[MAX_SYMBOL_LENGTH];
                strncpy(set_lower, sizeof_type_name, sizeof(set_lower) - 1);
                set_lower[sizeof(set_lower) - 1] = '\0';
                toLowerString(set_lower);
                AST* set_td = lookupType(set_lower);
                if (!set_td) set_td = lookupType(sizeof_type_name);
                long long set_bytes = 0;
                if (set_td && pascalSetTypeSize(set_td, &set_bytes)) {
                    Value sz = makeInt64(set_bytes);
                    emitConstant(chunk, addConstantToChunk(chunk, &sz), line);
                    freeValue(&sz);
                    break;
                }
            }
            /* SizeOf of an untyped integer constant: the smallest of
             * ShortInt, Byte, SmallInt, Word, LongInt, Cardinal and Int64
             * that holds it, as in Free Pascal (SizeOf(8008) is 2). */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && strcasecmp(node->token->value, "sizeof") == 0 &&
                node->children[0] && node->children[0]->type == AST_VARIABLE &&
                node->children[0]->token && node->children[0]->token->value) {
                long long const_bytes = pascalUntypedIntConstSize(node->children[0]->token->value);
                /* A variable or typed constant of a sized integer type: that
                 * type's size (a typed constant `T: Byte = 7` held its value
                 * as a LongInt and measured 4). */
                if (const_bytes == 0) {
                    switch (node->children[0]->var_type) {
                        case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: const_bytes = 1; break;
                        case TYPE_INT16: case TYPE_UINT16: case TYPE_WORD: const_bytes = 2; break;
                        default: break;
                    }
                }
                if (const_bytes > 0) {
                    Value sz = makeInt64(const_bytes);
                    emitConstant(chunk, addConstantToChunk(chunk, &sz), line);
                    freeValue(&sz);
                    break;
                }
            }
            /* SizeOf of a variable, field or element of an integer or Char
             * subrange type: the subrange's size (1..5 is 1 byte), which
             * the value alone (held as a wider integer) does not tell. */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && strcasecmp(node->token->value, "sizeof") == 0 &&
                node->children[0] && node->children[0]->type_def &&
                (node->children[0]->type == AST_VARIABLE || node->children[0]->type == AST_FIELD_ACCESS ||
                 node->children[0]->type == AST_ARRAY_ACCESS) &&
                (isIntegerFamilyType(node->children[0]->var_type) || node->children[0]->var_type == TYPE_CHAR)) {
                long long sub_bytes = pscalPascalSubrangeSize(node->children[0]->type_def);
                if (sub_bytes > 0) {
                    Value sz = makeInt64(sub_bytes);
                    emitConstant(chunk, addConstantToChunk(chunk, &sz), line);
                    freeValue(&sz);
                    break;
                }
            }
            /* SizeOf of a set variable: its type's size (the runtime would
             * count the elements it holds). */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && strcasecmp(node->token->value, "sizeof") == 0 &&
                node->children[0] && node->children[0]->var_type == TYPE_SET &&
                node->children[0]->type != AST_SET && node->children[0]->type_def) {
                long long set_bytes = 0;
                if (pascalSetTypeSize(node->children[0]->type_def, &set_bytes)) {
                    Value sz = makeInt64(set_bytes);
                    emitConstant(chunk, addConstantToChunk(chunk, &sz), line);
                    freeValue(&sz);
                    break;
                }
            }
            /* SizeOf of a string variable: the runtime builtin would take its
             * text for a type name. A string[N] (and a ShortString) is N + 1
             * bytes, a long string a pointer, as in Free Pascal. */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && strcasecmp(node->token->value, "sizeof") == 0 &&
                node->children[0] && node->children[0]->type != AST_STRING &&
                isPascalStringType(node->children[0]->var_type)) {
                AST* td = node->children[0]->type_def;
                for (int hops = 0; td && hops < 16; hops++) {
                    /* An alias such as TShort = string[5]: a reference
                     * carries the type it names. */
                    if (td->type == AST_TYPE_REFERENCE && td->right && td->right != td) {
                        td = td->right;
                    } else if ((td->type == AST_TYPE_REFERENCE || td->type == AST_VARIABLE) &&
                        td->var_type != TYPE_STRING && td->token && td->token->value) {
                        AST* looked = lookupType(td->token->value);
                        if (!looked || looked == td) break;
                        td = looked;
                    } else if (td->type == AST_TYPE_DECL && td->left) {
                        td = td->left;
                    } else {
                        break;
                    }
                }
                long long bytes = (long long)sizeof(void*);
                if (td && td->right && td->right->type == AST_NUMBER) {
                    Value cv = evaluateCompileTimeValue(td->right);
                    bytes = (IS_INTLIKE(cv) ? AS_INTEGER(cv) : td->right->i_val) + 1;
                    freeValue(&cv);
                }
                Value sz = makeInt64(bytes);
                emitConstant(chunk, addConstantToChunk(chunk, &sz), line);
                freeValue(&sz);
                break;
            }

            /* Low/High of a type the constant evaluator knows (a subrange
             * 1..N, an enumeration, a standard integer type): its bound as a
             * constant. The runtime builtin was given the subrange as 0 and
             * answered with Integer's bounds, so `for k := Low(T) to High(T)`
             * ran four billion times. */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && (strcasecmp(node->token->value, "high") == 0 ||
                                       strcasecmp(node->token->value, "low") == 0) &&
                node->children[0] && node->children[0]->token && node->children[0]->token->value &&
                (node->children[0]->type == AST_VARIABLE ||
                 (node->children[0]->type == AST_PROCEDURE_CALL && node->children[0]->child_count == 0)) &&
                nameMeansTypeHere(node->children[0]) && !lookupProcedure("high")) {
                Value bound = evaluateCompileTimeValue(node);
                if (VALUE_TYPE(bound) != TYPE_VOID && VALUE_TYPE(bound) != TYPE_UNKNOWN) {
                    emitConstant(chunk, addConstantToChunk(chunk, &bound), line);
                    freeValue(&bound);
                    break;
                }
                freeValue(&bound);
            }
            /* Low/High of a variable, field or element whose type is a
             * subrange or an enumeration (d: 0..9, w: Mon..Tue): the type's
             * bound, as in Free Pascal. The runtime builtin saw an Integer
             * and answered with Integer's bounds, or refused an enum. */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && (strcasecmp(node->token->value, "high") == 0 ||
                                       strcasecmp(node->token->value, "low") == 0) &&
                node->children[0] && node->children[0]->type_def &&
                !((node->children[0]->type == AST_VARIABLE || node->children[0]->type == AST_PROCEDURE_CALL) &&
                  nameMeansTypeHere(node->children[0])) &&
                !lookupProcedure("high")) {
                bool is_high = strcasecmp(node->token->value, "high") == 0;
                AST* td = node->children[0]->type_def;
                const char* named = NULL;
                for (int hops = 0; td && hops < 16; hops++) {
                    if (td->type == AST_TYPE_DECL) {
                        if (td->token && td->token->value) named = td->token->value;
                        if (!td->left) break;
                        td = td->left;
                    } else if (td->type == AST_TYPE_REFERENCE && td->right && td->right != td) {
                        if (td->token && td->token->value) named = td->token->value;
                        td = td->right;
                    } else if ((td->type == AST_TYPE_REFERENCE || td->type == AST_VARIABLE) &&
                               td->token && td->token->value) {
                        AST* looked = lookupType(td->token->value);
                        if (!looked || looked == td) break;
                        named = td->token->value;
                        td = looked;
                    } else {
                        break;
                    }
                }
                Value b = makeVoid();
                bool have = false;
                if (td && td->type == AST_SUBRANGE && td->left && td->right) {
                    b = evaluateCompileTimeValue(is_high ? td->right : td->left);
                    have = true;
                } else if (td && td->type == AST_ENUM_TYPE && named) {
                    Token* t1 = newToken(TOKEN_IDENTIFIER, named, line, 0);
                    Token* t2 = newToken(TOKEN_IDENTIFIER, node->token->value, line, 0);
                    AST* tn = newASTNode(AST_VARIABLE, t1);
                    AST* call = newASTNode(AST_PROCEDURE_CALL, t2);
                    freeToken(t1);
                    freeToken(t2);
                    addChild(call, tn);
                    b = evaluateCompileTimeValue(call);
                    freeAST(call);
                    have = true;
                }
                if (have && VALUE_TYPE(b) != TYPE_VOID && VALUE_TYPE(b) != TYPE_UNKNOWN) {
                    emitConstant(chunk, addConstantToChunk(chunk, &b), line);
                    freeValue(&b);
                    break;
                }
                if (have) freeValue(&b);
            }
            /* Low/High of a row of a multi-dimensional array, Grid[R] of
             * array[-2..2, 10..13]: the next dimension's bounds. */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && (strcasecmp(node->token->value, "high") == 0 ||
                                       strcasecmp(node->token->value, "low") == 0) &&
                node->children[0] && node->children[0]->type == AST_ARRAY_ACCESS &&
                node->children[0]->left && !lookupProcedure("high")) {
                AST* acc = node->children[0];
                AST* at = resolveTypeAlias(acc->left->type_def);
                if (at && at->type == AST_TYPE_DECL && at->left) at = resolveTypeAlias(at->left);
                int used = acc->child_count;
                if (at && at->type == AST_ARRAY_TYPE && at->child_count > used && used > 0) {
                    AST* range = at->children[used];
                    if (range && range->type == AST_SUBRANGE && range->left && range->right) {
                        bool is_high = strcasecmp(node->token->value, "high") == 0;
                        Value b = evaluateCompileTimeValue(is_high ? range->right : range->left);
                        if (VALUE_TYPE(b) != TYPE_VOID && VALUE_TYPE(b) != TYPE_UNKNOWN) {
                            emitConstant(chunk, addConstantToChunk(chunk, &b), line);
                            freeValue(&b);
                            break;
                        }
                        freeValue(&b);
                    }
                }
            }
            /* Low/High of a string variable: a string[N] or ShortString runs
             * 0..N (N is 255 for a ShortString), a long string 1..Length, as
             * in Free Pascal. The runtime builtin would take the text for a
             * type name. */
            if (frontendIsPascal() && !node->left && node->child_count == 1 && node->token &&
                node->token->value && (strcasecmp(node->token->value, "high") == 0 ||
                                       strcasecmp(node->token->value, "low") == 0) &&
                node->children[0] && node->children[0]->type != AST_STRING &&
                isPascalStringType(node->children[0]->var_type) &&
                !(node->children[0]->type == AST_VARIABLE && nameMeansTypeHere(node->children[0])) &&
                !lookupProcedure("high")) {
                bool is_high = strcasecmp(node->token->value, "high") == 0;
                AST* td = node->children[0]->type_def;
                for (int hops = 0; td && hops < 16; hops++) {
                    /* An alias such as TShort = string[5]: a reference
                     * carries the type it names. */
                    if (td->type == AST_TYPE_REFERENCE && td->right && td->right != td) {
                        td = td->right;
                    } else if ((td->type == AST_TYPE_REFERENCE || td->type == AST_VARIABLE) &&
                        td->var_type != TYPE_STRING && td->token && td->token->value) {
                        AST* looked = lookupType(td->token->value);
                        if (!looked || looked == td) break;
                        td = looked;
                    } else if (td->type == AST_TYPE_DECL && td->left) {
                        td = td->left;
                    } else {
                        break;
                    }
                }
                bool short_str = td && td->right && td->right->type == AST_NUMBER;
                long long cap = 0;
                if (short_str) {
                    Value cv = evaluateCompileTimeValue(td->right);
                    if (IS_INTLIKE(cv)) cap = AS_INTEGER(cv);
                    freeValue(&cv);
                }
                if (!short_str && td && td->token && td->token->value &&
                    strcasecmp(td->token->value, "shortstring") == 0) {
                    short_str = true;
                    cap = 255;
                }
                if (short_str || !is_high) {
                    Value b = makeInt(is_high ? cap : (short_str ? 0 : 1));
                    emitConstant(chunk, addConstantToChunk(chunk, &b), line);
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                    int nameIndex = ensureBuiltinStringConstants(chunk, "length", NULL);
                    writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                    emitShort(chunk, (uint16_t)nameIndex, line);
                    writeBytecodeChunk(chunk, 1, line);
                }
                break;
            }

            if (compilePascalExpressionCall(node, chunk, line, true)) break;
            if (compilePascalMoveCall(node, chunk, line, true)) break;
            const char* functionName = NULL;
            const char* methodIdentifier = NULL;
            bool isCallQualified = false;
            bool usesReceiverGlobal = false;
            AST* callReceiver = NULL;
            char receiverMethodName[MAX_SYMBOL_LENGTH * 2 + 2];
            receiverMethodName[0] = '\0';

            if (node->left &&
                node->token && node->token->value && node->token->type == TOKEN_IDENTIFIER) {
                functionName = node->token->value;
                methodIdentifier = node->token->value;
                isCallQualified = true;
                callReceiver = node->left;
            } else if (node->token && node->token->value && node->token->type == TOKEN_IDENTIFIER) {
                functionName = node->token->value;
                methodIdentifier = node->token->value;
                isCallQualified = false;
            } else {
                fprintf(stderr, "%s: Compiler error: Invalid callee in AST_PROCEDURE_CALL (expression).\n", pscalLineName(line));
                compiler_had_error = true;
                emitConstant(chunk, addNilConstant(chunk), line);
                break;
            }

            if (!callReceiver && isCallQualified && node->child_count > 0) {
                callReceiver = node->children[0];
            }
            if (callReceiver && node->token && node->token->value) {
                buildReceiverMethodName(callReceiver, node->token->value,
                                        receiverMethodName, sizeof(receiverMethodName));
            }

            if (receiverMethodName[0] != '\0') {
                functionName = receiverMethodName;
            }

            bool treat_as_literal = false;
            if (node->child_count == 0 && node->token && node->token->value) {
                if (node->type_def &&
                           (node->type_def->type == AST_PROC_PTR_TYPE ||
                            (node->type_def->type == AST_TYPE_REFERENCE && node->type_def->right &&
                             node->type_def->right->type == AST_PROC_PTR_TYPE))) {
                    treat_as_literal = true;
                } else if (node->parent && node->parent->type == AST_ASSIGN && node->parent->left) {
                    AST *lhs = node->parent->left;
                    AST *lhsType = lhs->type_def;
                    // Only a procedure-pointer lvalue makes a bare zero-argument
                    // name a routine reference. Any TYPE_POINTER lvalue used to
                    // count, and record-typed lvalues are TYPE_POINTER, so
                    // `r = mk();` stored mk's address instead of calling it.
                    if (lhsType && (lhsType->type == AST_PROC_PTR_TYPE ||
                                    (lhsType->type == AST_TYPE_REFERENCE && lhsType->right &&
                                     lhsType->right->type == AST_PROC_PTR_TYPE))) {
                        treat_as_literal = true;
                    }
                }
            }
            if (treat_as_literal) {
                Symbol *closure_sym = resolveProcedureSymbolInScope(node->token->value, node, gCurrentProgramRoot);
                // A parameterless function whose result is itself a
                // procedure value is called (`f := MakeFn`), as in Free
                // Pascal; `@MakeFn` takes its address.
                if (pascalRoutineReturnsProcValue(closure_sym)) {
                    closure_sym = NULL;
                }
                if (closure_sym) {
                    if (!emitProcedureReferenceLiteral(closure_sym, chunk, line, node)) {
                        emitConstant(chunk, addNilConstant(chunk), line);
                    }
                    break;
                }
            }

            if (strcasecmp(functionName, "printf") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                compilePrintf(node, chunk, line);
                break;
            }

            if (strcasecmp(functionName, "createthread") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                // New signature: CreateThread(procAddr, argPtr). If only 1 arg, default arg=nil.
                if (node->child_count < 1 || node->child_count > 2) {
                    fprintf(stderr, "%s: Compiler Error: CreateThread expects 1 or 2 arguments.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                if (node->child_count >= 1) {
                    compileProcedureReferenceArgument(node->children[0], chunk, getLine(node->children[0]));
                } else {
                    emitConstant(chunk, addIntConstant(chunk, 0), line);
                }
                if (node->child_count >= 2) {
                    compileRValue(node->children[1], chunk, getLine(node->children[1])); // arg ptr
                } else {
                    emitConstant(chunk, addNilConstant(chunk), line); // default arg
                }
                // [addr, arg, 1]: the spawn layout with one argument. The bare
                // [addr, arg] this used to emit could not be told from
                // [addr, argc] when arg was an integer.
                emitConstant(chunk, addIntConstant(chunk, 1), line);
                writeBytecodeChunk(chunk, CALL_HOST, line);
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_CREATE_THREAD_ADDR, line);
                break;
            }
            if (strcasecmp(functionName, "waitforthread") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                // Expects 1 arg: integer thread id
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: WaitForThread expects 1 argument (thread id).\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, CALL_HOST, line);
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_WAIT_THREAD, line);
                break;
            }
            if (strcasecmp(functionName, "mutex") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                if (node->child_count != 0) {
                    fprintf(stderr, "%s: Compiler Error: mutex expects no arguments.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                writeBytecodeChunk(chunk, MUTEX_CREATE, line);
                break;
            }
            if (strcasecmp(functionName, "rcmutex") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                if (node->child_count != 0) {
                    fprintf(stderr, "%s: Compiler Error: rcmutex expects no arguments.\n", pscalLineName(line));
                    compiler_had_error = true;
                }
                writeBytecodeChunk(chunk, RCMUTEX_CREATE, line);
                break;
            }
            if (frontendIsPascal() &&
                !resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot) &&
                compilePascalThreadCall(node, functionName, chunk, line, true)) {
                break;
            }
            // (indirect function pointer calls are handled later in the fallback path)
            if (strcasecmp(functionName, "lock") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: lock expects 1 argument.\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, MUTEX_LOCK, line);
                break;
            }
            if (strcasecmp(functionName, "unlock") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: unlock expects 1 argument.\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, MUTEX_UNLOCK, line);
                break;
            }

            if (strcasecmp(functionName, "destroy") == 0 &&
                !(frontendIsPascal() && resolveProcedureSymbolInScope(functionName, node, gCurrentProgramRoot))) {
                if (node->child_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: destroy expects 1 argument.\n", pscalLineName(line));
                    compiler_had_error = true;
                } else {
                    compileRValue(node->children[0], chunk, getLine(node->children[0]));
                }
                writeBytecodeChunk(chunk, MUTEX_DESTROY, line);
                break;
            }

            // --- NEW, MORE ROBUST LOOKUP LOGIC ---
            Symbol* func_symbol_lookup = NULL;
            char func_name_lower[MAX_SYMBOL_LENGTH];
            strncpy(func_name_lower, functionName, sizeof(func_name_lower) - 1);
            func_name_lower[sizeof(func_name_lower) - 1] = '\0';
            toLowerString(func_name_lower);

            // Unit.Routine names the unit's routine, even when the program
            // has one of the same name.
            if (node->left && node->left->type == AST_VARIABLE && node->left->token &&
                node->left->token->value && !strchr(func_name_lower, '.') &&
                !lookupGlobalSymbol(node->left->token->value) &&
                !lookupLocalSymbol(node->left->token->value)) {
                char unit_qualified[MAX_SYMBOL_LENGTH * 2 + 2];
                snprintf(unit_qualified, sizeof(unit_qualified), "%s.%s",
                         node->left->token->value, func_name_lower);
                toLowerString(unit_qualified);
                func_symbol_lookup = lookupProcedure(unit_qualified);
            }
            if (!func_symbol_lookup) func_symbol_lookup = lookupProcedure(func_name_lower);

            if (!func_symbol_lookup && current_compilation_unit_name) {
                char qualified_name_lower[MAX_SYMBOL_LENGTH * 2 + 2];
                snprintf(qualified_name_lower, sizeof(qualified_name_lower), "%s.%s", current_compilation_unit_name, func_name_lower);
                toLowerString(qualified_name_lower);
                func_symbol_lookup = lookupProcedure(qualified_name_lower);
            }

            Symbol* func_symbol = func_symbol_lookup;

            // <<<< THIS IS THE CRITICAL FIX: Follow the alias to the real symbol >>>>
            if (func_symbol && func_symbol->is_alias) {
                func_symbol = func_symbol->real_symbol;
            }
            if (func_symbol && func_symbol->name) {
                functionName = func_symbol->name;   // ensure emitted call uses canonical lowercase
            }
            /* SysUtils' BoolToStr(B, TrueS, FalseS), Free Pascal's other
             * overload: the unit has the (B, UseBoolStrs) one, so the three-
             * argument form is IfThen(B, TrueS, FalseS). */
            if (frontendIsPascal() && func_symbol && func_symbol->name && node->child_count == 3 &&
                func_symbol->arity == 2 &&
                (strcasecmp(func_symbol->name, "sysutils.booltostr") == 0 ||
                 strcasecmp(func_symbol->name, "booltostr") == 0)) {
                func_symbol = NULL;
                functionName = "ifthen";
            }

            if (!func_symbol) {
                const char* dot = strrchr(func_name_lower, '.');
                if (dot && *(dot + 1)) {
                    Symbol* alt = lookupProcedure(dot + 1);
                    if (alt && alt->is_alias) {
                        alt = alt->real_symbol;
                    }
                    if (alt) {
                        func_symbol = alt;
                        if (func_symbol->name) {
                            functionName = func_symbol->name;
                        } else {
                            functionName = dot + 1;
                        }
                        if (node->child_count > 0) {
                            usesReceiverGlobal = true;
                        }
                    }
                }
            }

            bool isReceiverStyleMethod = (callReceiver && receiverMethodName[0] != '\0' &&
                                          func_symbol && func_symbol->name &&
                                          strcasecmp(func_symbol->name, receiverMethodName) == 0);

            AST* interfaceReceiver = NULL;
            AST* interfaceType = NULL;
            int interfaceArgStart = 0;

            if (isCallQualified) {
                /* With the receiver in node->left (a.Link(b)), the first
                 * argument is an argument even when it is an interface. */
                if (node->child_count > 0 && !node->left) {
                    AST* candidate = node->children[0];
                    AST* candidateType = getInterfaceTypeFromExpression(candidate);
                    if (candidateType || candidate->var_type == TYPE_INTERFACE) {
                        interfaceReceiver = candidate;
                        interfaceType = candidateType;
                        interfaceArgStart = 1;
                    }
                }
                if (!interfaceReceiver && node->left) {
                    AST* candidateType = getInterfaceTypeFromExpression(node->left);
                    if (candidateType || node->left->var_type == TYPE_INTERFACE) {
                        interfaceReceiver = node->left;
                        interfaceType = candidateType;
                        interfaceArgStart = 0;

                        if (node->child_count > 0) {
                            AST* firstChild = node->children[0];
                            if (firstChild == interfaceReceiver ||
                                (firstChild && firstChild->type == AST_FIELD_ACCESS &&
                                 firstChild->left == interfaceReceiver)) {
                                interfaceArgStart = 1;
                            }
                        }
                    }
                }
            }
            if (!interfaceType && interfaceReceiver) {
                interfaceType = getInterfaceTypeFromExpression(interfaceReceiver);
            }

            bool isVirtualMethod = isCallQualified && interfaceReceiver == NULL &&
                                   node->i_val == 0 && func_symbol && func_symbol->type_def &&
                                   func_symbol->type_def->is_virtual;
            bool isInterfaceDispatch = isCallQualified && interfaceReceiver != NULL;
            if (isReceiverStyleMethod && !isVirtualMethod && !isInterfaceDispatch) {
                /*
                 * Receiver-style helpers collected from top-level declarations
                 * carry the receiver as an explicit leading parameter, so the
                 * receiver flows through the normal argument list. A true class
                 * method instead reads the hidden `myself` global and does not
                 * list the receiver among its parameters; route the receiver to
                 * `myself` only for that case. (Forcing one convention for both
                 * regressed the other: see receiverIsExplicitMethodParam.)
                 */
                usesReceiverGlobal = !receiverIsExplicitMethodParam(func_symbol, node, callReceiver);
            }

            bool receiverInFirstChild = firstChildIsReceiver(node, callReceiver);
            int receiver_offset = (usesReceiverGlobal && receiverInFirstChild) ? 1 : 0;

            // Inline function calls directly when marked inline.
            if (func_symbol && func_symbol->type_def && func_symbol->type_def->is_inline &&
                inlineRoutineAllowed(func_symbol)) {
                compileInlineRoutine(func_symbol, node, chunk, line, true);
                break;
            }

            if (isVirtualMethod) {
                if (callReceiver) {
                    // Compile receiver and keep duplicate on top
                    AST* recv = callReceiver;
                    compileRValue(recv, chunk, getLine(recv));
                    writeBytecodeChunk(chunk, DUP, line);
                    int arg_start_index = receiverInFirstChild ? 1 : 0;
                    for (int i = arg_start_index; i < node->child_count; i++) {
                        AST* arg_node = node->children[i];
                        bool is_var_param = false;
                        int param_index = i - arg_start_index;
                        if (func_symbol->type_def && param_index < func_symbol->type_def->child_count) {
                            AST* param_node = func_symbol->type_def->children[param_index];
                            if (param_node && param_node->by_ref) is_var_param = true;
                        }
                        if (is_var_param) {
                            compileVarArgument(arg_node, chunk, getLine(arg_node), true);
                        } else {
                            compileRValue(arg_node, chunk, getLine(arg_node));
                        }
                        writeBytecodeChunk(chunk, SWAP, line);
                    }
                    writeBytecodeChunk(chunk, GET_FIELD_OFFSET, line);
                    writeBytecodeChunk(chunk, (uint8_t)0, line);
                    writeBytecodeChunk(chunk, GET_INDIRECT, line);
                    emitConstant(chunk, addIntConstant(chunk, func_symbol->type_def->i_val), line);
                    writeBytecodeChunk(chunk, SWAP, line);
                    writeBytecodeChunk(chunk, GET_ELEMENT_ADDRESS, line);
                    writeBytecodeChunk(chunk, (uint8_t)1, line);
                    writeBytecodeChunk(chunk, GET_INDIRECT, line);
                    writeBytecodeChunk(chunk, CALL_INDIRECT, line);
                    int virtual_arg_count = node->child_count - arg_start_index + 1;
                    if (virtual_arg_count < 1) virtual_arg_count = 1;
                    writeBytecodeChunk(chunk, (uint8_t)virtual_arg_count, line);
                    break;
                }
            }

            if (isInterfaceDispatch) {
                const char* slotName = methodIdentifier ? methodIdentifier : functionName;
                AST* methodSignature = (func_symbol && func_symbol->type_def)
                                           ? func_symbol->type_def
                                           : findInterfaceMethodDecl(interfaceType, slotName);

                if (!methodSignature) {
                    fprintf(stderr,
                            "%s: Compiler Error: Unable to resolve interface method '%s'.\n",
                            pscalLineName(line), pscalPlainName(functionName ? functionName : "<anonymous>"));
                    compiler_had_error = true;
                    emitConstant(chunk, addNilConstant(chunk), line);
                    break;
                }

                if (methodSignature->type == AST_FUNCTION_DECL) {
                    node->var_type = methodSignature->var_type;
                    if (!node->type_def && methodSignature->right) {
                        node->type_def = copyAST(methodSignature->right);
                    }
                }

                int method_slot = methodSignature->i_val;
                if (interfaceType) {
                    int resolved_slot = ensureInterfaceMethodSlot(interfaceType, slotName);
                    if (resolved_slot >= 0) {
                        method_slot = resolved_slot;
                        methodSignature->i_val = method_slot;
                    }
                }
                if (method_slot < 0) {
                    fprintf(stderr,
                            "%s: Compiler Error: Interface method '%s' missing slot index.\n",
                            pscalLineName(line), pscalPlainName(functionName ? functionName : "<anonymous>"));
                    compiler_had_error = true;
                    emitConstant(chunk, addNilConstant(chunk), line);
                    break;
                }

                int ifaceMyselfSaveSlot = beginMyselfSave(chunk, line);
                AST* recv = interfaceReceiver;
                compileRValue(recv, chunk, getLine(recv));
                int slotConst = addIntConstant(chunk, method_slot);
                emitConstant(chunk, slotConst, line);
                writeBytecodeChunk(chunk, CALL_HOST, line);
                writeBytecodeChunk(chunk, (uint8_t)HOST_FN_INTERFACE_LOOKUP, line);

                /* The signature lists the receiver first only when it has one
                 * parameter more than the call supplies (an interface's own
                 * method declaration does not). */
                int suppliedArgs = node->child_count - interfaceArgStart;
                int metaBase = (methodSignature && methodSignature->child_count == suppliedArgs + 1) ? 1 : 0;
                int metadataOffset = metaBase - interfaceArgStart;
                for (int i = interfaceArgStart; i < node->child_count; i++) {
                    AST* arg_node = node->children[i];
                    bool is_var_param = false;
                    bool is_const_param = false;
                    AST* param_type_hint = NULL;
                    int meta_index = i + metadataOffset;
                    if (methodSignature &&
                        meta_index >= 0 && meta_index < methodSignature->child_count) {
                        AST* param_node = methodSignature->children[meta_index];
                        if (param_node && param_node->by_ref) is_var_param = true;
                        if (param_node) {
                            is_const_param = param_node->is_const_param;
                            param_type_hint = param_node->type_def ? param_node->type_def
                                                                   : (param_node->right ? param_node->right : param_node);
                        }
                    }
                    if (is_var_param) {
                        compileVarArgument(arg_node, chunk, getLine(arg_node), true);
                    } else {
                        compileCallArgumentRValueForParam(arg_node, param_type_hint, is_const_param, chunk, getLine(arg_node));
                        maybeAutoBoxInterfaceForType(param_type_hint, arg_node, chunk, getLine(arg_node), true, false);
                    }
                    writeBytecodeChunk(chunk, SWAP, line);
                }

                writeBytecodeChunk(chunk, CALL_INDIRECT, line);
                int total_args = node->child_count - interfaceArgStart;
                if (total_args < 0) total_args = 0;
                writeBytecodeChunk(chunk, (uint8_t)total_args, line);
                endMyselfSave(chunk, ifaceMyselfSaveSlot, line);
                break;
            }

            bool emittedLowHighArg = false;
            bool isLowHighBuiltin = (!func_symbol && isBuiltin(functionName) &&
                                     (strcasecmp(functionName, "low") == 0 || strcasecmp(functionName, "high") == 0));

            /* Low/High of a static array indexed by an enumeration, a Char
             * range or Boolean are values of that index type (Low(x) = a for
             * array[a..c] or array[K]; 'a' for array['a'..'e']; False for
             * array[Boolean]), not their ordinals. */
            if (isLowHighBuiltin && node->child_count == 1 && frontendIsPascal() &&
                node->children[0] && node->children[0]->type == AST_VARIABLE) {
                AST* arrType = resolveTypeAlias(node->children[0]->type_def);
                if (arrType && arrType->type == AST_VAR_DECL && arrType->right) {
                    arrType = resolveTypeAlias(arrType->right);
                }
                if (arrType && arrType->type == AST_ARRAY_TYPE && arrType->child_count > 0 &&
                    arrType->children[0] && arrType->children[0]->type == AST_SUBRANGE) {
                    AST* bound = strcasecmp(functionName, "low") == 0 ? arrType->children[0]->left
                                                                       : arrType->children[0]->right;
                    Value bv = bound ? evaluateCompileTimeValue(bound) : makeVoid();
                    if (VALUE_TYPE(bv) == TYPE_STRING && AS_STRING(bv) && strlen(AS_STRING(bv)) == 1) {
                        /* 'a' parses as a one-character string constant. */
                        unsigned char ch = (unsigned char)AS_STRING(bv)[0];
                        freeValue(&bv);
                        bv = makeChar(ch);
                    }
                    if (VALUE_TYPE(bv) == TYPE_ENUM || VALUE_TYPE(bv) == TYPE_CHAR ||
                        VALUE_TYPE(bv) == TYPE_BOOLEAN) {
                        int cidx = addConstantToChunk(chunk, &bv);
                        emitConstant(chunk, cidx, line);
                        freeValue(&bv);
                        break;
                    }
                    /* Low/High of a static array with integer bounds: the
                     * builtin returns the same bound (resolveFirstDimBounds,
                     * as an Int) every call, so push it instead of copying the
                     * whole array onto the stack to ask (`until j > High(a)`
                     * in a sieve's inner loop). */
                    if (!gPscalOptDisabled && isIntlikeType(VALUE_TYPE(bv))) {
                        Value iv = makeInt(AS_INTEGER(bv));
                        int cidx = addConstantToChunk(chunk, &iv);
                        emitConstant(chunk, cidx, line);
                        freeValue(&iv);
                        freeValue(&bv);
                        break;
                    }
                    freeValue(&bv);
                } else if (arrType && arrType->type == AST_ARRAY_TYPE && arrType->child_count > 0 &&
                           arrType->children[0]) {
                    /* array[Boolean] / array[Char]: the index is the type itself. */
                    AST* idx = resolveTypeAlias(arrType->children[0]);
                    bool isLow = strcasecmp(functionName, "low") == 0;
                    Value bv = makeVoid();
                    if (idx && idx->var_type == TYPE_BOOLEAN) bv = makeBoolean(!isLow);
                    else if (idx && idx->var_type == TYPE_CHAR) bv = makeChar(isLow ? 0 : 255);
                    if (VALUE_TYPE(bv) != TYPE_VOID) {
                        int cidx = addConstantToChunk(chunk, &bv);
                        emitConstant(chunk, cidx, line);
                        freeValue(&bv);
                        break;
                    }
                }
            }

            if (isLowHighBuiltin && node->child_count == 1) {
                AST* arg0 = node->children[0];
                DBG_PRINTF("[dbg low/high] arg0 type=%s token=%s vtype=%s\n",
                           astTypeToString(arg0->type),
                           (arg0->token && arg0->token->value) ? arg0->token->value : "<null>",
                           varTypeToString(arg0->var_type));

                const char* tname = NULL;
                bool emittedValue = false;
                char buf[32];

                if (arg0->type == AST_VARIABLE && arg0->token && arg0->token->value) {
                    AST* td = nameMeansTypeHere(arg0) ? lookupType(arg0->token->value) : NULL;
                    if (td) {
                        VarType tv = td->var_type;
                        if (tv == TYPE_INTEGER) tv = TYPE_INT32;
                        if (tv == TYPE_REAL) tv = TYPE_DOUBLE;
                        if (tv == TYPE_INT32 || tv == TYPE_DOUBLE || tv == TYPE_FLOAT ||
                            tv == TYPE_CHAR  || tv == TYPE_BOOLEAN || tv == TYPE_BYTE || tv == TYPE_WORD) {
                            Value av;
                            memset(&av, 0, sizeof(Value));
                            SET_VALUE_TYPE(&av, tv);
                            int cidx = addConstantToChunk(chunk, &av);
                            emitConstant(chunk, cidx, line);
                            emittedValue = true;
                        } else {
                            tname = arg0->token->value;
                        }
                    } else if (nameIsDeclaredHere(arg0)) {
                        /* A variable that has a standard type's name. */
                    } else if (frontendIsPascal() && strcasecmp(arg0->token->value, "longint") == 0) {
                        /* By name: the builtin gives Free Pascal's 32-bit bounds. */
                        tname = arg0->token->value;
                    } else {
                        VarType basic = resolveOrdinalBuiltinTypeName(arg0->token->value);
                        if (basic != TYPE_UNKNOWN) {
                            Value av;
                            memset(&av, 0, sizeof(Value));
                            SET_VALUE_TYPE(&av, basic);
                            int cidx = addConstantToChunk(chunk, &av);
                            emitConstant(chunk, cidx, line);
                            emittedValue = true;
                        }
                    }
                }

                if (!emittedValue && !tname &&
                    (arg0->type == AST_TYPE_REFERENCE || arg0->type == AST_PROCEDURE_CALL) &&
                    arg0->token && arg0->token->value) {
                    tname = arg0->token->value;
                }

                if (!emittedValue && !tname &&
                    arg0->var_type != TYPE_UNKNOWN && arg0->var_type != TYPE_VOID &&
                    arg0->var_type != TYPE_ARRAY) {
                    switch (arg0->var_type) {
                        case TYPE_INT32:
                            tname = "integer";
                            break;
                        case TYPE_DOUBLE:
                            tname = "real";
                            break;
                        case TYPE_FLOAT:
                            tname = "float";
                            break;
                        case TYPE_CHAR:
                            tname = "char";
                            break;
                        case TYPE_BOOLEAN:
                            tname = "boolean";
                            break;
                        case TYPE_BYTE:
                            tname = "byte";
                            break;
                        case TYPE_WORD:
                            tname = "word";
                            break;
                        default:
                            snprintf(buf, sizeof(buf), "%s", varTypeToString(arg0->var_type));
                            tname = buf;
                            break;
                    }
                }

                if (!emittedValue && tname) {
                    int typeNameIndex = addStringConstant(chunk, tname);
                    emitConstant(chunk, typeNameIndex, line);
                    emittedValue = true;
                }

                emittedLowHighArg = emittedValue;
            }

            if (!isInterfaceDispatch && (!isLowHighBuiltin || !emittedLowHighArg)) {
                if (isFormatOpenArrayCall(functionName, node, receiver_offset)) {
                    compileFormatOpenArrayArgs(node, chunk, receiver_offset);
                } else {
                    for (int i = receiver_offset; i < node->child_count; i++) {
                        AST* arg_node = node->children[i];
                        if (!arg_node) continue;

                        int param_index = i - receiver_offset;
                        bool is_var_param = false;
                        bool is_const_param = false;
                        AST* param_type_hint = NULL;
                        AST* pv_param = (!func_symbol || !func_symbol->type_def) ? pascalProcVarCallParam(node, param_index) : NULL;
                        if (pv_param) {
                            /* g(st) for g: function(var s: QWord): QWord. */
                            is_var_param = pv_param->by_ref != 0;
                            is_const_param = pv_param->is_const_param;
                        } else
                        if (func_symbol && func_symbol->type_def && param_index < func_symbol->type_def->child_count) {
                            AST* param_node = func_symbol->type_def->children[param_index];
                            if (param_node && param_node->by_ref) {
                                is_var_param = true;
                            }
                            if (param_node) {
                                is_const_param = param_node->is_const_param;
                                param_type_hint = param_node->type_def ? param_node->type_def
                                                                       : (param_node->right ? param_node->right : param_node);
                                /* A routine given for a procedure-type parameter is
                                 * checked as in a procedure call statement. */
                                AST* proc_param = frontendIsPascal() ? resolveTypeAlias(getParameterTypeAST(param_node)) : NULL;
                                if (proc_param && proc_param->type == AST_PROC_PTR_TYPE && !is_var_param)
                                    (void)validateCompilerProcPointerArgument(proc_param, node->children[i]);
                            }
                        } else if (functionName && param_index == 0 &&
                                   (strcasecmp(functionName, "eof") == 0 ||
                                    strcasecmp(functionName, "eoln") == 0 ||
                                    strcasecmp(functionName, "seekeof") == 0 ||
                                    strcasecmp(functionName, "seekeoln") == 0 ||
                                    // Returns success, so it is called as a value
                                    // (`ok := ...`, `if (...)`) as often as a statement;
                                    // the statement path's var-param list has it too.
                                    strcasecmp(functionName, "mstreamloadfromfile") == 0)) {
                            is_var_param = true;
                        } else if (functionName && param_index == 0 &&
                                   (strncasecmp(functionName, "interlocked", 11) == 0 ||
                                    strcasecmp(functionName, "reallocmem") == 0)) {
                            /* Pascal, CLike and Rea; the others cannot see them. */
                            is_var_param = true;
                        } else if (functionName && param_index == 1 &&
                                   (strcasecmp(functionName, "fileread") == 0 ||
                                    strcasecmp(functionName, "__pas_md5_into") == 0)) {
                            is_var_param = true;   /* FileRead(h, var buf, n) */
                        } else if (!func_symbol && functionName) {
                            if ((strcasecmp(functionName, "GetMouseState") == 0 && param_index <= 3) ||
                                (strcasecmp(functionName, "GetScreenSize") == 0 && param_index <= 1)) {
                                is_var_param = true;
                            }
                        }

                        if (is_var_param) {
                            const LoopControlTarget* read_only_target = findReadOnlyLoopControlTarget(arg_node);
                            if (read_only_target) {
                                if (functionName &&
                                    (strcasecmp(functionName, "inc") == 0 || strcasecmp(functionName, "dec") == 0)) {
                                    reportReadOnlyLoopControlError(line, read_only_target, "modify with Inc/Dec");
                                } else {
                                    reportReadOnlyLoopControlError(line, read_only_target, "pass as a VAR parameter");
                                }
                                break;
                            }
                            compileVarArgument(arg_node, chunk, getLine(arg_node), func_symbol != NULL);
                        } else {
                            compileCallArgumentRValueForParam(arg_node, param_type_hint, is_const_param, chunk, getLine(arg_node));
                            if (!func_symbol && !pv_param) emitPascalTextArgument(functionName, arg_node, chunk, getLine(arg_node));
                            maybeAutoBoxInterfaceForType(param_type_hint, arg_node, chunk, getLine(arg_node), true, false);
                        }
                    }
                }
            }

            int call_arg_count = getFormatOpenArrayExpandedArgCount(functionName, node, receiver_offset);
            if (call_arg_count < 0) call_arg_count = 0;

            int exprMyselfSaveSlot = -1;
            if (usesReceiverGlobal && callReceiver) {
                if (func_symbol) exprMyselfSaveSlot = beginMyselfSave(chunk, line);
                int myself_idx = ensureMyselfGlobalNameIndex(chunk);
                AST* recv_node = callReceiver;
                compileMethodReceiverReference(recv_node, chunk, line);
                emitGlobalNameIdx(chunk, SET_GSLOT, SET_GSLOT, myself_idx, line);
            }

            if (!func_symbol) {
                AST* castType = lookupType(functionName);
                /* Aether has no casts to a program's type, and its names keep their case:
                 * beside a `type Round`, `round(2.6)` is the builtin (it gave 2.6). */
                if (castType && frontendIsAether() && isBuiltin(functionName)) castType = NULL;
                if (castType) {
                    AST* resolvedCast = resolveTypeAlias(castType);
                    if (resolvedCast && resolvedCast->var_type == TYPE_INTERFACE) {
                        if (call_arg_count != 1) {
                            fprintf(stderr, "%s: Compiler Error: Interface cast '%s' expects exactly 1 argument (got %d).\n",
                                    pscalLineName(line), pscalPlainName(functionName), call_arg_count);
                            compiler_had_error = true;
                            for (uint8_t i = 0; i < call_arg_count; ++i) {
                                writeBytecodeChunk(chunk, POP, line);
                            }
                            emitConstant(chunk, addNilConstant(chunk), line);
                            break;
                        }

                        AST* argNode = (receiver_offset < node->child_count) ? node->children[receiver_offset] : NULL;
                        InterfaceBoxingResult boxed = autoBoxInterfaceValue(
                            resolvedCast,
                            argNode,
                            chunk,
                            line,
                            functionName ? functionName : "",
                            true,
                            true);
                        if (boxed == INTERFACE_BOX_FAILED) {
                            break;
                        }
                        break;
                    }
                    if (call_arg_count != 1) {
                        fprintf(stderr, "%s: Compiler Error: Type cast '%s' expects exactly 1 argument (got %d).\n",
                                pscalLineName(line), pscalPlainName(functionName), call_arg_count);
                        compiler_had_error = true;
                        for (uint8_t i = 0; i < call_arg_count; ++i) {
                            writeBytecodeChunk(chunk, POP, line);
                        }
                        emitConstant(chunk, addNilConstant(chunk), line);
                    } else if (frontendIsPascal() && resolvedCast && resolvedCast->type == AST_POINTER_TYPE &&
                               node->children[receiver_offset] &&
                               isIntegerFamilyType(node->children[receiver_offset]->var_type)) {
                        /* PNode(i): a pointer that carries the integer. */
                        emitPascalCastBuiltin(chunk, "__pas_to_pointer", 1, line);
                    } else if (frontendIsPascal() && resolvedCast && resolvedCast->type == AST_POINTER_TYPE &&
                               node->children[receiver_offset] &&
                               node->children[receiver_offset]->var_type == TYPE_POINTER &&
                               pascalPointerViewType(resolvedCast) != TYPE_UNKNOWN) {
                        /* PW(@s[i]) for a type PW = ^Word: the pointer reads and
                         * writes Words over the bytes it points at. */
                        emitConstant(chunk, addIntConstant(chunk, (long long)pascalPointerViewType(resolvedCast)), line);
                        emitPascalCastBuiltin(chunk, "__pas_view_pointer", 2, line);
                    } else if (frontendIsPascal() && resolvedCast && pascalIsCharPointerType(resolvedCast) &&
                               node->children[receiver_offset] &&
                               pascalIsPCharSource(node->children[receiver_offset])) {
                        /* PC(s) for a type PC = ^Char: a PChar to s's characters. */
                        emitPascalToPChar(chunk, node->children[receiver_offset], line);
                    } else if (resolvedCast && resolvedCast->type == AST_ENUM_TYPE &&
                               resolvedCast->child_count > 0 && resolvedCast->children[0] &&
                               resolvedCast->children[0]->token) {
                        // An enum cast `T(k)` converts: `ord(k) + <T's first
                        // member>`, which the VM evaluates to the member of T
                        // with that ordinal (range-checked against T). It
                        // used to leave k as it was, so only a store into an
                        // enum variable converted it; `T(k) = rb` failed with
                        // "Operands not comparable" and `succ(T(0))` was 1.
                        AST* argNode = (receiver_offset < node->child_count) ? node->children[receiver_offset] : NULL;
                        bool already_t = argNode && argNode->var_type == TYPE_ENUM &&
                                         resolveTypeAlias(argNode->type_def) == resolvedCast;
                        if (!already_t) {
                            if (!argNode || !isIntegerFamilyType(argNode->var_type)) {
                                int ordIndex = ensureBuiltinStringConstants(chunk, "ord", NULL);
                                writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                                emitShort(chunk, (uint16_t)ordIndex, line);
                                writeBytecodeChunk(chunk, 1, line);
                            }
                            AST firstMember;
                            memset(&firstMember, 0, sizeof(AST));
                            firstMember.type = AST_VARIABLE;
                            firstMember.token = resolvedCast->children[0]->token;
                            firstMember.var_type = TYPE_ENUM;
                            firstMember.type_def = resolvedCast;
                            firstMember.parent = node;
                            compileRValue(&firstMember, chunk, line);
                            writeBytecodeChunk(chunk, ADD, line);
                        }
                    }
                    break;
                }
            }

            /* PChar(x) / PAnsiChar(x): a C-string pointer to a string's
             * characters, to an array of Char, or a pointer kept as it is. */
            if (!func_symbol && frontendIsPascal() && functionName && call_arg_count == 1 &&
                (strcasecmp(functionName, "pchar") == 0 || strcasecmp(functionName, "pansichar") == 0) &&
                !lookupType(functionName)) {
                AST* argNode = (receiver_offset < node->child_count) ? node->children[receiver_offset] : NULL;
                emitPascalToPChar(chunk, argNode, line);
                break;
            }

            /* string(x), AnsiString(x)...: Free Pascal's conversion of a Char,
             * a string or a PChar to a string. Other values are refused, as
             * fpc refuses them. */
            if (!func_symbol && frontendIsPascal() && functionName && pascalIsStringCastName(functionName)) {
                AST* argNode = (receiver_offset < node->child_count) ? node->children[receiver_offset] : NULL;
                VarType from = argNode ? argNode->var_type : TYPE_VOID;
                if (call_arg_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: Type cast '%s' expects exactly 1 argument (got %d).\n",
                            pscalLineName(line), pscalPlainName(functionName), call_arg_count);
                    compiler_had_error = true;
                    break;
                }
                if (from == TYPE_CHAR || from == TYPE_WIDECHAR) {
                    emitConstant(chunk, addStringConstant(chunk, ""), line);
                    writeBytecodeChunk(chunk, ADD, line);
                } else if (from == TYPE_POINTER || pascalIsCharArrayExpr(argNode)) {
                    emitPascalCastBuiltin(chunk, "__pas_pchar_to_string", 1, line);
                } else if (!isPascalStringType(from) && from != TYPE_VOID && from != TYPE_UNKNOWN) {
                    fprintf(stderr, "%s: Compiler Error: Type cast '%s' needs a Char, a string or a PChar, got %s.\n",
                            pscalLineName(line), pscalPlainName(functionName), varTypeToString(from));
                    compiler_had_error = true;
                }
                break;
            }

            /* Pascal value typecast to a standard type: Integer('A'), Char(65),
             * Boolean(1), Byte(300), Double(3). The argument is on the stack.
             * A real does not cast to an ordinal type (Trunc and Round do
             * that), as in Free Pascal. */
            /* Byte, Word, Char and the like are also built-ins, which skip
             * the cast below: a real still does not cast to one. */
            if (!func_symbol && frontendIsPascal() && isBuiltin(functionName) && call_arg_count == 1 &&
                pascalCastTargetType(functionName) != TYPE_VOID &&
                !isRealType(pascalCastTargetType(functionName)) &&
                receiver_offset < node->child_count && node->children[receiver_offset] &&
                isRealType(node->children[receiver_offset]->var_type)) {
                fprintf(stderr, "%s: Compiler Error: Type cast '%s' needs an ordinal value, got %s. Use Trunc or Round to turn a real into an integer.\n",
                        pscalLineName(line), pscalPlainName(functionName), varTypeToString(node->children[receiver_offset]->var_type));
                compiler_had_error = true;
                break;
            }
            if (!func_symbol && frontendIsPascal() && !isBuiltin(functionName) &&
                pascalCastTargetType(functionName) != TYPE_VOID) {
                VarType target = pascalCastTargetType(functionName);
                AST* argNode = (receiver_offset < node->child_count) ? node->children[receiver_offset] : NULL;
                VarType from = argNode ? argNode->var_type : TYPE_VOID;
                if (call_arg_count != 1) {
                    fprintf(stderr, "%s: Compiler Error: Type cast '%s' expects exactly 1 argument (got %d).\n",
                            pscalLineName(line), pscalPlainName(functionName), call_arg_count);
                    compiler_had_error = true;
                    for (uint8_t i = 0; i < call_arg_count; ++i) writeBytecodeChunk(chunk, POP, line);
                    emitConstant(chunk, addNilConstant(chunk), line);
                    break;
                }
                /* An argument whose type the annotation pass could not name is
                 * left to Ord at run time. */
                /* PtrUInt(p), LongWord(p): the integer Pointer(i) carried, or
                 * the address. */
                if (from == TYPE_POINTER && isIntegerFamilyType(target)) {
                    emitPascalCastBuiltin(chunk, "__pas_pointer_value", 1, line);
                    from = TYPE_UINT64;
                }
                bool from_ordinal = isOrdinalType(from) || from == TYPE_VOID || from == TYPE_UNKNOWN;
                if (!from_ordinal && !(isRealType(target) && isRealType(from))) {
                    fprintf(stderr, "%s: Compiler Error: Type cast '%s' needs %s value, got %s.%s\n",
                            pscalLineName(line), pscalPlainName(functionName),
                            isRealType(target) ? "a number or another ordinal" : "an ordinal",
                            varTypeToString(from),
                            isRealType(from) ? " Use Trunc or Round to turn a real into an integer." : "");
                    compiler_had_error = true;
                    break;
                }
                if (target == TYPE_CURRENCY) {
                    /* Currency(2.5) is a Currency, so Round(Currency(2.5)) rounds as one. */
                    if (from != TYPE_CURRENCY) {
                        if (!isIntegerFamilyType(from) && !isRealType(from)) emitPascalCastBuiltin(chunk, "ord", 1, line);
                        emitConstant(chunk, addIntConstant(chunk, (long long)TYPE_CURRENCY), line);
                        emitPascalCastBuiltin(chunk, "__pascal_to_ordinal", 2, line);
                    }
                    break;
                }
                if (isRealType(target)) {
                    /* Single(d) rounds to a Single, and Real(s) / 3 is a Double. */
                    if (!isRealType(from) || (from != target && (target == TYPE_FLOAT || from == TYPE_FLOAT))) {
                        if (!isRealType(from) && !isIntegerFamilyType(from)) emitPascalCastBuiltin(chunk, "ord", 1, line);
                        emitPascalCastBuiltin(chunk, target == TYPE_FLOAT ? "tofloat" : "real", 1, line);
                    }
                    break;
                }
                if (!isIntegerFamilyType(from) && from != target) {
                    emitPascalCastBuiltin(chunk, "ord", 1, line);
                }
                if (target == TYPE_BOOLEAN) {
                    if (from != TYPE_BOOLEAN) {
                        /* A Boolean is one byte, WordBool two, LongBool four:
                         * the cast keeps that many low bytes of a wider
                         * integer, so Boolean(256) is False, as in Free
                         * Pascal. */
                        long long mask = 0;
                        if (strcasecmp(functionName, "wordbool") == 0) mask = 0xFFFF;
                        else if (strcasecmp(functionName, "longbool") == 0) mask = 0xFFFFFFFFLL;
                        else if (strcasecmp(functionName, "qwordbool") != 0) mask = 0xFF;
                        if (mask && isIntegerFamilyType(from) && from != TYPE_BYTE &&
                            from != TYPE_INT8 && from != TYPE_UINT8 &&
                            !(mask >= 0xFFFF && (from == TYPE_WORD || from == TYPE_INT16 || from == TYPE_UINT16))) {
                            emitConstant(chunk, addIntConstant(chunk, mask), line);
                            writeBytecodeChunk(chunk, AND, line);
                        }
                        emitConstant(chunk, addIntConstant(chunk, 0), line);
                        writeBytecodeChunk(chunk, NOT_EQUAL, line);
                    }
                } else if (target == TYPE_CHAR || target == TYPE_WIDECHAR) {
                    if (target == TYPE_WIDECHAR && from != TYPE_WIDECHAR) {
                        /* WideChar(n): 16 bits, as Free Pascal's WideChar
                         * (chr's second argument asks for that). */
                        emitConstant(chunk, addIntConstant(chunk, 1), line);
                        emitPascalCastBuiltin(chunk, "chr", 2, line);
                    } else if (from != TYPE_CHAR && from != TYPE_WIDECHAR) {
                        emitPascalCastBuiltin(chunk, "chr", 1, line);
                    }
                } else {
                    emitConstant(chunk, addIntConstant(chunk, (long long)target), line);
                    emitPascalCastBuiltin(chunk, "__pascal_to_ordinal", 2, line);
                }
                break;
            }

            if (!func_symbol && call_arg_count == 0 && frontendIsPascal() &&
                strcasecmp(functionName, "pi") == 0 && !lookupGlobalSymbol(functionName)) {
                /* Free Pascal's Pi(). */
                Value piVal = makeDouble(3.14159265358979323846);
                emitConstant(chunk, addConstantToChunk(chunk, &piVal), line);
                break;
            }
            if (!func_symbol && isBuiltin(functionName)) {
                BuiltinRoutineType type = getBuiltinType(functionName);
                if (type == BUILTIN_TYPE_PROCEDURE) {
                    fprintf(stderr, "%s: Compiler Error: Built-in procedure '%s' cannot be used as a function in an expression.\n", pscalLineName(line), pscalPlainName(functionName));
                    compiler_had_error = true;
                    for (uint8_t i = 0; i < call_arg_count; ++i) writeBytecodeChunk(chunk, POP, line);
                    emitConstant(chunk, addNilConstant(chunk), line);
                } else if (type == BUILTIN_TYPE_FUNCTION) {
                    /* {$R+}: Chr's argument must be a Char's ordinal. */
                    if (call_arg_count == 1 && pascalRangeChecked(node) && strcasecmp(functionName, "chr") == 0 &&
                        pascalStoreNeedsRangeCheck(node->children[0], 0, 255, 0)) {
                        emitPascalRange(0, 255, 0, chunk, line);
                    }
                    int nameIndex = ensureBuiltinStringConstants(chunk, functionName, NULL);
                    writeBytecodeChunk(chunk, CALL_BUILTIN, line);
                    emitShort(chunk, (uint16_t)nameIndex, line);
                    writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);
                    /* {$R+}: Succ and Pred stay in the type of what they are given. */
                    long long first = 0, last = 0;
                    int kind = 0;
                    if (call_arg_count == 1 && pascalRangeChecked(node) &&
                        (strcasecmp(functionName, "succ") == 0 || strcasecmp(functionName, "pred") == 0) &&
                        pascalStoreRange(node->children[0]->type_def, node->children[0]->var_type, &first, &last, &kind) &&
                        (kind == 0 || kind == 3)) {
                        emitPascalRange(first, last, kind, chunk, line);
                    }
                } else {
                    // Fallback to indirect function pointer call: use variable's value as address.
                    AST tmpVar; memset(&tmpVar, 0, sizeof(AST));
                    tmpVar.type = AST_VARIABLE; tmpVar.token = node->token;
                    // Arguments are already compiled (above) and on the stack; now push callee address
                    compiling_call_target = true;
                    compileRValue(&tmpVar, chunk, line);
                    compiling_call_target = false;
                    writeBytecodeChunk(chunk, CALL_INDIRECT, line);
                    writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);
                }
            } else {
                char original_display_name[MAX_SYMBOL_LENGTH * 2 + 2];
                if (isCallQualified) {
                    const char *receiver_name = "<expr>";
                    if (node->left && node->left->token && node->left->token->value) {
                        receiver_name = node->left->token->value;
                    }
                    int max_symbol_segment = MAX_SYMBOL_LENGTH - 1;
                    snprintf(original_display_name, sizeof(original_display_name), "%.*s.%.*s",
                             max_symbol_segment, receiver_name,
                             max_symbol_segment, functionName);
                } else {
                    strncpy(original_display_name, functionName, sizeof(original_display_name)-1);
                    original_display_name[sizeof(original_display_name)-1] = '\0';
                }
                
                if (func_symbol) {

                    if (func_symbol->type == TYPE_VOID) {
                        fprintf(stderr, "%s: Compiler Error: Procedure '%s' cannot be used as a function.\n", pscalLineName(line), original_display_name);
                        compiler_had_error = true;
                        for (uint8_t i = 0; i < call_arg_count; ++i) writeBytecodeChunk(chunk, POP, line);
                        emitConstant(chunk, addNilConstant(chunk), line);
                    } else if (((!func_symbol && isBuiltin(functionName) &&
                                 (strcasecmp(functionName, "inc") == 0 || strcasecmp(functionName, "dec") == 0)))
                               ? !(call_arg_count == 1 || call_arg_count == 2)
                               : (func_symbol->arity != call_arg_count)) {
                        if (!func_symbol && isBuiltin(functionName) &&
                            (strcasecmp(functionName, "inc") == 0 || strcasecmp(functionName, "dec") == 0)) {
                            fprintf(stderr, "%s: Compiler Error: '%s' expects 1 or 2 argument(s) but %d were provided.\n",
                                    pscalLineName(line), original_display_name, call_arg_count);
                        } else {
                            fprintf(stderr, "%s: Compiler Error: Function '%s' expects %d arguments, got %d.\n",
                                    pscalLineName(line), original_display_name, func_symbol->arity, call_arg_count);
                        }
                        compiler_had_error = true;
                        for (uint8_t i = 0; i < call_arg_count; ++i) writeBytecodeChunk(chunk, POP, line);
                        emitConstant(chunk, addNilConstant(chunk), line);
                    } else {
                        captureForNestedCall(func_symbol);
                        int nameIndex = addStringConstant(chunk, functionName);
                        writeBytecodeChunk(chunk, CALL_USER_PROC, line);
                        emitShort(chunk, (uint16_t)nameIndex, line);
                        writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);
                    }
                    endMyselfSave(chunk, exprMyselfSaveSlot, line);
                } else {
                    // Fallback to indirect function pointer call: push callee address and perform indirect call
                    AST tmpVar; memset(&tmpVar, 0, sizeof(AST));
                    tmpVar.type = AST_VARIABLE; tmpVar.token = node->token;
                    compiling_call_target = true;
                    compileRValue(&tmpVar, chunk, line);
                    compiling_call_target = false;
                    writeBytecodeChunk(chunk, CALL_INDIRECT, line);
                    writeBytecodeChunk(chunk, (uint8_t)call_arg_count, line);
                }
            }
            break;
        }
        default:
            fprintf(stderr, "%s: Compiler warning: Unhandled AST node type %s in compileRValue.\n", pscalLineName(line), astTypeToString(node->type));
            emitConstant(chunk, addIntConstant(chunk, 0), line); // Push dummy 0
            break;
    }
}

/* One declaration of a Pascal unit's interface or implementation: a `var`
 * section's variables become globals (with their initial values), entered in
 * the global symbol table so the unit's routines compile against them. The
 * declaration may be a VAR_DECL or a compound of them. */
static void compilePascalUnitVarDecl(AST* decl, BytecodeChunk* chunk) {
    if (!decl || astNoRoomFor(decl)) return;
    if (decl->type == AST_COMPOUND) {
        for (int i = 0; i < decl->child_count; i++) {
            compilePascalUnitVarDecl(decl->children[i], chunk);
        }
        return;
    }
    if (decl->type != AST_VAR_DECL) return;
    AST* type_specifier_node = decl->right;
    AST* actual_type_def_node = type_specifier_node;
    if (actual_type_def_node && actual_type_def_node->type == AST_TYPE_REFERENCE &&
        actual_type_def_node->token) {
        AST* resolved = lookupTypeChain(actual_type_def_node->token->value);
        if (resolved) actual_type_def_node = resolved;
    }
    for (int i = 0; i < decl->child_count; i++) {
        AST* name_node = decl->children[i];
        if (!name_node || !name_node->token || !name_node->token->value) continue;
        const char* name = name_node->token->value;
        if (!lookupGlobalSymbol(name)) {
            insertGlobalSymbol(name, decl->var_type, type_specifier_node);
        }
        if (pascalInitHasRecordLiteral(decl->left)) {
            emitGlobalVarDefinition(decl, name_node, type_specifier_node, actual_type_def_node,
                                    chunk, false);
            BytecodeChunk* saved = current_init_chunk;
            current_init_chunk = chunk;
            AST* target = newASTNode(AST_VARIABLE, name_node->token);
            setTypeAST(target, decl->var_type);
            target->type_def = type_specifier_node;
            pascalEmitStructuredInit(target, decl->left, type_specifier_node, getLine(decl));
            freeAST(target);
            current_init_chunk = saved;
            continue;
        }
        emitGlobalVarDefinition(decl, name_node, type_specifier_node, actual_type_def_node,
                                chunk, decl->left != NULL);
    }
}

/* The variables of a unit's interface or implementation, and its constants that the parser has no value for: arrays. */
static void compileUnitDeclarations(AST* section, BytecodeChunk* chunk) {
    if (!section || section->type != AST_COMPOUND) return;
    for (int i = 0; i < section->child_count; i++) {
        AST* decl = section->children[i];
        if (!decl) continue;
        if (decl->type == AST_CONST_DECL && decl->token && decl->token->value) {
            if (!findCompilerConstant(decl->token->value)) compileNode(decl, chunk, getLine(decl));
        } else {
            compilePascalUnitVarDecl(decl, chunk);
        }
    }
}

static void compileUnitPart(AST* unit_ast, BytecodeChunk* outputChunk, bool implementation) {
    if (!unit_ast || !outputChunk || unit_ast->type != AST_UNIT) return;
    AST* impl_block = unit_ast->extra;
    if (implementation && (!impl_block || impl_block->type != AST_COMPOUND)) return;

    bool vtable_state_pushed = false;
    if (tracked_vtable_chunk != NULL) {
        vtable_state_pushed = pushVTableTrackerState(outputChunk);
    } else {
        initializeVTableTracker(outputChunk);
    }

    // Set the compilation context for qualified lookups
    const char* outer_unit = current_compilation_unit_name;
    current_compilation_unit_name = unit_ast->token ? unit_ast->token->value : NULL;
    compiler_had_error = false;

    /* The unit's own variables, from its interface and its implementation,
     * are globals defined (and initialized) here, in the code that runs before
     * the program's, so the unit's routines and the program both reach them. */
    if (frontendIsPascal()) {
        exportUnitEnumMembers(unit_ast);
        compileUnitDeclarations(implementation ? impl_block : unit_ast->left, outputChunk);
    }

    for (int i = 0; implementation && i < impl_block->child_count; i++) {
        AST* decl_node = impl_block->children[i];
        if (decl_node && (decl_node->type == AST_PROCEDURE_DECL || decl_node->type == AST_FUNCTION_DECL)) {
            compileNode(decl_node, outputChunk, getLine(decl_node));
        }
    }

    /* The unit's initialization block runs here too: after its variables are
     * defined and before the program's own code, as in Free Pascal. */
    if (implementation && frontendIsPascal() && unit_ast->right && unit_ast->right->type == AST_COMPOUND &&
        unit_ast->right->child_count > 0) {
        compileNode(unit_ast->right, outputChunk, getLine(unit_ast->right));
    }

    /* The program's own compile starts with a clean slate; the front end looks at this count. */
    if (compiler_had_error) pascal_semantic_error_count++;

    // Reset the context after finishing the unit
    current_compilation_unit_name = outer_unit;

    if (vtable_state_pushed) {
        popVTableTrackerState();
    }
}

void compileUnitInterface(AST* unit_ast, BytecodeChunk* outputChunk) {
    compileUnitPart(unit_ast, outputChunk, false);
}

void compileUnitImplementation(AST* unit_ast, BytecodeChunk* outputChunk) {
    compileUnitPart(unit_ast, outputChunk, true);
}

void finalizeBytecode(BytecodeChunk* chunk) {

    if (!procedure_table || !chunk || !chunk->code) return;

    for (int offset = 0; offset < chunk->count; ) {
        uint8_t opcode = chunk->code[offset];

        if (opcode == CALL) {
            // Ensure we can read the full CALL instruction
            if (offset + 7 >= chunk->count) {
                fprintf(stderr, "Compiler Error: Malformed CALL instruction at offset %d.\n", offset);
                compiler_had_error = true;
                break;
            }

            uint32_t address = ((uint32_t)chunk->code[offset + 3] << 24) |
                                ((uint32_t)chunk->code[offset + 4] << 16) |
                                ((uint32_t)chunk->code[offset + 5] << 8) |
                                (uint32_t)chunk->code[offset + 6];

            // Check if this is a placeholder that needs patching.
            if (address == 0xFFFFFFFF) {
                uint16_t name_index = (uint16_t)((chunk->code[offset + 1] << 8) |
                                                 chunk->code[offset + 2]);
                if (name_index >= chunk->constants_count) {
                    fprintf(stderr, "Compiler Error: Invalid name index in CALL at offset %d.\n", name_index);
                    compiler_had_error = true;
                    offset += 8; // Skip this malformed instruction
                    continue;
                }

                Value name_val = chunk->constants[name_index];
                if (VALUE_TYPE(name_val) != TYPE_STRING) {
                    fprintf(stderr, "Compiler Error: Constant at index %d is not a string for CALL.\n", name_index);
                    compiler_had_error = true;
                    offset += 8; // Skip
                    continue;
                }

                const char* proc_name = AS_STRING(name_val);

                // The procedure table stores all routine names in lowercase.
                // Convert the looked-up name to lowercase before searching.
                char lookup_name[MAX_SYMBOL_LENGTH];
                strncpy(lookup_name, proc_name, sizeof(lookup_name) - 1);
                lookup_name[sizeof(lookup_name) - 1] = '\0';
                toLowerString(lookup_name);

                // Directly search the global procedure table instead of relying on
                // lookupProcedure(), which depends on current_procedure_table.
                Symbol* symbol_to_patch = hashTableLookup(procedure_table, lookup_name);
                symbol_to_patch = resolveSymbolAlias(symbol_to_patch);

                if (symbol_to_patch && symbol_to_patch->is_defined) {
                    // Patch the address in place. The address occupies bytes offset+3..offset+6.
                    patchInt32(chunk, offset + 3, (uint32_t)symbol_to_patch->bytecode_address);
                } else {
                    fprintf(stderr, "Compiler Error: Procedure '%s' was called but never defined.\n", pscalPlainName(proc_name));
                    compiler_had_error = true;
                }
            }
            offset += 8; // Advance past the 8-byte CALL instruction
        } else {
            // For any other instruction, use the new helper to get the correct length and advance the offset.
            offset += getInstructionLength(chunk, offset);
        }
    }
}
