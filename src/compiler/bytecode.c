// src/compiler/bytecode.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // For memcpy
#include <stdint.h>
#include <sys/mman.h> // For pscalProtectChunkCode/pscalReleaseChunkCode (PSCAL_VM_CODE_PROTECT)
#include <unistd.h>   // For sysconf(_SC_PAGESIZE)

#include "compiler/bytecode.h"
#include <math.h>
#include "core/types.h"
#include "core/utils.h"    // For freeValue, varTypeToString
#include "symbol/symbol.h" // For Symbol struct, HashTable, lookupSymbolIn
#include "vm/vm.h"         // For HostFunctionID type (used in CALL_HOST cast)
#include "vm/string_sentinels.h" // For printing pointer constants
#include "core/globals.h"
#include "backend_ast/builtin.h"
#include "core/version.h"
#include "core/diagmap.h"

// initBytecodeChunk, freeBytecodeChunk, reallocate, writeBytecodeChunk,
// addConstantToChunk, emitShort, patchShort from your provided file.

// --- Opcode metadata (generated from compiler/opcodes.def) ---
static const OpcodeInfo kOpcodeInfoTable[OPCODE_COUNT] = {
#define OP(name, value, operands, stack_in, stack_out) \
    [value] = { #name, operands, stack_in, stack_out },
#include "compiler/opcodes.def"
#undef OP
};

const OpcodeInfo* pscalOpcodeInfo(uint8_t opcode) {
    if (opcode >= OPCODE_COUNT) {
        return NULL;
    }
    return &kOpcodeInfoTable[opcode];
}

int pscalOpcodeOperandSpecLength(const char* operands) {
    if (!operands) {
        return -1;
    }
    int length = 0;
    for (const char* p = operands; *p; ++p) {
        switch (*p) {
            case 'b':
            case 'i':
            case 'k':
                length += 1;
                break;
            case 'w':
            case 'K':
            case 'c':
            case 's':
                length += 2;
                break;
            case 'j':
            case 'f':
            case 'W':
                length += 4;
                break;
            case 'C':
                length += GLOBAL_INLINE_CACHE_SLOT_SIZE;
                break;
            default: // '?' (or anything unrecognized): variable-length payload
                return -1;
        }
    }
    return length;
}

void initBytecodeChunk(BytecodeChunk* chunk) { // From all.txt
    chunk->version = pscal_vm_version();
    /* Stamp the compiling frontend onto the chunk here, once, so every
     * producer picks it up for free: each frontend's main() has already
     * pushed its kind by the time it builds a chunk, and cache.c writes
     * whatever this says into the PSB3 header. A loader overwrites it from
     * the header; a tool that assembles a chunk without a frontend (pscalasm)
     * clears it back to FRONTEND_KIND_UNKNOWN itself. */
    chunk->frontend_kind = frontendGetKind();
    chunk->count = 0;
    chunk->capacity = 0;
    chunk->code = NULL;
    chunk->lines = NULL;
    chunk->constants_count = 0;
    chunk->constants_capacity = 0;
    chunk->constants = NULL;
    chunk->builtin_lowercase_indices = NULL;
    chunk->builtin_resolved_ids = NULL;
    chunk->cache_count = 0;
    chunk->caches = NULL;
    chunk->field_hints = NULL;
    chunk->field_hint_count = 0;
    chunk->type_defaults = NULL;
    chunk->type_defaults_count = 0;
    chunk->global_slot_count = 0;
    chunk->global_slots = NULL;
    chunk->global_slot_is_const = NULL;
    chunk->global_slot_names = NULL;
    chunk->global_myself_slot = -1;
    chunk->global_pas_exc_pending_slot = -1;
    chunk->global_pas_exc_message_slot = -1;
    chunk->global_pas_exc_class_slot = -1;
    chunk->global_text_attr_slot = -1;
    chunk->globals_linked = false;
    chunk->prepared_for_execution = false;
    chunk->code_is_mapped = false;
    chunk->code_map_size = 0;
    chunk->source_path = NULL;
    chunk->file_spans = NULL;
    chunk->file_span_count = 0;
    chunk->emit_file = NULL;
    chunk->constant_index = NULL;
    chunk->constant_index_size = 0;
    chunk->constant_index_count = 0;
  //  chunk->lines = 0;
}

// Releases `chunk->code` regardless of whether it's a plain malloc'd/
// realloc'd buffer (the normal case, and the only case before a chunk has
// been prepared for execution) or an mmap'd, mprotect'd buffer
// (PSCAL_VM_CODE_PROTECT builds, after pscalProtectChunkCode() has run --
// see vm.c's interpretBytecode()). Every call site that used to `free(chunk->code)`
// directly must go through this instead, since calling plain free() on an
// mmap'd region is undefined behavior.
void pscalReleaseChunkCode(BytecodeChunk* chunk) {
    if (!chunk) return;
    if (chunk->code) {
        if (chunk->code_is_mapped) {
            munmap(chunk->code, chunk->code_map_size);
        } else {
            free(chunk->code);
        }
    }
    chunk->code = NULL;
    chunk->code_is_mapped = false;
    chunk->code_map_size = 0;
}

void freeBytecodeChunk(BytecodeChunk* chunk) { // From all.txt
    pscalReleaseChunkCode(chunk);
    free(chunk->lines);
    free(chunk->source_path);
    free(chunk->file_spans);
    for (int i = 0; i < chunk->constants_count; i++) {
        freeValue(&chunk->constants[i]);
    }
    free(chunk->constants);
    free(chunk->constant_index);
    free(chunk->builtin_lowercase_indices);
    free(chunk->builtin_resolved_ids);
    free(chunk->caches);
    free(chunk->field_hints);
    for (int i = 0; i < chunk->type_defaults_count; i++) {
        for (TypeDefaultProto* proto = chunk->type_defaults[i]; proto;) {
            TypeDefaultProto* next = proto->next;
            freeValue(&proto->value);
            free(proto);
            proto = next;
        }
    }
    free(chunk->type_defaults);
    if (chunk->global_slot_names) {
        for (int i = 0; i < chunk->global_slot_count; i++) free(chunk->global_slot_names[i]);
        free(chunk->global_slot_names);
    }
    free(chunk->global_slots);
    free(chunk->global_slot_is_const);
    initBytecodeChunk(chunk);
}

BytecodeChunk* newBytecodeChunk(void) {
    BytecodeChunk* chunk = (BytecodeChunk*)calloc(1, sizeof(BytecodeChunk));
    if (!chunk) {
        fprintf(stderr, "Out of memory for the program's bytecode.\n");
        EXIT_FAILURE_HANDLER();
        return NULL;
    }
    initBytecodeChunk(chunk);
    return chunk;
}

void deleteBytecodeChunk(BytecodeChunk* chunk) {
    if (chunk) {
        freeBytecodeChunk(chunk);
        free(chunk);
    }
}

const char* bytecodeDisplayNameForPath(const char* path) {
    if (!path) {
        return NULL;
    }

    const char* trimmed = path;
    const char* tests_sub = strstr(path, "/Tests/");
    if (tests_sub) {
        trimmed = tests_sub + 7; // skip "/Tests/"
    } else {
        const char* tests_back_sub = strstr(path, "\\Tests\\");
        if (tests_back_sub) {
            trimmed = tests_back_sub + 7; // skip "\\Tests\\"
        } else if (strncmp(path, "Tests/", 6) == 0) {
            trimmed = path + 6;
        } else if (strncmp(path, "Tests\\", 6) == 0) {
            trimmed = path + 6;
        }
    }

    // Only the separators after a trimmed Tests prefix: an absolute path with
    // no Tests component keeps its leading "/".
    if (trimmed != path) {
        while (*trimmed == '/' || *trimmed == '\\') {
            ++trimmed;
        }
    }

    if (*trimmed == '\0') {
        return path;
    }
    return trimmed;
}

static void* reallocate(void* pointer, size_t oldSize, size_t newSize) { // From all.txt
    (void)oldSize;
    if (newSize == 0) {
        free(pointer);
        return NULL;
    }
    void* result = realloc(pointer, newSize);
    if (result == NULL) {
        fprintf(stderr, "Memory allocation error (realloc failed)\n");
        EXIT_FAILURE_HANDLER();
        return NULL;
    }
    return result;
}

static const char* formatInlineCachePointer(uintptr_t cached, char* buffer, size_t bufferSize) {
    if (cached == (uintptr_t)0) {
        return "0x0";
    }

    if (bufferSize == 0) {
        return "";
    }

    snprintf(buffer, bufferSize, "%p", (void*)cached);
    buffer[bufferSize - 1] = '\0';
    return buffer;
}

void setBytecodeChunkSourcePath(BytecodeChunk* chunk, const char* path) {
    char* copy = NULL;
    size_t len;

    if (!chunk) {
        return;
    }
    free(chunk->source_path);
    chunk->source_path = NULL;
    if (!path) {
        return;
    }
    len = strlen(path);
    copy = (char*)malloc(len + 1);
    if (!copy) {
        fprintf(stderr, "Memory allocation error (source path copy failed)\n");
        EXIT_FAILURE_HANDLER();
        return;
    }
    memcpy(copy, path, len + 1);
    chunk->source_path = copy;
}

static PSCAL_THREAD_LOCAL const char* g_emitFile = NULL;

void bytecodeSetEmitFile(const char* path) {
    g_emitFile = path;
}

static void startFileSpan(BytecodeChunk* chunk) {
    chunk->emit_file = g_emitFile;
    int count = chunk->file_span_count;
    if ((count & (count - 1)) == 0) { // full at each power of two
        struct BytecodeFileSpan* grown = (struct BytecodeFileSpan*)realloc(
            chunk->file_spans, sizeof(*grown) * (size_t)(count ? count * 2 : 1));
        if (!grown) return;
        chunk->file_spans = grown;
    }
    chunk->file_spans[count].start = chunk->count;
    chunk->file_spans[count].path = pscalInternName(g_emitFile);
    chunk->file_span_count++;
}

const char* bytecodeFileAt(const BytecodeChunk* chunk, size_t offset) {
    if (!chunk) return NULL;
    const char* path = NULL;
    for (int i = 0; i < chunk->file_span_count && (size_t)chunk->file_spans[i].start <= offset; i++)
        path = chunk->file_spans[i].path;
    return path ? path : chunk->source_path;
}

void writeBytecodeChunk(BytecodeChunk* chunk, uint8_t byte, int line) { // From all.txt
    if (line > 0 && pscalLinesNameFiles()) {
        g_emitFile = pscalFileOfLine(line);
        line = pscalPlainLine(line);
    }
    if (chunk->emit_file != g_emitFile) startFileSpan(chunk);
    if (aetherHasRewriteLineMap()) {
        line = aetherMapRewrittenLineToSource(line);
    }
    if (chunk->capacity < chunk->count + 1) {
        int oldCapacity = chunk->capacity;
        chunk->capacity = oldCapacity < 8 ? 8 : oldCapacity * 2;
        chunk->code = (uint8_t*)reallocate(chunk->code,
                                         sizeof(uint8_t) * oldCapacity,
                                         sizeof(uint8_t) * chunk->capacity);
        chunk->lines = (int*)reallocate(chunk->lines,
                                      sizeof(int) * oldCapacity,
                                      sizeof(int) * chunk->capacity);
    }
    chunk->code[chunk->count] = byte;
    chunk->lines[chunk->count] = line;
    chunk->count++;
}

// With fewer constants than this a look at each of them is as quick as the index.
#define CONSTANTS_BEFORE_INDEX 16

static bool sameConstant(const Value* a, const Value* b) {
    VarType type = VALUE_TYPE(*a);
    if (type != VALUE_TYPE(*b)) return false;
    if (type == TYPE_INTEGER) return VAL_INT(*a) == VAL_INT(*b);
    /* -0.0 == 0.0, but they print apart: one slot for both printed the
     * first one's sign for the other (Aether D144). */
    if (isRealType(type)) return AS_REAL(*a) == AS_REAL(*b) && signbit(AS_REAL(*a)) == signbit(AS_REAL(*b));
    if (type == TYPE_STRING) return AS_STRING(*a) && AS_STRING(*b) && strcmp(AS_STRING(*a), AS_STRING(*b)) == 0;
    if (type == TYPE_CHAR) return AS_CHAR(*a) == AS_CHAR(*b);
    return false;
}

// The place in a table of `size` to start looking at, the same for all that sameConstant() calls the same.
static int constantPlace(const Value* value, int size) {
    VarType type = VALUE_TYPE(*value);
    uint64_t hash = 14695981039346656037ull ^ (uint64_t)type;
    if (type == TYPE_STRING) {
        for (const unsigned char* s = (const unsigned char*)AS_STRING(*value); *s; s++) hash = (hash ^ *s) * 1099511628211ull;
    } else if (isRealType(type)) {
        double real = (double)AS_REAL(*value);
        uint64_t bits;
        memcpy(&bits, &real, sizeof(bits));
        hash ^= bits;
    } else {
        hash ^= type == TYPE_CHAR ? (uint64_t)AS_CHAR(*value) : (uint64_t)VAL_INT(*value);
    }
    hash = (hash ^ (hash >> 33)) * 0xff51afd7ed558ccdull;
    return (int)((hash ^ (hash >> 33)) & (uint64_t)(size - 1));
}

// Puts the constants added since the last time into the index. False when there is no memory for it.
static bool indexConstants(BytecodeChunk* chunk) {
    int count = chunk->constants_count;
    if (chunk->constant_index_count > count || chunk->constant_index_size / 2 < count) {
        int size = 64;
        while (size / 4 < count) size *= 2;
        int* table = (int*)malloc(sizeof(int) * (size_t)size);
        if (!table) return false;
        for (int i = 0; i < size; i++) table[i] = -1;
        free(chunk->constant_index);
        chunk->constant_index = table;
        chunk->constant_index_size = size;
        chunk->constant_index_count = 0;
    }
    for (int i = chunk->constant_index_count; i < count; i++) {
        const Value* value = &chunk->constants[i];
        if (!sameConstant(value, value)) continue; // no other is the same either: a NaN, a type that isn't shared
        int place = constantPlace(value, chunk->constant_index_size);
        while (chunk->constant_index[place] >= 0) place = (place + 1) & (chunk->constant_index_size - 1);
        chunk->constant_index[place] = i;
    }
    chunk->constant_index_count = count;
    return true;
}

// The first constant that is the same as `value`, or -1.
static int findConstant(BytecodeChunk* chunk, const Value* value) {
    if (!sameConstant(value, value)) return -1;
    if (chunk->constants_count >= CONSTANTS_BEFORE_INDEX && indexConstants(chunk)) {
        int place = constantPlace(value, chunk->constant_index_size);
        for (int i; (i = chunk->constant_index[place]) >= 0; place = (place + 1) & (chunk->constant_index_size - 1)) {
            if (sameConstant(&chunk->constants[i], value)) return i;
        }
        return -1;
    }
    for (int i = 0; i < chunk->constants_count; i++) {
        if (sameConstant(&chunk->constants[i], value)) return i;
    }
    return -1;
}

int addConstantToChunk(BytecodeChunk* chunk, const Value* value) {
#ifdef DEBUG
    fprintf(stderr, "[DEBUG addConstantToChunk] ENTER. Adding value type %s. chunk ptr: %p\n", varTypeToString(value->type), (void*)chunk);
    if (VALUE_TYPE(*value) == TYPE_STRING) {
        fprintf(stderr, "[DEBUG addConstantToChunk] String value to add: '%s'\n", AS_STRING(*value) ? AS_STRING(*value) : "NULL_SVAL");
    }
    fflush(stderr);
#endif

    // First, check if an identical constant already exists to avoid duplicates.
    int existing = findConstant(chunk, value);
    if (existing >= 0) return existing;

    if (chunk->constants_capacity < chunk->constants_count + 1) {
        int oldCapacity = chunk->constants_capacity;
        chunk->constants_capacity = oldCapacity < 8 ? 8 : oldCapacity * 2;
        chunk->constants = (Value*)reallocate(chunk->constants,
                                             sizeof(Value) * oldCapacity,
                                             sizeof(Value) * chunk->constants_capacity);
        chunk->builtin_lowercase_indices = (int*)reallocate(chunk->builtin_lowercase_indices,
                                                           sizeof(int) * oldCapacity,
                                                           sizeof(int) * chunk->constants_capacity);
        chunk->builtin_resolved_ids = (_Atomic int*)reallocate(chunk->builtin_resolved_ids,
                                                       sizeof(*chunk->builtin_resolved_ids) * oldCapacity,
                                                       sizeof(*chunk->builtin_resolved_ids) * chunk->constants_capacity);
        for (int i = oldCapacity; i < chunk->constants_capacity; ++i) {
            chunk->builtin_lowercase_indices[i] = -1;
            chunk->builtin_resolved_ids[i] = -2;
        }
    } else if (!chunk->builtin_lowercase_indices && chunk->constants_capacity > 0) {
        chunk->builtin_lowercase_indices = (int*)reallocate(NULL,
                                                           0,
                                                           sizeof(int) * chunk->constants_capacity);
        for (int i = 0; i < chunk->constants_capacity; ++i) {
            chunk->builtin_lowercase_indices[i] = -1;
        }
    }
    if (!chunk->builtin_resolved_ids && chunk->constants_capacity > 0) {
        chunk->builtin_resolved_ids = (_Atomic int*)reallocate(NULL,
                                                       0,
                                                       sizeof(*chunk->builtin_resolved_ids) * chunk->constants_capacity);
        for (int i = 0; i < chunk->constants_capacity; ++i) {
            chunk->builtin_resolved_ids[i] = -2;
        }
    }
    // Perform a deep copy from the provided pointer.
    int index = chunk->constants_count;
    chunk->constants[index] = makeCopyOfValue(value);
    if (chunk->builtin_lowercase_indices) {
        chunk->builtin_lowercase_indices[index] = -1;
    }
    if (chunk->builtin_resolved_ids) {
        chunk->builtin_resolved_ids[index] = -2;
    }

    // The function NO LONGER frees the incoming value. The caller is responsible.

    return chunk->constants_count++;
}

void setBuiltinLowercaseIndex(BytecodeChunk* chunk, int original_idx, int lowercase_idx) {
    if (!chunk || original_idx < 0) {
        return;
    }
    if (!chunk->builtin_lowercase_indices) {
        int capacity = chunk->constants_capacity > 0 ? chunk->constants_capacity : chunk->constants_count;
        if (capacity <= 0) {
            return;
        }
        chunk->builtin_lowercase_indices = (int*)reallocate(NULL, 0, sizeof(int) * capacity);
        for (int i = 0; i < capacity; ++i) {
            chunk->builtin_lowercase_indices[i] = -1;
        }
    }
    if (original_idx >= chunk->constants_capacity) {
        return;
    }
    chunk->builtin_lowercase_indices[original_idx] = lowercase_idx;
}

int getBuiltinLowercaseIndex(const BytecodeChunk* chunk, int original_idx) {
    if (!chunk || !chunk->builtin_lowercase_indices) {
        return -1;
    }
    if (original_idx < 0 || original_idx >= chunk->constants_count) {
        return -1;
    }
    return chunk->builtin_lowercase_indices[original_idx];
}

void emitShort(BytecodeChunk* chunk, uint16_t value, int line) { // From all.txt
    writeBytecodeChunk(chunk, (uint8_t)((value >> 8) & 0xFF), line);
    writeBytecodeChunk(chunk, (uint8_t)(value & 0xFF), line);
}

void emitInt32(BytecodeChunk* chunk, uint32_t value, int line) {
    writeBytecodeChunk(chunk, (uint8_t)((value >> 24) & 0xFF), line);
    writeBytecodeChunk(chunk, (uint8_t)((value >> 16) & 0xFF), line);
    writeBytecodeChunk(chunk, (uint8_t)((value >> 8) & 0xFF), line);
    writeBytecodeChunk(chunk, (uint8_t)(value & 0xFF), line);
}

void patchShort(BytecodeChunk* chunk, int offset_in_code, uint16_t value) {
    if (offset_in_code < 0 || (offset_in_code + 1) >= chunk->count) {
        fprintf(stderr, "Error: patchShort out of bounds. Offset: %d, Chunk count: %d.\n",
                offset_in_code, chunk->count);
        return;
    }
    chunk->code[offset_in_code]     = (uint8_t)((value >> 8) & 0xFF);
    chunk->code[offset_in_code + 1] = (uint8_t)(value & 0xFF);
}

void patchInt32(BytecodeChunk* chunk, int offset_in_code, uint32_t value) {
    if (offset_in_code < 0 || (offset_in_code + 3) >= chunk->count) {
        fprintf(stderr, "Error: patchInt32 out of bounds. Offset: %d, Chunk count: %d.\n",
                offset_in_code, chunk->count);
        return;
    }
    chunk->code[offset_in_code]     = (uint8_t)((value >> 24) & 0xFF);
    chunk->code[offset_in_code + 1] = (uint8_t)((value >> 16) & 0xFF);
    chunk->code[offset_in_code + 2] = (uint8_t)((value >> 8) & 0xFF);
    chunk->code[offset_in_code + 3] = (uint8_t)(value & 0xFF);
}

// VM 2.0 Phase 2a (plan §5.6, goal G2): makes CODE genuinely read-only after
// a chunk is prepared for execution, so the migration away from
// self-modifying global-access opcodes is enforced rather than merely
// assumed. Called once per chunk from interpretBytecode()'s prologue, before
// any instruction executes. Only compiled in when PSCAL_VM_CODE_PROTECT is
// defined (a debug-only CMake option; see components/pscal-core/CMakeLists.txt) --
// in ordinary builds this is a no-op returning true, and `code` stays the
// plain malloc/realloc'd buffer the compiler/loader already built.
//
// `code` cannot be mprotect'd in place: malloc/realloc allocations are not
// page-aligned or page-sized, so mprotect()'ing one would also affect
// whatever unrelated heap data shares its page. Instead this copies the code
// into a fresh anonymous mmap sized up to a page boundary, frees the old
// buffer, and mprotects the new one PROT_READ. pscalReleaseChunkCode() (used
// by every teardown path) knows to munmap instead of free() once
// `code_is_mapped` is set.
bool pscalProtectChunkCode(BytecodeChunk* chunk) {
#ifdef PSCAL_VM_CODE_PROTECT
    if (!chunk || !chunk->code || chunk->count <= 0 || chunk->code_is_mapped) {
        return true; // nothing to protect, or already protected
    }
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) page_size = 4096;
    size_t map_size = (((size_t)chunk->count + (size_t)page_size - 1) / (size_t)page_size) * (size_t)page_size;
    void* mapped = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) {
        return false;
    }
    memcpy(mapped, chunk->code, (size_t)chunk->count);
    free(chunk->code);
    chunk->code = (uint8_t*)mapped;
    chunk->code_map_size = map_size;
    chunk->code_is_mapped = true;
    if (mprotect(mapped, map_size, PROT_READ) != 0) {
        return false;
    }
    return true;
#else
    (void)chunk;
    return true;
#endif
}

// Corrected helper function to find procedure/function name by its bytecode address
static const char* findProcedureNameByAddress(HashTable* procedureTable, uint32_t address) {
    if (!procedureTable) return NULL;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        Symbol* symbol = procedureTable->buckets[i];
        while (symbol) {
            if (symbol->is_defined && symbol->bytecode_address == address) {
                return symbol->name;
            }
            symbol = symbol->next;
        }
    }
    return NULL;
}
bool pscalOpcodeHasSlot(uint8_t opcode) {
    switch (opcode) {
        case GET_LOCAL:
        case SET_LOCAL:
        case INC_LOCAL:
        case DEC_LOCAL:
        case RESET_LOCAL:
        case GET_LOCAL_ADDRESS:
        case INIT_LOCAL_ARRAY:
        case INIT_LOCAL_FILE:
        case INIT_LOCAL_POINTER:
        case INIT_LOCAL_STRING:
            return true;
        default:
            return false;
    }
}

// Shared decode logic for instruction length, used by both getInstructionLength()
// (disassembler, existing callers) and the Phase 1e verifier (bytecode_verify.c).
// Fixed-length opcodes are driven by the operand-spec table generated from
// compiler/opcodes.def; the four variable-length opcodes ("?" specs) keep
// bespoke decode logic below.
//
// *out_length always receives a length (falling back to 1 when the real
// length can't be determined, matching getInstructionLength()'s historical
// "advance one byte and keep going" behavior for damaged input). The return
// value additionally tells the caller whether that length is trustworthy:
// false means the instruction's own discriminant bytes (e.g. DEFINE_GLOBAL's
// type byte, or INIT_LOCAL_ARRAY's dimension count) could not be read
// in-bounds, i.e. the instruction is truncated. A true return does NOT by
// itself guarantee [offset, offset+length) fits inside the chunk — callers
// that must reject out-of-bounds instructions (the verifier) still need to
// check that separately, since legacy getInstructionLength() callers rely on
// getting a length back even when it overruns the buffer.
bool pscalDecodeInstructionLength(const BytecodeChunk* chunk, int offset, int* out_length) {
    int length = 1;
    bool ok = false;
    if (chunk && offset >= 0 && offset < chunk->count) {
        uint8_t instruction = chunk->code[offset];
        switch (instruction) {
            case WIDE_LOCAL: {
                int inner = 0;
                if (offset + 2 < chunk->count && pscalOpcodeHasSlot(chunk->code[offset + 2])) {
                    ok = pscalDecodeInstructionLength(chunk, offset + 2, &inner);
                    length = 2 + inner;
                }
                break;
            }
            case INIT_FIELD_ARRAY:
            case INIT_FIELD_ARRAY16:
            case INIT_LOCAL_ARRAY: {
                int current_pos = offset + 1; // after opcode
                current_pos += instruction == INIT_FIELD_ARRAY16 ? 2 : 1; // slot (INIT_LOCAL_ARRAY) / field index
                if (current_pos >= chunk->count) {
                    length = 1;
                    break;
                }
                uint8_t dimension_count = chunk->code[current_pos++];
                current_pos += dimension_count * 4; // bounds indices (two 16-bit indices per dimension)
                current_pos += 3; // elem type and 2-byte elem type name index
                length = current_pos - offset;
                ok = true;
                break;
            }
            case DEFINE_GLOBAL: {
                int current_pos = offset + 1; // Position after the opcode
                if (current_pos + 1 >= chunk->count) {
                    length = 1; // Safeguard for incomplete instruction
                    break;
                }

                VarType declaredType = (VarType)chunk->code[offset + 2];
                current_pos = offset + 3; // Position after the type byte

                if (declaredType == TYPE_ARRAY) {
                    if (current_pos < chunk->count) {
                        uint8_t dimension_count = chunk->code[current_pos++];
                        current_pos += dimension_count * 4; // Skip over all the bounds indices
                        current_pos += 3; // Skip element VarType and 2-byte element type name index
                        ok = true;
                    }
                    // else: dimension_count byte missing; current_pos stays at
                    // offset+3 and ok stays false (truncated instruction).
                } else {
                    // Simple types store a 16-bit type name index. Strings add an
                    // extra 16-bit length constant and files carry element metadata.
                    current_pos += 2; // type name index (16-bit)
                    if (declaredType == TYPE_STRING) {
                        current_pos += 2; // length constant index (16-bit)
                    } else if (declaredType == TYPE_FILE) {
                        current_pos += 3; // element VarType byte + 2-byte element type name index
                    }
                    ok = true;
                }
                length = current_pos - offset;
                break;
            }
            case DEFINE_GLOBAL16: {
                // Similar to DEFINE_GLOBAL but with a 16-bit name index.
                int current_pos = offset + 1; // after opcode
                if (current_pos + 2 >= chunk->count) {
                    length = 1; // ensure enough bytes for name and type
                    break;
                }
                VarType declaredType = (VarType)chunk->code[offset + 3];
                current_pos = offset + 4; // position after type byte

                if (declaredType == TYPE_ARRAY) {
                    if (current_pos < chunk->count) {
                        uint8_t dimension_count = chunk->code[current_pos++];
                        current_pos += dimension_count * 4; // bounds indices
                        current_pos += 3; // element var type and 2-byte element type name index
                        ok = true;
                    }
                    // else: dimension_count byte missing; truncated.
                } else {
                    current_pos += 2; // type name index (16-bit)
                    if (declaredType == TYPE_STRING) {
                        current_pos += 2; // length constant index (16-bit)
                    } else if (declaredType == TYPE_FILE) {
                        current_pos += 3; // element VarType byte + 2-byte element type name index
                    }
                    ok = true;
                }
                length = current_pos - offset;
                break;
            }
            case DEFINE_GLOBAL_SLOT: {
                // VM 2.0 Phase 2b: identical payload shape to DEFINE_GLOBAL16
                // above, with the 16-bit field at offset+1 meaning a
                // resolved slot index (post-link) rather than a name index
                // (pre-link) -- the shape/width is unchanged either way, so
                // this decode logic doesn't need to know which.
                int current_pos = offset + 1; // after opcode
                if (current_pos + 2 >= chunk->count) {
                    length = 1; // ensure enough bytes for slot and type
                    break;
                }
                VarType declaredType = (VarType)chunk->code[offset + 3];
                current_pos = offset + 4; // position after type byte

                if (declaredType == TYPE_ARRAY) {
                    if (current_pos < chunk->count) {
                        uint8_t dimension_count = chunk->code[current_pos++];
                        current_pos += dimension_count * 4; // bounds indices
                        current_pos += 3; // element var type and 2-byte element type name index
                        ok = true;
                    }
                    // else: dimension_count byte missing; truncated.
                } else {
                    current_pos += 2; // type name index (16-bit)
                    if (declaredType == TYPE_STRING) {
                        current_pos += 2; // length constant index (16-bit)
                    } else if (declaredType == TYPE_FILE) {
                        current_pos += 3; // element VarType byte + 2-byte element type name index
                    }
                    ok = true;
                }
                length = current_pos - offset;
                break;
            }
            default: {
                const OpcodeInfo* info = pscalOpcodeInfo(instruction);
                if (!info) {
                    length = 1; // unknown opcodes advance one byte
                } else {
                    int operand_len = pscalOpcodeOperandSpecLength(info->operands);
                    if (operand_len < 0) {
                        length = 1;
                    } else {
                        length = 1 + operand_len;
                        ok = true;
                    }
                }
                break;
            }
        }
    }
    if (out_length) *out_length = length;
    return ok;
}

// Length of the instruction at `offset`.  See pscalDecodeInstructionLength()
// for the shared decode logic; this wrapper preserves the historical
// contract (always returns a usable length, even for damaged input).
int getInstructionLength(BytecodeChunk* chunk, int offset) {
    int length = 1;
    pscalDecodeInstructionLength(chunk, offset, &length);
    return length;
}

// Utility helpers to print strings and characters with escape sequences so
// they don't introduce newlines in the disassembly output.
// Where the disassembler prints: standard error, unless someone wants the text itself.
static PSCAL_THREAD_LOCAL FILE *s_disasm_out;
static FILE *disasmOut(void) { return s_disasm_out ? s_disasm_out : stderr; }

static void printEscapedString(const char* str) {
    if (!str) {
        fprintf(disasmOut(), "NULL_STR");
        return;
    }
    for (const char* p = str; *p; p++) {
        switch (*p) {
            case '\n': fprintf(disasmOut(), "\\n"); break;
            case '\r': fprintf(disasmOut(), "\\r"); break;
            case '\t': fprintf(disasmOut(), "\\t"); break;
            case '\\': fprintf(disasmOut(), "\\\\"); break;
            case '\'': fputc('\'', disasmOut()); break;
            default: fputc(*p, disasmOut()); break;
        }
    }
}

static void printEscapedChar(char c) {
    switch (c) {
        case '\n': fprintf(disasmOut(), "\\n"); break;
        case '\r': fprintf(disasmOut(), "\\r"); break;
        case '\t': fprintf(disasmOut(), "\\t"); break;
        case '\\': fprintf(disasmOut(), "\\\\"); break;
        case '\'': fputc('\'', disasmOut()); break;
        default: fprintf(disasmOut(), "%c", c); break;
    }
}

// Printable ASCII and the escapes printEscapedChar knows print as themselves,
// in single quotes when `quoted`. A WIDECHAR is a code point, which that
// function's char cast would truncate (955 would print as the byte 0xBB), so
// past ASCII it prints as UTF-8. Anything else (a control character, a CHAR's
// lone high byte, a value that is no Unicode scalar) prints unquoted in
// Pascal's #n form rather than as raw bytes.
static void printConstantChar(const Value* value, bool quoted) {
    int code = AS_CHAR(*value);
    bool ascii = code == '\n' || code == '\r' || code == '\t' || (code >= 0x20 && code < 0x7F);
    if (!ascii && (value->type != TYPE_WIDECHAR || code < 0xA0 || code > 0x10FFFF ||
                   (code >= 0xD800 && code <= 0xDFFF))) {
        fprintf(disasmOut(), "#%d", code);
        return;
    }
    if (quoted) {
        fputc('\'', disasmOut());
    }
    if (ascii) {
        printEscapedChar((char)code);
    } else if (code < 0x800) {
        fprintf(disasmOut(), "%c%c", 0xC0 | (code >> 6), 0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        fprintf(disasmOut(), "%c%c%c", 0xE0 | (code >> 12), 0x80 | ((code >> 6) & 0x3F),
                0x80 | (code & 0x3F));
    } else {
        fprintf(disasmOut(), "%c%c%c%c", 0xF0 | (code >> 18), 0x80 | ((code >> 12) & 0x3F),
                0x80 | ((code >> 6) & 0x3F), 0x80 | (code & 0x3F));
    }
    if (quoted) {
        fputc('\'', disasmOut());
    }
}

// How many elements of an array constant, or entries of a set constant, a
// listing line shows before summarizing the rest as "... N more".
#define CONSTANT_PREVIEW_ITEMS 8

static void printConstantValue(const Value* value);

// An element of an array constant keeps the quotes the Constants table gives
// a string or char, so the string "1" and the integer 1 stay apart.
static void printConstantElement(const Value* value) {
    switch (value->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            StringObj* str = PSCAL_VALUE_PTR(*value, StringObj);
            if (!str || !str->buffer) {
                fprintf(disasmOut(), "null");
                return;
            }
            fprintf(disasmOut(), "\"");
            printEscapedString(str->buffer);
            fprintf(disasmOut(), "\"");
            return;
        }
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
            printConstantChar(value, true);
            return;
        default:
            printConstantValue(value);
            return;
    }
}

// Pascal's typed-constant form, e.g. `array[0..2] of INTEGER = (10, 20, 30)`,
// with the elements flattened in storage order. An empty dynamic array (no
// dimensions, e.g. Aether's `[]`) is `array of INT64 = ()`.
static void printArrayConstant(const Value* value) {
    ArrayObj* array = PSCAL_VALUE_PTR(*value, ArrayObj);
    if (!array) {
        fprintf(disasmOut(), "array(null)");
        return;
    }
    int dims = array->dimensions;
    if (dims < 0 || (dims > 0 && (!array->lower_bounds || !array->upper_bounds))) {
        fprintf(disasmOut(), "array(invalid shape)");
        return;
    }
    fprintf(disasmOut(), "array");
    for (int i = 0; i < dims; i++) {
        fprintf(disasmOut(), "%s%d..%d", i == 0 ? "[" : ", ",
                array->lower_bounds[i], array->upper_bounds[i]);
    }
    fprintf(disasmOut(), "%s of %s = (", dims > 0 ? "]" : "",
            varTypeToString(array->element_type));

    int total = calculateArrayTotalSize(value);
    bool packed = arrayUsesPackedBytes(value);
    if (total > 0 && (packed ? !array->raw : !array->elements)) {
        fprintf(disasmOut(), "%d elements not loaded)", total);
        return;
    }
    int shown = total < CONSTANT_PREVIEW_ITEMS ? total : CONSTANT_PREVIEW_ITEMS;
    for (int i = 0; i < shown; i++) {
        if (i > 0) {
            fprintf(disasmOut(), ", ");
        }
        if (packed) {
            fprintf(disasmOut(), "%u", (unsigned)array->raw[i]);
        } else {
            printConstantElement(&array->elements[i]);
        }
    }
    if (total > shown) {
        fprintf(disasmOut(), ", ... %d more", total - shown);
    }
    fprintf(disasmOut(), ")");
}

// Pascal set notation, with each ascending run of three or more ordinals
// written as a range: [1..5, 9].
static void printSetConstant(const Value* value) {
    SetObj* set = PSCAL_VALUE_PTR(*value, SetObj);
    int count = (set && set->set_values) ? set->set_size : 0;
    fprintf(disasmOut(), "[");
    int shown = 0;
    int i = 0;
    while (i < count && shown < CONSTANT_PREVIEW_ITEMS) {
        long long first = set->set_values[i];
        int last = i;
        while (last + 1 < count && set->set_values[last + 1] == set->set_values[last] + 1) {
            last++;
        }
        if (shown > 0) {
            fprintf(disasmOut(), ", ");
        }
        if (last - i >= 2) {
            fprintf(disasmOut(), "%lld..%lld", first, set->set_values[last]);
            i = last + 1;
        } else {
            fprintf(disasmOut(), "%lld", first);
            i++;
        }
        shown++;
    }
    if (i < count) {
        fprintf(disasmOut(), ", ... %d more", count - i);
    }
    fprintf(disasmOut(), "]");
}

bool isPointerSentinel(const AST* base) {
    return base == OWNED_POINTER_SENTINEL || base == STRING_CHAR_PTR_SENTINEL ||
           base == STRING_LENGTH_SENTINEL || base == BYTE_ARRAY_PTR_SENTINEL ||
           base == SERIALIZED_CHAR_PTR_SENTINEL || base == SHELL_FUNCTION_PTR_SENTINEL ||
           base == OPAQUE_POINTER_SENTINEL;
}

// The pointer kinds core/cache.c stores, as pscald --emit-asm names them:
// nil, a C-string payload, a compiled shell function, a nil that keeps its
// base type (shown as `nil ^Name`), and an opaque address.
static void printPointerConstant(const Value* value) {
    PointerObj* ptr = PSCAL_VALUE_PTR(*value, PointerObj);
    if (!ptr) {
        fprintf(disasmOut(), "nil");
        return;
    }
    AST* base = ptr->base_type_node;
    void* address = ptr->address;
    if (base == STRING_CHAR_PTR_SENTINEL || base == SERIALIZED_CHAR_PTR_SENTINEL) {
        if (!address) {
            fprintf(disasmOut(), "charptr null");
            return;
        }
        fprintf(disasmOut(), "charptr \"");
        printEscapedString((const char*)address);
        fprintf(disasmOut(), "\"");
    } else if (base == SHELL_FUNCTION_PTR_SENTINEL) {
        fprintf(disasmOut(), "shell function");
    } else if (!address && !isPointerSentinel(base)) {
        // The base type's name, else its VarType, else (an anonymous record,
        // say, whose node carries TYPE_VOID) the kind of type node it is.
        fprintf(disasmOut(), "nil");
        if (base && base->token && base->token->value && base->token->value[0]) {
            fprintf(disasmOut(), " ^%s", base->token->value);
        } else if (base && base->var_type != TYPE_VOID && base->var_type != TYPE_UNKNOWN) {
            fprintf(disasmOut(), " ^%s", varTypeToString(base->var_type));
        } else if (base) {
            fprintf(disasmOut(), " ^%s", astTypeToString(base->type));
        }
    } else {
        fprintf(disasmOut(), "opaque 0x%llx", (unsigned long long)(uintptr_t)address);
    }
}

static void printConstantValue(const Value* value) {
    if (!value) {
        fprintf(disasmOut(), "<NULL>");
        return;
    }

    switch (value->type) {
        case TYPE_INT32:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT64:
        case TYPE_BYTE:
        case TYPE_WORD:
        case TYPE_THREAD:
            fprintf(disasmOut(), "%lld", VAL_INT(*value));
            break;
        case TYPE_CURRENCY: {
            char *text = pscalFormatFpcCurrency((int64_t)value->bits, 0, 4);
            fprintf(disasmOut(), "%s", text ? text : "?");
            free(text);
            break;
        }
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
            fprintf(disasmOut(), "%llu", VAL_UINT(*value));
            break;
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            fprintf(disasmOut(), "%Lf", AS_REAL(*value));
            break;
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
            if (AS_STRING(*value)) {
                printEscapedString(AS_STRING(*value));
            } else {
                fprintf(disasmOut(), "NULL_STR");
            }
            break;
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
            printConstantChar(value, false);
            break;
        case TYPE_ENUM: {
            // Pascal's typecast form, Color(2): the enum type's name and the
            // ordinal, which is all a cached enum constant carries.
            EnumObj* enum_obj = PSCAL_VALUE_PTR(*value, EnumObj);
            const char* name = (enum_obj && enum_obj->enum_name) ? enum_obj->enum_name : "";
            fprintf(disasmOut(), "%s(%d)", name[0] ? name : "enum", enum_obj ? enum_obj->ordinal : 0);
            break;
        }
        case TYPE_SET:
            printSetConstant(value);
            break;
        case TYPE_ARRAY:
            printArrayConstant(value);
            break;
        case TYPE_POINTER:
            printPointerConstant(value);
            break;
        case TYPE_MEMORYSTREAM: {
            // The pooled default of an mstream variable.
            MStream* ms = PSCAL_VALUE_PTR(*value, MStream);
            if (ms) {
                fprintf(disasmOut(), "mstream(%d bytes)", ms->buffer ? ms->size : 0);
            } else {
                fprintf(disasmOut(), "mstream(nil)");
            }
            break;
        }
        case TYPE_MAP:
            // The pooled default of a declared Aether map.
            pscalMapPrint(disasmOut(), PSCAL_VALUE_PTR(*value, MapObj));
            break;
        case TYPE_TASK:
        case TYPE_CHANNEL:
            // A declaration pools only the unset handle.
            fprintf(disasmOut(), "%s(%s)", value->type == TYPE_TASK ? "task" : "channel",
                    PSCAL_VALUE_PTR(*value, void) ? "live" : "unset");
            break;
        case TYPE_VOID:
            fprintf(disasmOut(), "void");
            break;
        case TYPE_BOOLEAN:
            fprintf(disasmOut(), "%s", VAL_INT(*value) ? "true" : "false");
            break;
        case TYPE_NIL:
            fprintf(disasmOut(), "nil");
            break;
        case TYPE_CLOSURE: {
            fprintf(disasmOut(), "closure(entry=%u", AS_CLOSURE(*value).entry_offset);
            if (AS_CLOSURE(*value).symbol && AS_CLOSURE(*value).symbol->name) {
                fprintf(disasmOut(), ", symbol=%s", AS_CLOSURE(*value).symbol->name);
            }
            if (AS_CLOSURE(*value).env) {
                fprintf(disasmOut(), ", env=%p, slots=%u, ref=%u)",
                        (void*)AS_CLOSURE(*value).env,
                        (unsigned)AS_CLOSURE(*value).env->slot_count,
                        atomic_load(&AS_CLOSURE(*value).env->header.refcount));
            } else {
                fprintf(disasmOut(), ", env=NULL)");
            }
            break;
        }
        default:
            // Records, files and interfaces never reach a constant pool.
            fprintf(disasmOut(), "<%s>", varTypeToString(value->type));
            break;
    }
}

// The Constants table's type column: the short names it has always used,
// and otherwise the VarType's own name (INT64, UINT8, ENUM, SET, ARRAY, ...).
static const char* constantTableTag(VarType type) {
    switch (type) {
        case TYPE_INT32:        return "INT";
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:  return "REAL";
        case TYPE_BOOLEAN:      return "BOOL";
        case TYPE_CLOSURE:      return "CLOS";
        case TYPE_POINTER:      return "PTR";
        case TYPE_MEMORYSTREAM: return "MSTREAM";
        default:                return varTypeToString(type);
    }
}

static uintptr_t readInlineCachePtr(const BytecodeChunk* chunk, int offset) {
    uintptr_t value = 0;
    size_t to_copy = sizeof(value) < (size_t)GLOBAL_INLINE_CACHE_SLOT_SIZE
                         ? sizeof(value)
                         : (size_t)GLOBAL_INLINE_CACHE_SLOT_SIZE;
    memcpy(&value, chunk->code + offset, to_copy);
    return value;
}

static uint16_t readU16BE(const BytecodeChunk* chunk, int offset) {
    return (uint16_t)((chunk->code[offset] << 8) | chunk->code[offset + 1]);
}

static uint32_t readU32BE(const BytecodeChunk* chunk, int offset) {
    return ((uint32_t)chunk->code[offset] << 24) |
           ((uint32_t)chunk->code[offset + 1] << 16) |
           ((uint32_t)chunk->code[offset + 2] << 8) |
           (uint32_t)chunk->code[offset + 3];
}

// This is the function declared in bytecode.h and called by disassembleBytecodeChunk.
// Mnemonics and operand widths come from the compiler/opcodes.def metadata
// table; formatting that needs constant-pool context stays hand-written per
// opcode group below.
static int printInstruction(BytecodeChunk* chunk, int offset, HashTable* procedureTable, int slot_high);

int disassembleInstruction(BytecodeChunk* chunk, int offset, HashTable* procedureTable) {
    fprintf(disasmOut(), "%04d ", offset);
    if (offset > 0 && chunk->lines[offset] == chunk->lines[offset - 1]) {
        fprintf(disasmOut(), "   | ");
    } else {
        fprintf(disasmOut(), "%4d ", chunk->lines[offset]);
    }
    return printInstruction(chunk, offset, procedureTable, 0);
}

// An instruction without its offset and line. Returns the next one's offset.
// slot_high: the high byte of its local slot, shifted, when WIDE_LOCAL holds it.
static int printInstruction(BytecodeChunk* chunk, int offset, HashTable* procedureTable, int slot_high) {
    // A prepared chunk's fused opcode prints as the instruction it replaced
    // (opcodes.def, "Load-time fused").
    uint8_t instruction = pscalFusedFirstOpcode(chunk->code[offset]);
    const OpcodeInfo* info = pscalOpcodeInfo(instruction);

    // Every opcode without operands prints as its bare mnemonic.
    if (info && info->operands[0] == '\0') {
        fprintf(disasmOut(), "%s\n", info->name);
        return offset + 1;
    }

    switch (instruction) {
        case CONSTANT:
        case CONSTANT16: {
            int wide = (instruction == CONSTANT16);
            unsigned constant_index = wide ? readU16BE(chunk, offset + 1)
                                           : chunk->code[offset + 1];
            int next = offset + (wide ? 3 : 2);
            fprintf(disasmOut(), "%-16s %4u ", info->name, constant_index);
            if (constant_index >= (unsigned)chunk->constants_count) {
                fprintf(disasmOut(), "<INVALID CONST IDX %u>\n", constant_index);
                return next;
            }
            fprintf(disasmOut(), "'");
            Value constantValue = chunk->constants[constant_index];
            printConstantValue(&constantValue);
            fprintf(disasmOut(), "'\n");
            return next;
        }
        case PUSH_IMMEDIATE_INT8: {
            uint8_t raw = chunk->code[offset + 1];
            int imm = (raw <= 0x7F) ? (int)raw : ((int)raw - 0x100);
            fprintf(disasmOut(), "%-16s %4d\n", "PUSH_IMM_I8", imm);
            return offset + 2;
        }

        case JUMP_IF_FALSE:
        case JUMP: {
            int32_t jump_operand = (int32_t)readU32BE(chunk, offset + 1);
            int target_addr = offset + 5 + jump_operand;
            const char* targetName = findProcedureNameByAddress(procedureTable, target_addr);
            fprintf(disasmOut(), "%-16s %4d (to %04d)", info->name, jump_operand, target_addr);
            if (targetName) {
                fprintf(disasmOut(), " -> %s", targetName);
            }
            fprintf(disasmOut(), "\n");
            return offset + 5;
        }

        case DEFINE_GLOBAL: {
            uint8_t name_idx = chunk->code[offset + 1];
            VarType declaredType = (VarType)chunk->code[offset + 2];
            fprintf(disasmOut(), "%-16s NameIdx:%-3d ", "DEFINE_GLOBAL", name_idx);
            if (name_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[name_idx]) == TYPE_STRING) {
                fprintf(disasmOut(), "'%s' ", AS_STRING(chunk->constants[name_idx]));
            } else {
                fprintf(disasmOut(), "INVALID_NAME_IDX ");
            }
            fprintf(disasmOut(), "Type:%s ", varTypeToString(declaredType));
            int current_offset = offset + 3;
            if (declaredType == TYPE_ARRAY) {
                if (current_offset < chunk->count) {
                    uint8_t dimension_count = chunk->code[current_offset++];
                    fprintf(disasmOut(), "Dims:%d [", dimension_count);
                    for (int i=0; i < dimension_count; i++) {
                        if (current_offset + 3 < chunk->count) {
                            uint16_t lower_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            uint16_t upper_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            fprintf(disasmOut(), "%lld..%lld%s", VAL_INT(chunk->constants[lower_idx]), VAL_INT(chunk->constants[upper_idx]),
                                   (i == dimension_count - 1) ? "" : ", ");
                        }
                    }
                    fprintf(disasmOut(), "] of ");
                    if (current_offset < chunk->count) {
                        VarType elem_var_type = (VarType)chunk->code[current_offset++];
                        fprintf(disasmOut(), "%s ", varTypeToString(elem_var_type));
                        if (current_offset + 1 < chunk->count) {
                            uint16_t elem_name_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            if (elem_name_idx < chunk->constants_count &&
                                VALUE_TYPE(chunk->constants[elem_name_idx]) == TYPE_STRING) {
                                fprintf(disasmOut(), "('%s')", AS_STRING(chunk->constants[elem_name_idx]));
                            }
                        }
                    }
                }
            } else {
                if (current_offset + 1 < chunk->count) {
                    uint16_t type_name_idx = readU16BE(chunk, current_offset);
                    current_offset += 2;
                    if (type_name_idx > 0 && type_name_idx < chunk->constants_count &&
                        VALUE_TYPE(chunk->constants[type_name_idx]) == TYPE_STRING) {
                        fprintf(disasmOut(), "('%s')", AS_STRING(chunk->constants[type_name_idx]));
                    }
                    if (declaredType == TYPE_STRING && current_offset + 1 < chunk->count) {
                        uint16_t len_idx = readU16BE(chunk, current_offset);
                        current_offset += 2;
                        if (len_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[len_idx]) == TYPE_INTEGER) {
                            fprintf(disasmOut(), " len=%lld", VAL_INT(chunk->constants[len_idx]));
                        }
                    } else if (declaredType == TYPE_FILE && current_offset + 2 < chunk->count) {
                        VarType elem_type = (VarType)chunk->code[current_offset++];
                        uint16_t elem_name_idx = readU16BE(chunk, current_offset);
                        current_offset += 2;
                        fprintf(disasmOut(), " elem=%s", varTypeToString(elem_type));
                        if (elem_name_idx != 0xFFFF && elem_name_idx < chunk->constants_count &&
                            VALUE_TYPE(chunk->constants[elem_name_idx]) == TYPE_STRING) {
                            fprintf(disasmOut(), " ('%s')", AS_STRING(chunk->constants[elem_name_idx]));
                        }
                    }
                }
            }
            fprintf(disasmOut(), "\n");
            return current_offset;
        }
        case DEFINE_GLOBAL16: {
            // Variable or constant definition using a 16-bit name index.
            // NOTE: intentionally does not decode the TYPE_FILE element tail
            // (getInstructionLength does); preserved as-is for output parity.
            uint16_t name_idx = readU16BE(chunk, offset + 1);
            VarType declaredType = (VarType)chunk->code[offset + 3];
            fprintf(disasmOut(), "%-16s NameIdx:%-3d ", "DEFINE_GLOBAL16", name_idx);
            if (name_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[name_idx]) == TYPE_STRING) {
                fprintf(disasmOut(), "'%s' ", AS_STRING(chunk->constants[name_idx]));
            } else {
                fprintf(disasmOut(), "INVALID_NAME_IDX ");
            }
            fprintf(disasmOut(), "Type:%s ", varTypeToString(declaredType));
            int current_offset = offset + 4;
            if (declaredType == TYPE_ARRAY) {
                if (current_offset < chunk->count) {
                    uint8_t dimension_count = chunk->code[current_offset++];
                    fprintf(disasmOut(), "Dims:%d [", dimension_count);
                    for (int i=0; i < dimension_count; i++) {
                        if (current_offset + 3 < chunk->count) {
                            uint16_t lower_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            uint16_t upper_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            fprintf(disasmOut(), "%lld..%lld%s", VAL_INT(chunk->constants[lower_idx]), VAL_INT(chunk->constants[upper_idx]),
                                   (i == dimension_count - 1) ? "" : ", ");
                        }
                    }
                    fprintf(disasmOut(), "] of ");
                    if (current_offset < chunk->count) {
                        VarType elem_var_type = (VarType)chunk->code[current_offset++];
                        fprintf(disasmOut(), "%s ", varTypeToString(elem_var_type));
                        if (current_offset + 1 < chunk->count) {
                            uint16_t elem_name_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            if (elem_name_idx < chunk->constants_count &&
                                VALUE_TYPE(chunk->constants[elem_name_idx]) == TYPE_STRING) {
                                fprintf(disasmOut(), "('%s')", AS_STRING(chunk->constants[elem_name_idx]));
                            }
                        }
                    }
                }
            } else {
                if (current_offset + 1 < chunk->count) {
                    uint16_t type_name_idx = readU16BE(chunk, current_offset);
                    current_offset += 2;
                    if (type_name_idx > 0 && type_name_idx < chunk->constants_count &&
                        VALUE_TYPE(chunk->constants[type_name_idx]) == TYPE_STRING) {
                        fprintf(disasmOut(), "('%s')", AS_STRING(chunk->constants[type_name_idx]));
                    }
                    if (declaredType == TYPE_STRING && current_offset + 1 < chunk->count) {
                        uint16_t len_idx = readU16BE(chunk, current_offset);
                        current_offset += 2;
                        if (len_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[len_idx]) == TYPE_INTEGER) {
                            fprintf(disasmOut(), " len=%lld", VAL_INT(chunk->constants[len_idx]));
                        }
                    }
                }
            }
            fprintf(disasmOut(), "\n");
            return current_offset;
        }

        case GET_GLOBAL:
        case SET_GLOBAL: {
            uint8_t name_index = chunk->code[offset + 1];
            const char* name = (name_index < chunk->constants_count &&
                                VALUE_TYPE(chunk->constants[name_index]) == TYPE_STRING &&
                                AS_STRING(chunk->constants[name_index]))
                                   ? AS_STRING(chunk->constants[name_index])
                                   : "<invalid>";
            uint16_t cache_id = readU16BE(chunk, offset + 2);
            fprintf(disasmOut(), "%-16s %4u '%s' cache_id=%u\n", info->name,
                    (unsigned)name_index, name, (unsigned)cache_id);
            return offset + 4;
        }
        case GET_GLOBAL_CACHED:
        case SET_GLOBAL_CACHED: {
            uint8_t name_index = chunk->code[offset + 1];
            uintptr_t cached = readInlineCachePtr(chunk, offset + 2);
            char cache_buffer[32];
            const char* cache_string = formatInlineCachePointer(cached, cache_buffer, sizeof(cache_buffer));
            fprintf(disasmOut(), "%-16s %4u cache=%s\n", info->name,
                    (unsigned)name_index, cache_string);
            return offset + 2 + GLOBAL_INLINE_CACHE_SLOT_SIZE;
        }
        case GET_GLOBAL16:
        case SET_GLOBAL16: {
            uint16_t name_index = readU16BE(chunk, offset + 1);
            const char* name = (name_index < chunk->constants_count &&
                                VALUE_TYPE(chunk->constants[name_index]) == TYPE_STRING &&
                                AS_STRING(chunk->constants[name_index]))
                                   ? AS_STRING(chunk->constants[name_index])
                                   : "<invalid>";
            uint16_t cache_id = readU16BE(chunk, offset + 3);
            fprintf(disasmOut(), "%-16s %4u '%s' cache_id=%u\n", info->name,
                    (unsigned)name_index, name, (unsigned)cache_id);
            return offset + 5;
        }
        case GET_GLOBAL16_CACHED:
        case SET_GLOBAL16_CACHED: {
            uint16_t name_index = readU16BE(chunk, offset + 1);
            uintptr_t cached = readInlineCachePtr(chunk, offset + 3);
            char cache_buffer[32];
            const char* cache_string = formatInlineCachePointer(cached, cache_buffer, sizeof(cache_buffer));
            fprintf(disasmOut(), "%-16s %4u cache=%s\n", info->name,
                    (unsigned)name_index, cache_string);
            return offset + 3 + GLOBAL_INLINE_CACHE_SLOT_SIZE;
        }
        case GET_GLOBAL_ADDRESS:
        case GET_GLOBAL_ADDRESS16: {
            int wide = (instruction == GET_GLOBAL_ADDRESS16);
            unsigned name_index = wide ? readU16BE(chunk, offset + 1)
                                       : chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s %4d '%s'\n", info->name, (int)name_index,
                    AS_STRING(chunk->constants[name_index]));
            return offset + (wide ? 3 : 2);
        }

        // VM 2.0 Phase 2b: slot-addressed globals. `slot` indexes
        // chunk->global_slots[]/global_slot_names[] (populated by the
        // load-time link step, compiler/bytecode_link.c) rather than the
        // constant pool -- this is why these cases print the name from
        // global_slot_names instead of chunk->constants like CONSTANT/
        // CONSTANT16 above.
        case GET_GSLOT:
        case SET_GSLOT:
        case GET_GSLOT_ADDRESS: {
            uint16_t slot = readU16BE(chunk, offset + 1);
            const char* slot_name = (slot < (uint16_t)chunk->global_slot_count && chunk->global_slot_names)
                                         ? chunk->global_slot_names[slot]
                                         : NULL;
            fprintf(disasmOut(), "%-16s %4u '%s'\n", info->name, (unsigned)slot,
                    slot_name ? slot_name : "<invalid>");
            return offset + 3;
        }
        case DEFINE_GLOBAL_SLOT: {
            uint16_t slot = readU16BE(chunk, offset + 1);
            VarType declaredType = (VarType)chunk->code[offset + 3];
            const char* slot_name = (slot < (uint16_t)chunk->global_slot_count && chunk->global_slot_names)
                                         ? chunk->global_slot_names[slot]
                                         : NULL;
            fprintf(disasmOut(), "%-16s Slot:%-3u ", "DEFINE_GLOBAL_SLOT", slot);
            if (slot_name) {
                fprintf(disasmOut(), "'%s' ", slot_name);
            } else {
                fprintf(disasmOut(), "INVALID_SLOT ");
            }
            fprintf(disasmOut(), "Type:%s ", varTypeToString(declaredType));
            int current_offset = offset + 4;
            if (declaredType == TYPE_ARRAY) {
                if (current_offset < chunk->count) {
                    uint8_t dimension_count = chunk->code[current_offset++];
                    fprintf(disasmOut(), "Dims:%d [", dimension_count);
                    for (int i = 0; i < dimension_count; i++) {
                        if (current_offset + 3 < chunk->count) {
                            uint16_t lower_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            uint16_t upper_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            fprintf(disasmOut(), "%lld..%lld%s", VAL_INT(chunk->constants[lower_idx]), VAL_INT(chunk->constants[upper_idx]),
                                   (i == dimension_count - 1) ? "" : ", ");
                        }
                    }
                    fprintf(disasmOut(), "] of ");
                    if (current_offset < chunk->count) {
                        VarType elem_var_type = (VarType)chunk->code[current_offset++];
                        fprintf(disasmOut(), "%s ", varTypeToString(elem_var_type));
                        if (current_offset + 1 < chunk->count) {
                            uint16_t elem_name_idx = readU16BE(chunk, current_offset);
                            current_offset += 2;
                            if (elem_name_idx < chunk->constants_count &&
                                VALUE_TYPE(chunk->constants[elem_name_idx]) == TYPE_STRING) {
                                fprintf(disasmOut(), "('%s')", AS_STRING(chunk->constants[elem_name_idx]));
                            }
                        }
                    }
                }
            } else {
                if (current_offset + 1 < chunk->count) {
                    uint16_t type_name_idx = readU16BE(chunk, current_offset);
                    current_offset += 2;
                    if (type_name_idx > 0 && type_name_idx < chunk->constants_count &&
                        VALUE_TYPE(chunk->constants[type_name_idx]) == TYPE_STRING) {
                        fprintf(disasmOut(), "('%s')", AS_STRING(chunk->constants[type_name_idx]));
                    }
                    if (declaredType == TYPE_STRING && current_offset + 1 < chunk->count) {
                        uint16_t len_idx = readU16BE(chunk, current_offset);
                        current_offset += 2;
                        if (len_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[len_idx]) == TYPE_INTEGER) {
                            fprintf(disasmOut(), " len=%lld", VAL_INT(chunk->constants[len_idx]));
                        }
                    } else if (declaredType == TYPE_FILE && current_offset + 2 < chunk->count) {
                        VarType elem_type = (VarType)chunk->code[current_offset++];
                        uint16_t elem_name_idx = readU16BE(chunk, current_offset);
                        current_offset += 2;
                        fprintf(disasmOut(), " elem=%s", varTypeToString(elem_type));
                        if (elem_name_idx != 0xFFFF && elem_name_idx < chunk->constants_count &&
                            VALUE_TYPE(chunk->constants[elem_name_idx]) == TYPE_STRING) {
                            fprintf(disasmOut(), " ('%s')", AS_STRING(chunk->constants[elem_name_idx]));
                        }
                    }
                }
            }
            fprintf(disasmOut(), "\n");
            return current_offset;
        }

        case WIDE_LOCAL: // Shown as the instruction it holds, with the whole slot
            if (offset + 2 < chunk->count && pscalOpcodeHasSlot(chunk->code[offset + 2])) {
                return printInstruction(chunk, offset + 2, procedureTable, chunk->code[offset + 1] << 8);
            }
            fprintf(disasmOut(), "%s\n", info->name);
            return offset + 1;
        case GET_LOCAL:
        case SET_LOCAL:
        case INC_LOCAL:
        case DEC_LOCAL:
        case GET_UPVALUE:
        case SET_UPVALUE:
        case GET_UPVALUE_ADDRESS:
        case RESET_LOCAL:
        case GET_LOCAL_ADDRESS: {
            int slot = (slot_high | chunk->code[offset + 1]);
            fprintf(disasmOut(), "%-16s %4d (slot)\n", info->name, slot);
            return offset + 2;
        }

        case INIT_FIELD_ARRAY:
        case INIT_FIELD_ARRAY16:
        case INIT_LOCAL_ARRAY: {
            bool wide = instruction == INIT_FIELD_ARRAY16;
            int target = wide ? readU16BE(chunk, offset + 1) : (slot_high | chunk->code[offset + 1]);
            if (wide) offset++;
            uint8_t dim_count = chunk->code[offset + 2];
            fprintf(disasmOut(), "%-16s %s:%d Dims:%d", info->name,
                    (instruction == INIT_LOCAL_ARRAY) ? "Slot" : "Field",
                    target, dim_count);
            int current_offset = offset + 3 + dim_count * 4;
            int next_offset = offset + 6 + dim_count * 4;
            if (current_offset < chunk->count) {
                VarType elem_type = (VarType)chunk->code[current_offset++];
                fprintf(disasmOut(), " Elem:%s", varTypeToString(elem_type));
                if (current_offset + 1 < chunk->count) {
                    uint16_t elem_name_idx = readU16BE(chunk, current_offset);
                    current_offset += 2;
                    if (elem_name_idx != 0xFFFF &&
                        elem_name_idx < chunk->constants_count &&
                        VALUE_TYPE(chunk->constants[elem_name_idx]) == TYPE_STRING &&
                        AS_STRING(chunk->constants[elem_name_idx])) {
                        fprintf(disasmOut(), " ('%s')", AS_STRING(chunk->constants[elem_name_idx]));
                    } else if (elem_name_idx != 0xFFFF) {
                        fprintf(disasmOut(), " idx=%u", elem_name_idx);
                    }
                }
            }
            fprintf(disasmOut(), "\n");
            return next_offset;
        }
        case INIT_LOCAL_FILE: {
            int slot = (slot_high | chunk->code[offset + 1]);
            VarType elem_type = (VarType)chunk->code[offset + 2];
            uint16_t name_idx = readU16BE(chunk, offset + 3);
            fprintf(disasmOut(), "%-16s %4d (slot) %-8s", "INIT_LOCAL_FILE", slot, varTypeToString(elem_type));
            if (name_idx != 0xFFFF) {
                fprintf(disasmOut(), " idx=%u", name_idx);
                if (name_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[name_idx]) == TYPE_STRING &&
                    AS_STRING(chunk->constants[name_idx])) {
                    fprintf(disasmOut(), " '%s'", AS_STRING(chunk->constants[name_idx]));
                }
            }
            fprintf(disasmOut(), "\n");
            return offset + 5;
        }
        case INIT_LOCAL_STRING: {
            int slot = (slot_high | chunk->code[offset + 1]);
            uint8_t length = chunk->code[offset + 2];
            fprintf(disasmOut(), "%-16s %4d (slot) %4d (len)\n", "INIT_LOCAL_STRING", slot, length);
            return offset + 3;
        }
        case INIT_LOCAL_POINTER: {
            int slot = (slot_high | chunk->code[offset + 1]);
            uint16_t name_idx = readU16BE(chunk, offset + 2);
            fprintf(disasmOut(), "%-16s %4d (slot) %4d", "INIT_LOCAL_POINTER", slot, name_idx);
            if (name_idx < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[name_idx]) == TYPE_STRING) {
                fprintf(disasmOut(), " '%s'", AS_STRING(chunk->constants[name_idx]));
            }
            fprintf(disasmOut(), "\n");
            return offset + 4;
        }
        case PUSH_TYPE_DEFAULT: {
            VarType type = (VarType)chunk->code[offset + 1];
            uint16_t name_idx = readU16BE(chunk, offset + 2);
            fprintf(disasmOut(), "%-16s %-8s %4d", "PUSH_TYPE_DEFAULT", varTypeToString(type), name_idx);
            if (name_idx < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[name_idx]) == TYPE_STRING) {
                fprintf(disasmOut(), " '%s'", AS_STRING(chunk->constants[name_idx]));
            }
            fprintf(disasmOut(), "\n");
            return offset + 4;
        }

        case GET_FIELD_ADDRESS:
        case GET_FIELD_ADDRESS_KEEP:
        case LOAD_FIELD_VALUE_BY_NAME:
        case GET_FIELD_ADDRESS16:
        case GET_FIELD_ADDRESS_KEEP16:
        case LOAD_FIELD_VALUE_BY_NAME16: {
            int wide = (info->operands[0] == 'K');
            unsigned const_idx = wide ? readU16BE(chunk, offset + 1)
                                      : chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s %4d ", info->name, (int)const_idx);
            if (const_idx < (unsigned)chunk->constants_count &&
                VALUE_TYPE(chunk->constants[const_idx]) == TYPE_STRING) {
                fprintf(disasmOut(), "'%s'\n", AS_STRING(chunk->constants[const_idx]));
            } else {
                fprintf(disasmOut(), "<INVALID FIELD CONST>\n");
            }
            return offset + (wide ? 3 : 2);
        }

        case ALLOC_OBJECT:
        case ALLOC_OBJECT16: {
            int wide = (instruction == ALLOC_OBJECT16);
            unsigned fields = wide ? readU16BE(chunk, offset + 1)
                                   : chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s %4d (fields)\n", info->name, (int)fields);
            return offset + (wide ? 3 : 2);
        }
        case GET_FIELD_OFFSET:
        case GET_FIELD_OFFSET16:
        case LOAD_FIELD_VALUE:
        case LOAD_FIELD_VALUE16: {
            int wide = (info->operands[0] == 'w');
            unsigned idx = wide ? readU16BE(chunk, offset + 1)
                                : chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s %4d (index)\n", info->name, (int)idx);
            return offset + (wide ? 3 : 2);
        }
        case GET_ELEMENT_ADDRESS:
        case LOAD_ELEMENT_VALUE: {
            uint8_t dims = chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s %4d (dims)\n", info->name, dims);
            return offset + 2;
        }
        case GET_ELEMENT_ADDRESS_CONST:
        case LOAD_ELEMENT_VALUE_CONST: {
            uint32_t flat = ((uint32_t)chunk->code[offset + 1] << 24) |
                            ((uint32_t)chunk->code[offset + 2] << 16) |
                            ((uint32_t)chunk->code[offset + 3] << 8) |
                            (uint32_t)chunk->code[offset + 4];
            fprintf(disasmOut(), "%-16s %10u (flat offset)\n", info->name, flat);
            return offset + 5;
        }

        case CALL_BUILTIN: {
            uint16_t name_index = readU16BE(chunk, offset + 1);
            uint8_t arg_count = chunk->code[offset + 3];
            const char* name = "<INVALID>";
            if (name_index < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[name_index]) == TYPE_STRING &&
                AS_STRING(chunk->constants[name_index])) {
                name = AS_STRING(chunk->constants[name_index]);
            }
            const char* lower_name = NULL;
            int lower_idx = getBuiltinLowercaseIndex(chunk, (int)name_index);
            if (lower_idx >= 0 && lower_idx < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[lower_idx]) == TYPE_STRING &&
                AS_STRING(chunk->constants[lower_idx])) {
                lower_name = AS_STRING(chunk->constants[lower_idx]);
            }
            if (lower_name && name && strcmp(name, lower_name) != 0) {
                fprintf(disasmOut(), "%-16s %5d '%s' (lower='%s') (%d args)\n",
                        "CALL_BUILTIN", name_index, name, lower_name, arg_count);
            } else {
                fprintf(disasmOut(), "%-16s %5d '%s' (%d args)\n",
                        "CALL_BUILTIN", name_index, name, arg_count);
            }
            return offset + 4;
        }
        case CALL_BUILTIN_PROC: {
            uint16_t builtin_id = readU16BE(chunk, offset + 1);
            uint16_t name_index = readU16BE(chunk, offset + 3);
            uint8_t arg_count = chunk->code[offset + 5];
            const char* name = NULL;
            if (name_index < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[name_index]) == TYPE_STRING &&
                AS_STRING(chunk->constants[name_index])) {
                name = AS_STRING(chunk->constants[name_index]);
            }
            if (!name) {
                name = getVmBuiltinNameById((int)builtin_id);
            }
            if (!name) name = "<UNKNOWN>";
            fprintf(disasmOut(), "%-16s %5u '%s' (%u args)\n",
                    "CALL_BUILTIN_PROC", builtin_id, name, arg_count);
            return offset + 6;
        }
        case CALL_USER_PROC: {
            uint16_t name_index = readU16BE(chunk, offset + 1);
            uint8_t arg_count = chunk->code[offset + 3];
            const char* name = NULL;
            if (name_index < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[name_index]) == TYPE_STRING &&
                AS_STRING(chunk->constants[name_index])) {
                name = AS_STRING(chunk->constants[name_index]);
            }

            const char* display_name = name ? name : "<INVALID>";
            int entry_address = -1;
            if (procedureTable && name && *name) {
                char lookup_name[MAX_SYMBOL_LENGTH + 1];
                strncpy(lookup_name, name, MAX_SYMBOL_LENGTH);
                lookup_name[MAX_SYMBOL_LENGTH] = '\0';
                toLowerString(lookup_name);
                Symbol* sym = hashTableLookup(procedureTable, lookup_name);
                sym = resolveSymbolAlias(sym);
                if (sym && sym->is_defined) {
                    entry_address = sym->bytecode_address;
                }
            }

            if (entry_address >= 0) {
                fprintf(disasmOut(), "%-16s %5u '%s' @%04d (%u args)\n",
                        "CALL_USER_PROC", name_index, display_name,
                        (uint16_t)entry_address, arg_count);
            } else {
                fprintf(disasmOut(), "%-16s %5u '%s' (%u args)\n",
                        "CALL_USER_PROC", name_index, display_name, arg_count);
            }
            return offset + 4;
        }
        case CALL_HOST: {
            uint8_t host_fn_id_val = chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s %4d (ID: %d)\n", "CALL_HOST", host_fn_id_val, host_fn_id_val);
            return offset + 2;
        }
        case CALL: {
            uint16_t name_index = readU16BE(chunk, offset + 1);
            uint32_t address = readU32BE(chunk, offset + 3);
            uint8_t declared_arity = chunk->code[offset + 7];
            const char* targetProcName = "<INVALID>";
            if (name_index < chunk->constants_count &&
                VALUE_TYPE(chunk->constants[name_index]) == TYPE_STRING &&
                AS_STRING(chunk->constants[name_index])) {
                targetProcName = AS_STRING(chunk->constants[name_index]);
            }
            fprintf(disasmOut(), "%-16s %04u (%s) (%d args)\n",
                    "CALL", address, targetProcName, declared_arity);
            return offset + 8;
        }
        case CALL_INDIRECT:
        case PROC_CALL_INDIRECT: {
            uint8_t arg_count = chunk->code[offset + 1];
            fprintf(disasmOut(), "%-16s (args=%d)\n", info->name, arg_count);
            return offset + 2;
        }
        case FORMAT_VALUE: {
            uint8_t width = chunk->code[offset+1];
            uint8_t precision = chunk->code[offset+2];
            fprintf(disasmOut(), "%-16s width:%d prec:%d\n", "FORMAT_VALUE", width, (int8_t)precision);
            return offset + 3;
        }
        case FORMAT_VALUE16: { /* width 0xFFFF: no width */
            uint16_t width = (uint16_t)((chunk->code[offset + 1] << 8) | chunk->code[offset + 2]);
            uint16_t precision = (uint16_t)((chunk->code[offset + 3] << 8) | chunk->code[offset + 4]);
            fprintf(disasmOut(), "%-16s width:%u prec:%d\n", "FORMAT_VALUE16", (unsigned)width,
                    precision == 0xFFFF ? -1 : (int)precision);
            return offset + 5;
        }
        case THREAD_CREATE: {
            uint32_t entry = readU32BE(chunk, offset + 1);
            fprintf(disasmOut(), "%-16s %04u\n", "THREAD_CREATE", entry);
            return offset + 5;
        }

        // CALL_METHOD has never had a disassembly case; it intentionally
        // still falls through to the default (output parity with the
        // hand-written switch this replaced).
        default:
            fprintf(disasmOut(), "Unknown opcode %d\n", instruction);
            return offset + 1;
    }
}

void pscalPrintInstruction(FILE* out, BytecodeChunk* chunk, int offset, HashTable* procedureTable) {
    FILE* before = s_disasm_out;
    s_disasm_out = out;
    printInstruction(chunk, offset, procedureTable, 0);
    s_disasm_out = before;
}

void pscalPrintConstant(FILE* out, const Value* value) {
    FILE* before = s_disasm_out;
    s_disasm_out = out;
    printConstantValue(value);
    s_disasm_out = before;
}

const char* pscalRoutineNameAt(HashTable* procedureTable, int offset) {
    return findProcedureNameByAddress(procedureTable, offset);
}

void disassembleBytecodeChunk(BytecodeChunk* chunk, const char* name, HashTable* procedureTable) {
    fprintf(disasmOut(), "== Disassembly: %s ==\n", name);
    fprintf(disasmOut(), "Offset Line Opcode           Operand  Value / Target (Args)\n");
    fprintf(disasmOut(), "------ ---- ---------------- -------- --------------------------\n");

    for (int offset = 0; offset < chunk->count; ) {
        const char* procNameAtOffset = findProcedureNameByAddress(procedureTable, offset);
        if (procNameAtOffset) {
            const char* routineTypeStr = "Routine"; // Default
            if (procedureTable) {
                Symbol* sym = lookupSymbolIn(procedureTable, procNameAtOffset); // Assumes lookupSymbolIn is robust
                if (sym && sym->type_def) {
                    if (sym->type_def->type == AST_FUNCTION_DECL) {
                        routineTypeStr = "Function";
                    } else if (sym->type_def->type == AST_PROCEDURE_DECL) {
                        routineTypeStr = "Procedure";
                    }
                }
            }
            fprintf(disasmOut(), "\n");
            fprintf(disasmOut(), "--- %s %s (at %04d) ---\n", routineTypeStr, procNameAtOffset, offset);
        }
        // Call the public, enhanced disassembleInstruction
        offset = disassembleInstruction(chunk, offset, procedureTable);
    }
    fprintf(disasmOut(), "== End Disassembly: %s ==\n\n", name);

    if (chunk->constants_count > 0) {
        fprintf(disasmOut(), "Constants (%d):\n", chunk->constants_count);
        for (int i = 0; i < chunk->constants_count; i++) {
            fprintf(disasmOut(), "  %04d: ", i);
            Value constantValue = chunk->constants[i];
            switch(constantValue.type) {
                case TYPE_STRING:
                case TYPE_UNICODE_STRING:
                    fprintf(disasmOut(), "STR   \"");
                    if (AS_STRING(constantValue)) {
                        printEscapedString(AS_STRING(constantValue));
                    } else {
                    fprintf(disasmOut(), "NULL_STR");
                    }
                    fprintf(disasmOut(), "\"");
                    int lower_idx = getBuiltinLowercaseIndex(chunk, i);
                    if (lower_idx >= 0 && lower_idx < chunk->constants_count &&
                        VALUE_TYPE(chunk->constants[lower_idx]) == TYPE_STRING &&
                        AS_STRING(chunk->constants[lower_idx]) &&
                        (!AS_STRING(constantValue) || strcmp(AS_STRING(constantValue), AS_STRING(chunk->constants[lower_idx])) != 0)) {
                        fprintf(disasmOut(), " (lower -> %04d: \"", lower_idx);
                        printEscapedString(AS_STRING(chunk->constants[lower_idx]));
                        fprintf(disasmOut(), "\")");
                    }
                    fprintf(disasmOut(), "\n");
                    break;
                case TYPE_CHAR:
                case TYPE_WIDECHAR:
                    fprintf(disasmOut(), "CHAR  ");
                    printConstantChar(&constantValue, true);
                    fprintf(disasmOut(), "\n");
                    break;
                case TYPE_NIL:
                case TYPE_VOID:
                    fprintf(disasmOut(), "%s\n", varTypeToString(constantValue.type));
                    break;
                default:
                    fprintf(disasmOut(), "%-5s ", constantTableTag(constantValue.type));
                    printConstantValue(&constantValue);
                    fprintf(disasmOut(), "\n");
                    break;
            }
        }
        fprintf(disasmOut(), "\n");
    }
}
