// src/compiler/bytecode.h
//
//  bytecode.h
//  Pscal
//
//  Created by Michael Miller on 5/18/25.
//

#ifndef PSCAL_BYTECODE_H
#define PSCAL_BYTECODE_H

#include "core/types.h" // For Value struct, as constants will be Values
#include "symbol/symbol.h" // For HashTable definition
#include "common/frontend_kind.h" // For the chunk's frontend_kind
#include <stdatomic.h>
#include <stdio.h>

// VM 2.0 Phase 1e legacy width: GET_GLOBAL_CACHED/SET_GLOBAL_CACHED/
// GET_GLOBAL16_CACHED/SET_GLOBAL16_CACHED (opcodes.def 0x28-0x2B) reserved
// this many in-stream bytes for a self-patched Symbol* before VM 2.0 Phase
// 2a moved the cache out to a per-chunk side table (CacheSlot, below). Those
// four opcodes are retired holes now -- never emitted, never executed -- but
// their operand-spec strings ("kC"/"KC") keep this macro alive so a legacy
// standalone .bc disassembly still reports their original 10/11-byte width
// instead of misreading it.
#define GLOBAL_INLINE_CACHE_SLOT_SIZE 8
_Static_assert(sizeof(Symbol*) <= GLOBAL_INLINE_CACHE_SLOT_SIZE,
               "GLOBAL_INLINE_CACHE_SLOT_SIZE is too small for Symbol* pointers");

// VM 2.0 Phase 2a: per-chunk global-access inline-cache side table (plan
// Docs/pscal_vm2_plan.md §5.6). GET_GLOBAL/SET_GLOBAL/GET_GLOBAL16/
// SET_GLOBAL16 each carry a cache_id:u16 operand (opcodes.def's 'c' spec
// letter) indexing this table instead of embedding a patchable Symbol* in
// the instruction stream. `symbol` is NULL until the first successful
// resolution of that call site's global name.
typedef struct {
    struct Symbol_s* symbol;
} CacheSlot;

// VM 2.0 Phase 2b: per-chunk global-variable slot table (plan
// Docs/pscal_vm2_plan.md §5.7). Every distinct global name compiled by an
// AST frontend (Pascal/Rea/CLike/Aether -- exsh never emits global-access
// opcodes at all, see the link step's module comment) is assigned a slot
// index by the load-time link step; GET_GSLOT/SET_GSLOT/GET_GSLOT_ADDRESS
// index this table directly with no name hash and no "populated?" branch,
// unlike the Phase 2a CacheSlot side table this supersedes for global
// access (CacheSlot itself is not removed: it remains live infrastructure
// for a future Phase 8 quickening state machine, just with no current
// caller now that GET_GLOBAL/SET_GLOBAL and their 16-bit/cached variants
// are retired).
//
// Deliberate deviation from the plan sketch's literal "Value globals[]":
// the slot payload is a Symbol* (heap-owned, the same Symbol struct the
// pre-2b hash-table design already allocated) rather than a raw Value,
// because DEFINE_GLOBAL_SLOT/SET_GSLOT need type/type_def to construct and
// coerce array, record, file and pointer values via the existing
// makeValueForType()/updateSymbolDirect() machinery -- flattening to a bare
// Value would require re-deriving that metadata in a second, parallel
// per-slot table anyway, for no observable benefit (the "no hash, no
// cache-miss branch" goal is achieved by the slot *index*, not by the
// payload's shape).
typedef struct {
    struct Symbol_s* symbol; // owned; NULL until populated (see bytecode_link.c)
    // Code offset of the DEFINE_GLOBAL_SLOT instruction that last populated
    // `symbol`, or -1 if none has (link-time-resolved const/enum/unit slots
    // keep -1). A block-scoped declaration in a top-level loop body compiles
    // to a DEFINE inside the loop, so it re-runs every iteration; comparing
    // this against the executing instruction's offset tells that re-entry
    // apart from a genuine second declaration of the same name elsewhere in
    // the program, which comes from a different instruction. Runtime-only
    // bookkeeping: never serialized, reset to -1 by the link step.
    int define_pc;
} GlobalSlot;

// --- Opcode Definitions ---
// The opcode page is generated from compiler/opcodes.def — the single source
// of truth for opcode names, ordinals, operand encodings and stack effects.
// Add or change opcodes THERE, never here.  Per-instruction semantics and
// payload layouts are documented in opcodes.def and in
// Docs/pscal_vm_manual/pscal_vm_manual_ch3.md.
typedef enum {
#define OP(name, value, operands, stack_in, stack_out) name = value,
#include "compiler/opcodes.def"
#undef OP
    OPCODE_COUNT        // Total number of opcodes (must remain last)
} OpCode;

// Every published ordinal is pinned: editing a value in opcodes.def (or
// hand-editing this header) breaks the build instead of silently renumbering
// the ISA that on-disk bytecode caches depend on.
#define OP(name, value, operands, stack_in, stack_out) \
    _Static_assert((int)name == (value), \
                   "opcode " #name " drifted from its published ordinal " #value);
#include "compiler/opcodes.def"
#undef OP

enum {
    PSCAL_OPCODE_DEF_ENTRY_COUNT = 0
#define OP(name, value, operands, stack_in, stack_out) + 1
#include "compiler/opcodes.def"
#undef OP
};
_Static_assert((int)PSCAL_OPCODE_DEF_ENTRY_COUNT == (int)OPCODE_COUNT,
               "opcodes.def must define every ordinal exactly once (no holes, no duplicates)");
_Static_assert(OPCODE_COUNT == 0x97,
               "published opcode page is 0x00-0x69 (0x64-0x67: VM 2.0 Phase 2b slot-"
               "addressed globals; 0x68: PUSH_TYPE_DEFAULT; 0x69: FORMAT_VALUE16), then "
               "the load-time fused opcodes 0x6A-0x94 (never on disk), then 0x95: "
               "INIT_FIELD_ARRAY16, 0x96: WIDE_LOCAL; "
               "append new opcodes after WIDE_LOCAL and update this assert deliberately");
// The load-time fused opcodes (see opcodes.def): rejected in loaded bytecode.
#define PSCAL_FIRST_FUSED_OPCODE LOCAL_LOCAL_OP
#define PSCAL_LAST_FUSED_OPCODE CONST_ELEM_LOAD
// The instruction a fused opcode was written over (its run's first).
static inline uint8_t pscalFusedFirstOpcode(uint8_t op) {
    if (op < PSCAL_FIRST_FUSED_OPCODE || op > PSCAL_LAST_FUSED_OPCODE) return op;
    if (op == STORE_LOCAL || op == LOCAL_ADDR_LOAD || op == LOCAL_FIELD_LOAD || op == LOCAL_FIELD_STORE ||
        op == FIELD_ELEM_LOAD_LOCAL || op == FIELD_ELEM_STORE_LOCAL)
        return GET_LOCAL_ADDRESS;
    if (op == DUP_STORE_LOCAL_POP) return DUP;
    if (op == TOP_CONST_OP) return CONSTANT;
    if (op == CONST_ELEM_LOAD) return CONSTANT;
    if (op == RESET_LOCAL_CONST) return RESET_LOCAL;
    return GET_LOCAL;
}

// Per-opcode metadata generated from compiler/opcodes.def.  `operands` is the
// encoding-spec string documented at the top of opcodes.def ("?" = variable
// length with bespoke decode logic); stack_in/stack_out use -1 for
// operand-dependent effects.
typedef struct {
    const char* name;
    const char* operands;
    int8_t stack_in;
    int8_t stack_out;
} OpcodeInfo;

// Returns the metadata row for an opcode, or NULL if it is not a valid opcode.
const OpcodeInfo* pscalOpcodeInfo(uint8_t opcode);
// Total operand bytes implied by an encoding-spec string, or -1 for
// variable-length ("?") specs.
int pscalOpcodeOperandSpecLength(const char* operands);

// A PUSH_TYPE_DEFAULT site's default value, built on the first execution of
// any site with the same (type, type-name constant) and then pushed as a
// shared, copy-on-write copy, exactly as CONSTANT pushes a pooled constant.
// Chained per type-name constant, one entry per VarType used with it.
typedef struct TypeDefaultProto {
    uint8_t type;
    Value value;
    struct TypeDefaultProto* next;
} TypeDefaultProto;

// One entry of BytecodeChunk.field_hints (see there).
typedef struct FieldIndexHint {
    _Atomic uint32_t index_plus_one; // 0: no hint yet
    _Atomic(const char*) name;       // the field's interned name
} FieldIndexHint;

// --- Bytecode Chunk Structure ---
// A "chunk" represents a compiled piece of code (e.g., a procedure, function, or the main program block)
typedef struct BytecodeChunk_s {
    uint32_t version;   // VM bytecode version this chunk targets
    // Which frontend's source-language conventions this chunk was compiled
    // under -- most visibly whether strings index from 0 (Aether, shell) or
    // from 1 (Pascal, rea, clike), but also which wording array-bounds
    // diagnostics use and how the thread-introspection builtins report a
    // pooled worker. A fresh compile gets frontendGetKind() in
    // initBytecodeChunk(); a chunk read back off disk gets whatever the PSB3
    // header recorded (cache.c). This travels with the chunk, rather than
    // being read out of the process-global frontendGetKind(), because a host
    // that has no frontend of its own -- `pscalvm prog.bc` -- would otherwise
    // have to guess, and guessing "Pascal" made every Aether string index and
    // `loop ch in s` fail with an off-by-one out-of-bounds error.
    // FRONTEND_KIND_UNKNOWN means the producer didn't say, which every
    // frontend predicate already treats exactly like Pascal.
    FrontendKind frontend_kind;
    int count;          // Number of bytes currently in use in 'code'
    int capacity;       // Allocated capacity for 'code'
    uint8_t* code;      // The array of bytecode instructions and operands

    int constants_count; // Number of constants currently in use
    int constants_capacity; // Allocated capacity for 'constants'
    Value* constants;   // Array of constants (Value structs: numbers, strings)
    int* builtin_lowercase_indices; // Maps string constant indices to their lowercase copies (-1 if not a builtin)
    // Maps string constant indices to resolved builtin ids (-2 unknown, -1
    // unresolved). Populated lazily at runtime by interpretBytecode()'s
    // CALL_BUILTIN handler, which can run concurrently on this shared chunk
    // from multiple TaskSpawn'd worker VMs -- _Atomic so that unlocked
    // fast-path reads and the compute-and-populate write are race-free
    // under ThreadSanitizer (the writes are idempotent, so no mutex is
    // needed, just atomicity).
    _Atomic int* builtin_resolved_ids;

    int cache_count;    // Number of GET/SET_GLOBAL[16] cache sites the compiler emitted (compile-time constant);
                        // always 0 for chunks compiled post-Phase-2b (no opcode carries a 'c' operand anymore)
    CacheSlot* caches;  // Per-chunk runtime side table, sized cache_count; allocated lazily on first execution
    // Field lookups by name (GET_FIELD_ADDRESS*, LOAD_FIELD_VALUE_BY_NAME*):
    // one hint per constant-pool entry, the index the named field had in the
    // last record searched and that field's interned name. A hint is used only
    // when the field at that index still has that interned name, so a racy or
    // stale one costs a search, never a wrong field. Allocated with `caches`
    // on first execution (sized field_hint_count = constants_count then);
    // unused under -O0.
    struct FieldIndexHint* field_hints;
    int field_hint_count;
    // PUSH_TYPE_DEFAULT prototypes, built at runtime (vm.c): chains indexed
    // by type-name constant, sized type_defaults_count. An entry never moves
    // once built, so a VM can use it after dropping the lock.
    TypeDefaultProto** type_defaults;
    int type_defaults_count;

    // VM 2.0 Phase 2b (plan §5.7): global-variable slot table. Populated by
    // the load-time link step (compiler/bytecode_link.c), which runs once
    // per chunk -- see `globals_linked` below -- before the chunk is
    // verified (loaded path) or executed (all paths). Unlike `caches`,
    // these are NOT lazily allocated at first execution: `global_slots`
    // must exist (with const-global entries already populated) before
    // pscalVerifyBytecodeChunk() can validate 's'-spec operands, and before
    // disassembly (which never executes the chunk at all) can print slot
    // names. Sizing/allocation happens once, synchronously, on the single
    // thread doing the compile or cache-load -- before the chunk is ever
    // handed to interpretBytecode() or shared with a THREAD_CREATE-spawned
    // VM -- so no locking is needed for the allocation itself; the *values*
    // subsequently written into global_slots[i].symbol by DEFINE_GLOBAL_SLOT
    // at runtime still go through the run's lock, as in the pre-2b design.
    int global_slot_count;         // Number of distinct globals (link-time constant)
    GlobalSlot* global_slots;      // Per-slot Symbol* payload, sized global_slot_count
    bool* global_slot_is_const;    // Per-slot const bit, sized global_slot_count; checked by SET_GSLOT
    char** global_slot_names;      // Per-slot lowercased name (owned), sized global_slot_count;
                                    // for the disassembler and error messages only -- never consulted
                                    // by GET_GSLOT/SET_GSLOT, which use the slot index directly
    int global_myself_slot;        // Slot reserved for the "myself" receiver, or -1 if this chunk
                                    // never references it. "myself" is per-VM-thread state
                                    // (vm->threadMyself), NOT shared chunk-level storage, so it is
                                    // never actually stored in global_slots -- this field only lets
                                    // GET_GSLOT/SET_GSLOT/GET_GSLOT_ADDRESS recognize the slot and
                                    // divert to the threadMyself path in O(1), same as the pre-2b
                                    // vmNameIsMyself() string check but without the strcasecmp.
    int global_pas_exc_pending_slot;  // Slot for "__pas_exc_pending", or -1; see vmPasExceptionPending()
    int global_pas_exc_message_slot;  // Slot for "__pas_exc_message", or -1
    int global_pas_exc_class_slot;    // Slot for "__pas_exc_class", or -1
    int global_text_attr_slot;        // Slot of crt's TextAttr once it is defined, or -1
    bool globals_linked;           // One-time guard: has the link step already run for this chunk?

    atomic_bool prepared_for_execution; // One-time-init guard for `caches` allocation (and, in PSCAL_VM_CODE_PROTECT
                                        // builds, for mprotect'ing `code` read-only) -- see interpretBytecode().
                                        // Atomic: it is read outside the lock (double-checked).
    bool code_is_mapped;   // true if `code` is an mmap'd buffer (PSCAL_VM_CODE_PROTECT) rather than malloc'd
    size_t code_map_size;  // valid only when code_is_mapped

    // Optional: For debugging runtime errors
    char* source_path;     // Owning source path label for human-facing diagnostics
    // Where the code of another source file (a module) starts, in order; a NULL
    // path is the chunk's own. Empty for a program of one file.
    struct BytecodeFileSpan { int start; const char* path; }* file_spans; // paths are interned
    int file_span_count;
    const char* emit_file; // what writeBytecodeChunk last saw (not owned)
    int* lines;         // Array storing the source line number for each byte of code
    // For addConstantToChunk: where a constant of a given value is. A hash table of positions in `constants`, -1 for a
    // free place, with the first `constant_index_count` constants in it.
    int* constant_index;
    int constant_index_size;  // 0 or a power of two
    int constant_index_count;
} BytecodeChunk;

// --- Function Prototypes for BytecodeChunk ---
void initBytecodeChunk(BytecodeChunk* chunk);
// One for a program that runs. Not on the stack: in the app a kill can end the main program's thread before the others.
BytecodeChunk* newBytecodeChunk(void);
void deleteBytecodeChunk(BytecodeChunk* chunk);
// The file that the code written from now on comes from; NULL is the chunk's
// own. The string must live until the next call.
void bytecodeSetEmitFile(const char* path);
// The file that the code at `offset` comes from: a module's, else source_path.
const char* bytecodeFileAt(const BytecodeChunk* chunk, size_t offset);
void writeBytecodeChunk(BytecodeChunk* chunk, uint8_t byte, int line); // Add byte to chunk
void freeBytecodeChunk(BytecodeChunk* chunk);
int addConstantToChunk(BytecodeChunk* chunk, const Value* value); // Add a value to constant pool, return index
void disassembleBytecodeChunk(BytecodeChunk* chunk, const char* name, HashTable* procedureTable);
const char* bytecodeDisplayNameForPath(const char* path);
int disassembleInstruction(BytecodeChunk* chunk, int offset, HashTable* procedureTable);
// The disassembler's text for one instruction, without its offset and line, and for a constant.
void pscalPrintInstruction(FILE* out, BytecodeChunk* chunk, int offset, HashTable* procedureTable);
void pscalPrintConstant(FILE* out, const Value* value);
// The routine that starts at an offset, or NULL.
const char* pscalRoutineNameAt(HashTable* procedureTable, int offset);
// True for the fake base_type_node markers (OWNED_POINTER_SENTINEL and the
// string_sentinels.h set) that tag a pointer whose target is not a typed
// Value reached through a real type AST: a character, a byte, a length
// query, a shell function or an opaque address. Of these only an
// OWNED_POINTER_SENTINEL address is itself a Value.
bool isPointerSentinel(const struct AST* base);
void emitShort(BytecodeChunk* chunk, uint16_t value, int line);
void emitInt32(BytecodeChunk* chunk, uint32_t value, int line);
void patchShort(BytecodeChunk* chunk, int offset_in_code, uint16_t value);
void patchInt32(BytecodeChunk* chunk, int offset_in_code, uint32_t value);
int getInstructionLength(BytecodeChunk* chunk, int offset);
// Shared decode logic behind getInstructionLength(); see bytecode.c for the
// exact contract. Used by the Phase 1e verifier (bytecode_verify.c) to tell
// truncated variable-length instructions apart from well-formed ones.
// Whether the instruction begins with a local slot, so that WIDE_LOCAL may hold it.
bool pscalOpcodeHasSlot(uint8_t opcode);
bool pscalDecodeInstructionLength(const BytecodeChunk* chunk, int offset, int* out_length);
void setBuiltinLowercaseIndex(BytecodeChunk* chunk, int original_idx, int lowercase_idx);
int getBuiltinLowercaseIndex(const BytecodeChunk* chunk, int original_idx);
void setBytecodeChunkSourcePath(BytecodeChunk* chunk, const char* path);
// Releases chunk->code, whether it's a plain malloc/realloc'd buffer or an
// mmap'd one (see pscalProtectChunkCode). Every teardown path that used to
// free(chunk->code) directly must go through this instead.
void pscalReleaseChunkCode(BytecodeChunk* chunk);
// VM 2.0 Phase 2a (plan §5.6): mprotect(PROT_READ) chunk->code in
// PSCAL_VM_CODE_PROTECT builds; a no-op returning true otherwise. See
// bytecode.c for the full contract.
bool pscalProtectChunkCode(BytecodeChunk* chunk);

#endif // PSCAL_BYTECODE_H
