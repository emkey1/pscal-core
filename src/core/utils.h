#ifndef UTILS_H
#define UTILS_H
#include "core/type_registry.h"
#include "symbol/symbol.h"
#include "vm/vm.h"

#define OWNED_POINTER_SENTINEL ((AST*)(uintptr_t)(-1))

#define PASCAL_DEFAULT_FLOAT_PRECISION 6
/* =======================
   DEBUG MACROS & GLOBALS
   ======================= */
#ifdef DEBUG
    // In DEBUG builds, use the fprintf logic if dumpExec is enabled
    extern int dumpExec;   /* Global flag for execution debug dump */
    #define DEBUG_PRINT(...) do { if(dumpExec) fprintf(stderr, __VA_ARGS__); } while(0)

    // DEBUG_DUMP_AST will call the debugAST function
    #define DEBUG_DUMP_AST(node, indent) debugAST((node), (indent))
#else
    // In non-DEBUG builds, define DEBUG_PRINT to expand to nothing.
    // The compiler will simply remove any line like DEBUG_PRINT(...)
    #define DEBUG_PRINT(...)

    // DEBUG_DUMP_AST should still be defined as a no-op that takes the arguments
    #define DEBUG_DUMP_AST(node, indent) ((void)0)
#endif

#include "types.h"

// Pascal traditionally models the CHAR type as an 8-bit ordinal with a
// maximum value of 255.  Text output can still render those 8-bit values as
// UTF-8 (for example by mapping the classic CP437 graphics range), but the
// language-level CHAR ordinal range remains 0..255 for compatibility.
#define UNICODE_MAX 0x10FFFF
#define PASCAL_CHAR_MAX 255
// Bytecode related stuff
// Make sure Value and VarType are defined before these.
#define IS_BOOLEAN(value) (VALUE_TYPE(value) == TYPE_BOOLEAN)
#define AS_BOOLEAN(value) (VAL_INT(value) != 0) // Assumes i_val stores 0 for false, 1 for true

// Also useful:
#define IS_INTEGER(value) (isIntlikeType(VALUE_TYPE(value)))
#define AS_INTEGER(value) (asI64(value))
#define IS_REAL(value)    (isRealType(VALUE_TYPE(value)))
#define AS_REAL(value)    (asLd(value))
#define IS_STRING(value)  (isPascalStringType(VALUE_TYPE(value)))
// VM 2.0 Phase 4c: s_val is now a StringObj*; AS_STRING dereferences to its
// buffer so existing `AS_STRING(v)`/`AS_STRING(v) = X` call sites keep
// working -- but callers doing the latter must ensure v->s_val is already
// non-NULL first (see pscalStringEnsureObj) since dereferencing a NULL
// StringObj* to assign its buffer crashes exactly like any other NULL
// deref would.
#define AS_STRING(value)  (PSCAL_VALUE_PTR(value, StringObj)->buffer)
#define IS_CHAR(value)    (isPascalCharType(VALUE_TYPE(value)))
// VM 2.0 Phase 4i checkpoint 3d: c_val is gone; VAL_INT's TYPE_CHAR/
// TYPE_WIDECHAR cases already decode the exact codepoint from `bits`.
#define AS_CHAR(value)    ((int)VAL_INT(value))

static inline bool isPascalStringType(VarType t) {
    return t == TYPE_STRING || t == TYPE_UNICODE_STRING;
}

static inline bool isPascalCharType(VarType t) {
    return t == TYPE_CHAR || t == TYPE_WIDECHAR;
}

// Helper array to map Pscal color codes 0-7 to ANSI base numbers (30-37 or 40-47)
// Pscal: 0=Black, 1=Blue,  2=Green, 3=Cyan, 4=Red, 5=Magenta, 6=Brown(Yellow), 7=LightGray(White)
// ANSI:  x0=Black,x1=Red, x2=Green,x3=Yellow,x4=Blue,x5=Magenta,x6=Cyan,x7=White
static const int pscalToAnsiBase[8] = {
    0, // Pscal Black   -> ANSI Black (30/40 + 0)
    4, // Pscal Blue    -> ANSI Blue  (30/40 + 4)
    2, // Pscal Green   -> ANSI Green (30/40 + 2)
    6, // Pscal Cyan    -> ANSI Cyan  (30/40 + 6)
    1, // Pscal Red     -> ANSI Red   (30/40 + 1)
    5, // Pscal Magenta -> ANSI Magenta(30/40 + 5)
    3, // Pscal Brown   -> ANSI Yellow(30/40 + 3) (Brown is often dark yellow)
    7  // Pscal LtGray  -> ANSI White (30/40 + 7)
};

static inline bool isIntegerFamilyType(VarType t) {
    switch (t) {
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_INT32:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_BYTE:
        case TYPE_WORD:
            return true;
        default:
            return false;
    }
}

static inline __attribute__((always_inline)) bool isIntlikeType(VarType t) {
    if (isIntegerFamilyType(t)) {
        return true;
    }
    switch (t) {
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
        case TYPE_THREAD:
            return true;
        default:
            return false;
    }
}

static inline bool isRealType(VarType t) {
    switch (t) {
        case TYPE_CURRENCY:
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            return true;
        default:
            return false;
    }
}

static inline bool isPackedByteElementType(VarType t) {
    return t == TYPE_BYTE;
}

static inline bool arrayUsesPackedBytes(const Value* v) {
    return v && VALUE_TYPE(*v) == TYPE_ARRAY && ARRAY_IS_PACKED(*v);
}

static inline bool isOrdinalType(VarType t) {
    // Pascal ordinals: integer subranges, enumerations, char, boolean.
    // Treat INTEGER/BYTE/WORD/BOOLEAN/CHAR/ENUM as ordinal.
    return isIntlikeType(t) || isPascalCharType(t) || t == TYPE_ENUM;
}

static inline bool tryValueToOrdinal(const Value* v, long long* out) {
    if (!v || !out) {
        return false;
    }

    switch (v->type) {
        case TYPE_UINT64:
        case TYPE_UINT32:
        case TYPE_UINT16:
        case TYPE_UINT8:
        case TYPE_WORD:
        case TYPE_BYTE:
            *out = (long long)VAL_UINT(*v);
            return true;
        case TYPE_INT64:
        case TYPE_INT32:
        case TYPE_INT16:
        case TYPE_INT8:
        case TYPE_BOOLEAN:
            *out = VAL_INT(*v);
            return true;
        case TYPE_CHAR:
            *out = (unsigned char)AS_CHAR(*v);
            return true;
        case TYPE_WIDECHAR:
            *out = AS_CHAR(*v);
            return true;
        case TYPE_ENUM: {
            EnumObj *e = PSCAL_VALUE_PTR(*v, EnumObj);
            *out = e ? e->ordinal : 0;
            return true;
        }
        default:
            return false;
    }
}

static inline long long coerceToI64(const Value* v, VM* vm, const char* who) {
    long long ordinal = 0;
    if (tryValueToOrdinal(v, &ordinal)) {
        return ordinal;
    }
    runtimeError(vm, "Argument error: %s delta must be an ordinal, got %s.",
                 who, varTypeToString(v->type));
    return 0;
}

#define IS_INTLIKE(v) (isIntlikeType(VALUE_TYPE(v)))
#define IS_NUMERIC(v) (IS_INTLIKE(v) || isRealType((v).type))

VarType lookupBuiltinPascalTypeName(const char *name);
int pascalRecordTypePack(struct AST *recordType);
/* RecordObj.pack_align of a `bitpacked record`: each ordinal field takes
 * its bits, from any bit (pascalRecordTypePack). */
#define PSCAL_PACK_BITS 0xFF
/* True for a `bitpacked array` type (through aliases). */
bool pascalArrayTypeIsBitpacked(struct AST *arrayType);
/* The bits a value of an ordinal type takes in a bitpacked record or array
 * (builtin.c); 0 for another type. */
int pscalPascalOrdinalBits(const Value *v, struct AST *type_def);
/* Bytes Free Pascal gives a subrange type (1..5 is 1); 0 for another type. */
long long pscalPascalSubrangeSize(struct AST *t);
VarType pascalCastTargetType(const char *name);
bool pascalIsStringCastName(const char *name);
const char *builtinPascalTypeName(VarType type);

// Accessors (use your existing Value layout: i_val for INTEGER/BYTE/WORD/BOOLEAN)
static inline long long asI64(Value v) {
    switch (v.type) {
        case TYPE_UINT64:
        case TYPE_UINT32:
        case TYPE_UINT16:
        case TYPE_UINT8:
        case TYPE_WORD:
        case TYPE_BYTE:
            return (long long)VAL_UINT(v);
        default:
            return VAL_INT(v);
    }
}
static inline long double asLd(Value v) {
    switch (v.type) {
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            /*
             * VM 2.0 Phase 4i checkpoint 3d: VAL_REAL_LD already decodes
             * each of these three at its own natural precision (float's
             * bit pattern widened, double's bit pattern widened, or the
             * LongDoubleBox's own long double value) -- no separate
             * "widen the float specially" step needed anymore, since
             * there's only one stored representation per Value now, not
             * three kept in sync simultaneously.
             */
            return VAL_REAL_LD(v);
        case TYPE_CURRENCY:
            return (long double)(int64_t)v.bits / 10000.0L;
        case TYPE_UINT64:
            // asI64() is the signed reading of the bits; a qword of 2^63
            // or more must not turn negative when widened to a real.
            return (long double)VAL_UINT(v);
        default:
            return (long double)asI64(v);
    }
}
/* A number as a Double or a Single, rounded once. By way of asLd an integer would be rounded twice on its way to a
 * Single where long double is no wider than double, as on Apple's chips. */
static inline double asDbl(Value v) {
    return isRealType(v.type) ? VAL_REAL64(v) : v.type == TYPE_UINT64 ? (double)VAL_UINT(v) : (double)asI64(v);
}
static inline float asFlt(Value v) {
    return isRealType(v.type) ? VAL_REAL32(v) : v.type == TYPE_UINT64 ? (float)VAL_UINT(v) : (float)asI64(v);
}
/* `dest`, of a real type, takes the number `from`. */
static inline void setRealFrom(Value *dest, Value from) {
    if (dest->type == TYPE_FLOAT) {
        SET_REAL_VALUE(dest, asFlt(from));
    } else if (dest->type == TYPE_DOUBLE) {
        SET_REAL_VALUE(dest, asDbl(from));
    } else {
        SET_REAL_VALUE(dest, asLd(from));
    }
}

const char *varTypeToString(VarType type);
const char *tokenTypeToString(TokenType type);
const char *astTypeToString(ASTNodeType type);

// Symbol table debugging/dumping functions.
void dumpSymbolTable(void);
void dumpSymbol(Symbol *sym);

// VM 2.0 Phase 4c. pscalStringObjCreate: refcount=1, buffer=NULL.
// owner_type must be TYPE_STRING or TYPE_UNICODE_STRING -- both share this
// payload shape; owner_type becomes the ObjHeader's type tag, matching the
// same discipline createClosureEnv established in Phase 4b (load-bearing
// once ObjHeader.type becomes the sole record of a boxed Value's type in
// Phase 4i, not just a destructor-dispatch key today).
// pscalStringEnsureObj: if v->s_val is already non-NULL, a no-op; if NULL
// (a Value that's been memset+type-tagged but never had a string
// constructor run for it -- a common idiom in this codebase, e.g.
// building a temporary string Value by hand rather than calling
// makeString), allocates a fresh wrapper via
// pscalStringObjCreate(-1, VALUE_TYPE(*v)) (falling back to TYPE_STRING if
// v isn't yet tagged as either string type). Call this before any
// `AS_STRING(v) = X` / `STRING_MAX_LENGTH(v) = X` write where v->s_val
// might not exist yet.
StringObj *pscalStringObjCreate(int max_length, VarType owner_type);
void pscalStringEnsureObj(Value *v);
// The process-lifetime copy of `name`, one per distinct spelling (NULL for
// NULL). Record field names and enum type names are interned, so copying a
// record or an enum shares the pointer. Safe from any thread; lookups of an
// already-interned name take no lock.
const char *pscalInternName(const char *name);
/* A name as its file writes it. A Pascal unit and the program that uses it may each have a Total, and a routine's own
 * types end with the routine: where two would meet, the parser gives one a name no program can write, `total$ua` or
 * `tval$3`. The part from the `$` to the next period is for the tables; messages show the name without it. */
const char *pscalPlainName(const char *name);
const char *pscalEnumValueName(const Value *v);
int pscalEnumMemberCount(const Value *v);

/* A line number in a token, a tree or a message also says which file it is in. A line of the program's own file is the
 * plain number; one of a unit, an import or an included file has the file's number in the upper bits. So lines are
 * compared with pscalIsLineBelow, printed with pscalLineName or pscalPlaceName, and plain in the bytecode, which has
 * a table of its files. Rea and Aether keep plain numbers only. */
int pscalLineIn(const char *path, int line); /* `path` NULL: the program's own file */
int pscalNextLine(int line);                 /* the one below; a file's last countable line stays */
int pscalPlainLine(int line);
const char *pscalFileOfLine(int line);       /* NULL: the program's own file */
bool pscalLinesNameFiles(void);              /* there are other files than the program's own */
bool pscalIsLineBelow(int line, int other);  /* further down in the same file */
const char *pscalLineName(int line);              /* "L5", in a unit "ua.pas:5" */
const char *pscalPlaceName(int line, int column); /* "line 5, column 3", in a unit "line 5, column 3 of ua.pas" */
void pscalForgetLineFiles(void);             /* with the compiler's other state */

/* Text put together from several files has marks in it: what stands behind one is at that line and column. */
#define PSCAL_PLACE_MARK '\x01'
#define PSCAL_PLACE_MARK_SIZE 32
void pscalPlaceMark(char mark[PSCAL_PLACE_MARK_SIZE], int line, int column);
size_t pscalReadPlaceMark(const char *text, int *line, int *column); /* the mark's length; 0 when there is none */
void pscalDropPlaceMarks(char *text);

/* The ordinal that `name`, in any case, has in the enumeration `v` belongs to, or -1. */
int pscalEnumOrdinalOf(const Value *v, const char *name, size_t length);

// Bumped whenever a symbol table or the type table gains an entry, and at
// each compile's start and end. A record type's cached layout (see
// createEmptyRecord) is only reused while this is unchanged.
void pscalNoteTypeTablesChanged(void);
// The current value of that counter (lookupTypeCached keys on it).
uint64_t pscalTypeTablesGeneration(void);

// VM 2.0 Phase 4d. `fields` is a builder list (separately allocated nodes,
// interned names, each owning or aliasing storage within the list) or NULL
// (no known content yet); it is moved into the record's own field block and
// the nodes are freed. The wrapper itself is never NULL once created,
// matching StringObj/SetObj.
RecordObj *pscalRecordObjCreate(FieldValue *fields);
// A record of `field_count` fields, each named NULL, typed TYPE_VOID, holding
// nil in its own storage, with slot_index = its position (ALLOC_OBJECT's
// shape).
RecordObj *pscalRecordObjCreateAnonymous(uint32_t field_count);
// A field-by-field copy (makeCopyOfValue of each owned value; fields that
// share another field's storage keep sharing it in the copy).
RecordObj *pscalRecordObjCopy(const RecordObj *src);
// A record of `count` zeroed fields (no name, nil value, not owning storage),
// next-linked, with `extra` zeroed bytes after the field block for a
// RecordOverlay. For a reader that fills every field itself (cache.c's
// PSB3 decoder); it must set storage/owns_storage on each field.
RecordObj *pscalRecordObjAllocateRaw(uint32_t count, size_t extra);
// A fresh record of `recordType` with every field at its type's default, or
// NULL (after a diagnostic) when recordType is not a record type.
RecordObj *pscalRecordObjCreateForType(AST *recordType);
// The declared name/type of the field a record of `recordType` holds at
// `field_index` (the same lookup GET_FIELD_OFFSET does). Returns false when
// recordType has no such field.
bool pscalRecordTypeFieldInfo(AST *recordType, uint16_t field_index,
                              const char **out_name, AST **out_type_def,
                              VarType *out_declared_type);
// Releases the layout cached on a record type node (freeAST).
void pscalRecordTypeLayoutDiscard(AST *recordType);

// VM 2.0 Phase 4e/4f. Returns a fresh ArrayObj with refcount=1 and every
// field zeroed/NULL; callers set element_type/dimensions/bounds/etc.
// themselves afterward (mirroring how makeArrayND/makeEmptyArray/the
// pointer-to-array-type opcode handlers already build array metadata up
// field-by-field). pscalArrayEnsureObj lazily allocates one via this if
// v->array_val is NULL -- needed at the handful of sites (the
// pointer-to-array-type "temp_wrapper" pattern in vm.c) that build a
// TYPE_ARRAY Value's payload from scratch rather than through
// makeArrayND/makeEmptyArray.
ArrayObj *pscalArrayObjCreate(void);
void pscalArrayEnsureObj(Value *v);

// VM 2.0 Phase 4g. Returns a fresh EnumObj (refcount=1, enum_meta/
// enum_name NULL, ordinal 0); callers set fields afterward, same pattern
// as pscalArrayObjCreate. pscalEnumEnsureObj lazily allocates one via this
// if v->enum_val is NULL.
EnumObj *pscalEnumObjCreate(void);
void pscalEnumEnsureObj(Value *v);

// VM 2.0 Phase 4g. Returns a fresh FileObj (refcount=1, every field
// zeroed/NULL); callers set f/filename/record_size/etc afterward, same
// pattern as pscalArrayObjCreate. pscalFileEnsureObj lazily allocates one
// via this if v->f_val is NULL -- needed at vmBuiltinFopen (builtin.c),
// which flips a TYPE_VOID Value to TYPE_FILE and writes through
// AS_FILE/FILE_FILENAME without going through makeFile()/
// makeValueForType() first.
FileObj *pscalFileObjCreate(void);
void pscalFileEnsureObj(Value *v);

// VM 2.0 Phase 4g. Returns a fresh PointerObj (refcount=1, address/
// base_type_node NULL); callers set fields afterward, same pattern as
// pscalArrayObjCreate. Unlike FileObj's ensure-helper, copies of a
// TYPE_POINTER Value must always call this to allocate an INDEPENDENT
// PointerObj (never pscalObjRetain an existing one) -- see PointerObj's
// comment in core/types.h for why.
PointerObj *pscalPointerObjCreate(void);
void pscalPointerEnsureObj(Value *v);

// VM 2.0 Phase 4i checkpoint 3a. Returns a fresh, refcount=1 ClosureObj/
// InterfaceObj with every field zeroed/NULL; callers set fields
// afterward, same pattern as pscalArrayObjCreate. Copies retain the
// SAME wrapper (see ClosureObj's comment in core/types.h for why this
// is the file-like sharing precedent, not the pointer-like
// copy-on-construct one).
ClosureObj *pscalClosureObjCreate(void);
InterfaceObj *pscalInterfaceObjCreate(void);

MStream *createMStream(void);
void retainMStream(MStream* ms);
void releaseMStream(MStream* ms);
SetObj *pscalSetObjCreate(void); // VM 2.0 Phase 4c: refcount=1, empty
SetObj *pscalSetObjCreateSized(int capacity); // empty, with room for capacity members in its own block
bool pscalSetReserve(SetObj *s, int capacity); // room for capacity members; false when out of memory

// A set's membership bits (SetObj in types.h), built if they are not: 1 when
// every member is in 0..255 and none is listed twice, 2 otherwise. Sets are
// shared between threads once built; two threads building the same set's
// bits store the same words.
//
// The words are good for a list when bits_state, bits_for and bits_n all say
// so, and each may be left from an earlier list. A builder stores the words
// first and then those three in this order, each with release; a reader loads
// them in the opposite order, each with acquire. So a reader that takes any of
// the three from the builder has the words too, and the state that goes with
// them.
void pscalSetMaterialize(SetObj *s);

// s with its list built, if it was known by its bits alone. Call before
// reading set_values or set_size of a set that an operation may have made.
static inline SetObj *pscalSetList(SetObj *s) {
    if (s && atomic_load_explicit(&s->bits_state, memory_order_acquire) >= 3) pscalSetMaterialize(s);
    return s;
}

// bits_state (1 or 2) if s's bits are those of the n members at vals, else 0.
static inline int pscalSetBitsFor(SetObj *s, const long long *vals, int n) {
    if (atomic_load_explicit(&s->bits_n, memory_order_acquire) != n ||
        atomic_load_explicit(&s->bits_for, memory_order_acquire) != vals) {
        return 0;
    }
    return atomic_load_explicit(&s->bits_state, memory_order_acquire);
}

static inline int pscalSetBitsState(SetObj *s) {
    int st = atomic_load_explicit(&s->bits_state, memory_order_acquire);
    if (st >= 3) return 1;   // an operation's result: its bits are all of it
    const long long *vals = s->set_values;
    int n = vals ? s->set_size : 0;
    st = pscalSetBitsFor(s, vals, n);
    if (st) return st;
    uint64_t w[4] = { 0, 0, 0, 0 };
    st = 1;
    for (int i = 0; i < n; i++) {
        long long o = vals[i];
        if (o < 0 || o > 255) { st = 2; continue; }
        uint64_t m = (uint64_t)1 << (o & 63);
        if (w[o >> 6] & m) st = 2;
        w[o >> 6] |= m;
    }
    atomic_store_explicit(&s->bits_n, -1, memory_order_relaxed);
    for (int i = 0; i < 4; i++) atomic_store_explicit(&s->bits[i], w[i], memory_order_relaxed);
    atomic_store_explicit(&s->bits_state, (unsigned char)st, memory_order_release);
    atomic_store_explicit(&s->bits_for, vals, memory_order_release);
    atomic_store_explicit(&s->bits_n, n, memory_order_release);
    return st;
}

// Whether ordinal is a member of s.
static inline bool pscalSetHasOrdinal(SetObj *s, long long ordinal) {
    if (!s) return false;
    if (atomic_load_explicit(&s->bits_state, memory_order_acquire) >= 3) {
        return ordinal >= 0 && ordinal <= 255 &&
               ((atomic_load_explicit(&s->bits[ordinal >> 6], memory_order_relaxed) >> (ordinal & 63)) & 1u);
    }
    if (!s->set_values || s->set_size <= 0) return false;
    if (s->set_size > 4) {
        int st = pscalSetBitsState(s);
        if (ordinal >= 0 && ordinal <= 255)
            return (atomic_load_explicit(&s->bits[ordinal >> 6], memory_order_relaxed) >> (ordinal & 63)) & 1u;
        if (st == 1) return false;
    }
    for (int i = 0; i < s->set_size; i++) if (s->set_values[i] == ordinal) return true;
    return false;
}
// Frees a builder list that never became a record (values and nodes; names
// are interned and stay).
void freeFieldValue(FieldValue *fv);

// Free Pascal's bytes of a record's variant part, after its field_block
// (RecordObj.has_overlay): the byte offset and size of every field of the
// record (-1 and 0 where unknown), then the record's bytes, of which only
// the variant fields' are kept up to date. `active` is the field_block
// index of the variant field whose Value is newer than the bytes, or -1.
typedef struct RecordOverlay {
    int32_t active;
    uint32_t nbytes;
    uint32_t nfields;
    uint32_t reserved;
} RecordOverlay;

static inline RecordOverlay *recordOverlayOf(RecordObj *r) {
    return (r && r->has_overlay) ? (RecordOverlay *)(void *)&r->field_block[r->field_count] : NULL;
}
static inline int32_t *recordOverlayOffsets(RecordOverlay *ov) { return (int32_t *)(void *)(ov + 1); }
static inline int32_t *recordOverlaySizes(RecordOverlay *ov) { return recordOverlayOffsets(ov) + ov->nfields; }
static inline uint8_t *recordOverlayBytes(RecordOverlay *ov) { return (uint8_t *)(void *)(recordOverlaySizes(ov) + ov->nfields); }
static inline size_t recordOverlayAllocSize(uint32_t nfields, uint32_t nbytes) {
    return (sizeof(RecordOverlay) + sizeof(int32_t) * 2 * (size_t)nfields + nbytes + 7) & ~(size_t)7;
}
// Writes the active field's Value into the bytes (none is then active);
// returns the overlay, or NULL for a record without one.
RecordOverlay *pscalRecordOverlayFlush(RecordObj *r);
// The variant fields' Values all read from the bytes, for walks that read
// every field (typed files).
void pscalRecordOverlaySync(RecordObj *r);
// builtin.c: Free Pascal's layout of a record and the bytes of a value.
bool pscalOverlayMeasure(const RecordObj *r, int32_t *offsets, int32_t *sizes, long long *total);
bool pscalOverlayEncodable(const Value *v, struct AST *type_def, int depth);
void pscalOverlayEncode(const Value *v, struct AST *type_def, uint8_t *dst, long long size);
void pscalOverlayDecode(Value *cell, struct AST *type_def, const uint8_t *src, long long size);
// A field into (or from) its place in record r's overlay bytes; off and size
// in bits for a bitpacked record (PSCAL_PACK_BITS), else in bytes.
void pscalOverlayEncodeField(const RecordObj *r, const Value *v, struct AST *type_def, uint8_t *bytes,
                             long long nbytes, long long off, long long size);
void pscalOverlayDecodeField(const RecordObj *r, Value *cell, struct AST *type_def, const uint8_t *bytes,
                             long long nbytes, long long off, long long size);

// A variant arm whose shared storage holds another arm's kind of value is
// given its own type first, and a field of a variant overlay reads the
// part's bytes when another field was used last (see pscalVariantArmClaim
// in utils.c).
void pscalVariantArmClaim(FieldValue *field);

static inline Value *fieldValueStorage(FieldValue *field) {
    if (!field) {
        return NULL;
    }
    if (field->variant_shared || field->overlay_index) {
        pscalVariantArmClaim(field);
    }
    return field->storage ? field->storage : &field->value;
}

static inline const Value *fieldValueStorageConst(const FieldValue *field) {
    if (!field) {
        return NULL;
    }
    return field->storage ? field->storage : &field->value;
}

// Value constructors
// makeInt and makeBoolean are inline: every integer and comparison result
// the VM makes goes through them (out of line they were a tenth of a
// numeric program's time).
static inline Value makeInt(long long val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_INT32;
    SET_INT_VALUE(&v, val);
    return v;
}
Value makeReal(long double val);
Value makeFloat(float val);
Value makeDouble(double val);
Value makeLongDouble(long double val);
Value makeInt8(int8_t val);
Value makeUInt8(uint8_t val);
Value makeInt16(int16_t val);
Value makeUInt16(uint16_t val);
Value makeUInt32(uint32_t val);
Value makeInt64(long long val);
Value makeUInt64(unsigned long long val);

// Generic integer opcodes/constant-folding compute a `long long` result and
// need a Value as wide as their widest operand -- makeInt() alone always
// tags TYPE_INT32, whose tagged immediate is a real 32-bit budget (VM 2.0
// Phase 4i checkpoint 3d made this authoritative), so blindly using it
// would silently truncate int64/uint64 arithmetic.
//
// A result of narrower operands that does not fit INT32 widens to INT64
// rather than wrapping: the 64-bit result was already overflow-checked by
// the caller, and re-tagging it INT32 would silently drop the high bits
// (fact(20) printed -2102132736). A store into a narrower variable still
// converts at the store, so only unstored intermediates change. makeInt()
// itself stays non-widening: its many callers assume the result owns no
// heap box, and an INT64 does.
static inline Value pscalIntResultNarrow(long long result) {
    if (result < INT32_MIN || result > INT32_MAX) return makeInt64(result);
    return makeInt(result);
}
static inline Value pscalIntResultLike1(Value a, long long result) {
    if (VALUE_TYPE(a) == TYPE_UINT64) return makeUInt64((unsigned long long)result);
    if (VALUE_TYPE(a) == TYPE_INT64) return makeInt64(result);
    return pscalIntResultNarrow(result);
}
static inline Value pscalIntResultLike2(Value a, Value b, long long result) {
    if (VALUE_TYPE(a) == TYPE_UINT64 || VALUE_TYPE(b) == TYPE_UINT64) return makeUInt64((unsigned long long)result);
    if (VALUE_TYPE(a) == TYPE_INT64 || VALUE_TYPE(b) == TYPE_INT64) return makeInt64(result);
    return pscalIntResultNarrow(result);
}

/* Aether checked I/O (D73): whether the last aether_try_* read on this thread
 * succeeded; the try_ helpers read it right after the read. */
void pscalAetherSetLastIoOk(bool ok);
bool pscalAetherLastIoOk(void);

static inline Value makeByte(unsigned char val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_BYTE;
    SET_INT_VALUE(&v, val);
    return v;
}
Value makeWord(unsigned int val);
// Inline, as makeInt: every call, return and empty slot makes one.
static inline Value makeNil(void) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_NIL;
    v.bits = pscalTagNil();
    return v;
}
// VM 2.0 Phase 4j (Stage B): call before taking any address INTO a
// CoW-eligible boxed Value's payload that could be used to mutate it in
// place -- GET_ELEMENT_ADDRESS/GET_ELEMENT_ADDRESS_CONST,
// GET_FIELD_ADDRESS/16/_KEEP/16, and the string-char-address sites.
// Read-only value loads (LOAD_ELEMENT_VALUE, LOAD_FIELD_VALUE*) never take
// such an address to begin with, so they never need to call this.
// If `target`'s underlying object is shared (ObjHeader.refcount > 1, not
// counting character pointers pinning a string -- see StringObj.pins),
// clones it via makeCopyOfValue so the caller-about-to-mutate has a
// private copy; a no-op otherwise (unique already, or not a CoW-eligible
// type). TYPE_ARRAY with is_dynamic==true and TYPE_FILE are permanent
// exemptions -- see Docs/pscal_vm2_plan.md sec 5.10.5.
// The copy goes to *target, and addresses into it stay behind in the old
// storage. A program's variable is written after vmOwnCellForWrite (vm/vm.h),
// which leaves it where it is and gives the copy to those that share it.
void valueEnsureUnique(Value *target);
// Whole-value assignment of a record or static array into an existing one of
// the same shape, copying field by field / element by element into the
// target's own storage (recursively for nested records and static arrays)
// instead of replacing it. Pascal requires this: a VAR parameter or other
// address taken into the target must stay valid across `r := r2` / `a := b`.
// Returns false, leaving *target untouched, when either side is not such an
// aggregate, the shapes differ, or the target's storage is shared (the caller
// then replaces the value as before).
bool valueAssignAggregateInPlace(Value *target, const Value *src);
// The same for a VM's program, where parameters on the VM's stack may share
// the target's storage or that of a part of it (`Show(a[1])` in a routine that
// then assigns all of a): they get storage of their own, the target keeps its
// (vmOwnCellForWrite). So does a string of fixed length while one of its
// characters has an address. A part that something else shares is replaced.
bool valueAssignAggregateInPlaceFor(struct VM_s *vm, Value *target, const Value *src);
// Like valueAssignAggregateInPlaceFor for two arrays, but also writes into a
// dynamic or shared target: used for a row/slice view (`m[1] := row`), whose
// storage belongs to the array it was cut from. Returns false when the shapes
// (element count per dimension, packing) differ.
bool valueAssignArrayElementsInPlaceFor(struct VM_s *vm, Value *target, const Value *src);
// Exchanges the contents of two Value cells (the `Swap` builtin). A raw
// three-way struct swap conserves whatever references each cell already
// held (no clone, no retain/release needed either side), so this is just a
// named home for the pattern rather than a leftover raw Value copy outside
// the representation layer.
void pscalValueSwap(Value *a, Value *b);
// Value constructor for creating a Value representing a general pointer.
// Used by the 'new' builtin.
Value makePointer(void* address, AST* base_type_node); // <<< ADD THIS PROTOTYPE >>>
// Like makePointer(), but for an address that points directly INTO a live
// dynamic array's own storage (a GET_ELEMENT_ADDRESS/GET_ELEMENT_ADDRESS_CONST
// result) rather than a freestanding allocation. The caller's pin on `owner`
// goes to the resulting PointerObj (from pscalPointerRetainArray(), or the
// reference of a copyDynamicArraySnapshotValue() turned into one by
// pscalStorageCountAsPin() -- this function takes none itself); freeValue()
// gives it back when the pointer Value is torn down, keeping `owner` alive
// for exactly as long as this pointer is, even across a concurrent
// SetLength() on the same array. See PointerObj.retained_array's comment
// (core/types.h).
Value makeRetainedArrayElementPointer(void* address, AST* base_type_node, struct ArrayObj* owner);
// The same for the address of a part of what one of `owner`'s elements holds,
// an element of an inner array (PointerObj.inside_element).
Value makeInnerElementPointer(void* address, AST* base_type_node, struct ArrayObj* owner);
// A pin (StringObj.pins, RecordObj.pins, ArrayObj.pins): the reference that an
// address into a string, a record or an array holds on its storage. It
// keeps the storage alive without counting as a share of the value, so a write
// to the variable does not move it away from the address. A pin is two counts,
// and pscalStorageShares sees both of them changed or neither: in between,
// another thread took a pin for a share, gave the variable new storage, and
// left every address into it in memory that was freed.
void pscalStoragePin(ObjHeader *storage);
void pscalStorageUnpin(ObjHeader *storage);
// How many hold the storage besides one variable and the addresses into it.
uint32_t pscalStorageShares(ObjHeader *storage);
// A reference that is held already becomes a pin.
void pscalStorageCountAsPin(ObjHeader *storage);
// The pin a pointer holds on the array it points into.
void pscalPointerRetainArray(ArrayObj* owner);
void pscalPointerReleaseArray(ArrayObj* owner);
bool pscalKeepRow(Value* pointer);
// The number of the element that `po` leads to in the array it keeps alive (of
// the byte, in a packed one), or -1 when it leads to none of them. `total` gets
// how many there are, with those a shorter SetLength left behind (ArrayObj.
// kept_to) when `po` leads to one. An address past the last has number `total`.
long long pscalPointerElement(const PointerObj* po, long long* total);
// How many elements an address leads to, up to the end of its array: 0 for one
// outside it, -1 when that isn't known.
long long pscalPointerExtent(const PointerObj* po);
void pscalPointerSetExtent(PointerObj* po, long long extent);
// Releases what a pointer keeps alive besides its target address (the array
// it points into, a pinned string, the recorded extent): for a pointer
// variable that is about to point somewhere else in place, e.g. new(p).
void pscalPointerDropOwners(PointerObj *po);
// A pointer to a record field (GET_FIELD_ADDRESS); one to a variant field
// that shares its record's bytes is tagged with it (PointerObj.overlay_record).
Value makeFieldAddressPointer(FieldValue *field, struct AST *base_type_node, struct ArrayObj *owner);
void pscalPointerReleaseOverlay(PointerObj *po);
// dst takes src's variant-field tag (pin and reference), dropping its own.
void pscalPointerCopyOverlay(PointerObj *dst, const PointerObj *src);
// A STRING_CHAR_PTR_SENTINEL pointer to character `index` (a byte offset, or
// a code point index when `index_is_codepoint`) of the string in
// `*string_val`, at raw `address`. Retains and pins the string's StringObj
// (see PointerObj.retained_string) so the character stays addressable for as
// long as the pointer lives, whatever later happens to `*string_val`.
Value makeStringCharPointer(Value* string_val, size_t index, bool index_is_codepoint, char* address);
// The same for byte `index` of a StringObj itself (a PChar stepped along a
// string: Inc(p), p[i]). Index may be the string's length: its terminating #0.
Value makeStringObjCharPointer(StringObj* s, size_t index);
Value makeString(const char *val);
/* A builtin argument that should be text: a Char (a one-character Pascal
 * literal such as 'x') becomes a one-character string in place. The VM frees
 * the argument after the call either way. */
void pscalCharArgToString(Value *v);
Value makeStringLen(const char *val, size_t len);
Value makeChar(int c);
Value makeUnicodeString(const char *val);
Value makeUnicodeStringLen(const char *val, size_t len);

/* A text, or one letter, which then goes into `letter`. NULL for anything else. */
const char *valueText(const Value *v, char letter[5]);

/* The letter a char variable takes: a char, or a text of one letter. */
bool valueLetter(const Value *v, int *letter);

/* Whether a routine that wants a text can take this argument. One letter is a
 * text too ('a' in Pascal, a letter of several bytes in the other languages):
 * it becomes one where it stands, for the routine's caller to free. */
bool vmArgIsText(Value *arg);
Value makeWideChar(int c);
static inline Value makeBoolean(int b) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_BOOLEAN;
    SET_INT_VALUE(&v, b ? 1 : 0); // Store as 0 or 1
    return v;
}
Value makeFile(FILE *f);
Value makeRecord(FieldValue *rec);
Value makeMStream(MStream *ms);
// VM 2.0 Phase 5a checkpoint 5a-i: `owner` is the VM whose threads[] pool
// slot `threadId` names -- see TaskObj's comment in core/types.h.
struct VM_s;
TaskObj *createTaskObj(int threadId, struct VM_s *owner, uint32_t generation);
Value makeTask(int threadId, struct VM_s *owner, uint32_t generation);
// VM 2.0 Phase 5b checkpoint 5b-i: capacity is fixed at creation, never
// resized -- see ChannelObj's comment in core/types.h.
ChannelObj *createChannelObj(size_t capacity);
Value makeChannel(size_t capacity);

// Aether `Map[Text, T]` (D68; MapObj in core/types.h). pscalMapSet takes
// ownership of `value`; pscalMapFind returns the stored cell or NULL.
// pscalMapCopyValue copies a value the way a map stores it (arrays deeply,
// maps shared copy-on-write); pscalMapShareValue is the cheap read-out copy.
MapObj *pscalMapObjCreate(VarType value_type);
Value makeMap(VarType value_type);
Value *pscalMapFind(const MapObj *m, const char *key, size_t len);
void pscalMapSet(MapObj *m, const char *key, size_t len, Value value);
bool pscalMapRemove(MapObj *m, const char *key, size_t len);
MapObj *pscalMapClone(const MapObj *src);
Value pscalMapCopyValue(const Value *v);
Value pscalMapShareValue(const Value *v);
void pscalMapPrint(FILE *stream, const MapObj *m);
// Python repr of a double: the shortest round-trip digits (D74).
void pscalFormatRealRepr(double x, char *out, size_t n);
// Free Pascal's real text (Pascal front end): Write(x) / Write(x:w) and
// Write(x:w:d). Both return malloc'd text.
char *pscalFormatFpcRealScientific(long double x, bool is_single, int width);
char *pscalFormatFpcRealFixed(long double x, int width, int decimals);
char *pscalFpcFloatToStrF(double x, int format, int precision, int digits);
void pscalFpcSetFormatSettings(char dec, char thou, const char *cur, int curfmt, int negfmt, int curdec);
int pscalFpcCurrencyDecimals(void);
char *pscalFpcFormatFloat(const char *format, double x, char **error);
// A Currency's text from its count of ten-thousandths: decimals < 0 for
// Write(c) / Write(c:w), otherwise Write(c:w:d).
char *pscalFormatFpcCurrency(int64_t raw, int width, int decimals);
// A decimal literal's text ("922337203685477.5807") as a Currency's count of
// ten-thousandths, exactly; digits past the fourth decimal round half to
// even. False for text with an exponent or out of range.
bool pscalCurrencyFromDecimalText(const char *text, bool negative, int64_t *out_raw);
static inline Value makeCurrencyRaw(int64_t raw) {
    Value v;
    memset(&v, 0, sizeof(v));
    v.type = TYPE_CURRENCY;
    v.bits = (uint64_t)raw;
    return v;
}
char *pscalFormatFpcRealFixedTyped(long double x, bool is_single, int width, int decimals);
static inline Value makeVoid(void) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_VOID;
    v.bits = pscalTagVoid();
    return v;
}
Value makeValueForType(VarType type, AST *type_def, Symbol* context_symbol);
// owner_type must be TYPE_CLOSURE or TYPE_INTERFACE -- both share this
// same payload shape; owner_type becomes the ObjHeader's type tag so it's
// recoverable later (VM 2.0 Phase 4b, Docs/pscal_vm2_plan.md §5.10.3).
ClosureEnvPayload* createClosureEnv(uint16_t slot_count, VarType owner_type);
void retainClosureEnv(ClosureEnvPayload* env);
void releaseClosureEnv(ClosureEnvPayload* env);
// A captured variable that has outlived its stack frame (see the comment on
// ClosureEnvPayload). Shared by every closure that captured the same slot,
// so they still see each other's writes.
typedef struct ClosureCell {
    _Atomic uint32_t refcount;
    Value value;
    const Value* origin;   // the stack slot it was moved out of, or NULL
} ClosureCell;
// Returns a cell with refcount 1 that takes ownership of `value`.
ClosureCell* closureCellCreate(Value value);
void closureCellRetain(ClosureCell* cell);
void closureCellRelease(ClosureCell* cell);
// Makes slot `index` of `env` hold a reference to `cell` (retained here)
// and point at its value.
void closureEnvBindCell(ClosureEnvPayload* env, uint16_t index, ClosureCell* cell);
Value makeClosure(uint32_t entry_offset, struct Symbol_s* symbol, ClosureEnvPayload* env);
Value makeInterface(AST* interfaceType, ClosureEnvPayload* payload);

// Token
Token *newToken(TokenType type, const char *value, int line, int column);
Token *copyToken(const Token *orig_token);
void freeToken(Token *token);

// Misc
void freeProcedureTable(void);
void freeTypeTable(void);
int getTerminalSize(int *rows, int *cols);
void toLowerString(char *str);
void debugASTFile(AST *node);
Value makeEnum(const char *enum_name, int ordinal);
void freeValue(Value *v);

// VM 2.0 Phase 4i checkpoint 2. Returns true if `v->bits` (the tagged-
// word mirror) decodes to the same value the discrete legacy fields
// hold, for every scalar kind checkpoint 2 covers (VOID/NIL/BOOLEAN/
// CHAR/WIDECHAR/BYTE/WORD/INT8-32/UINT8-32/FLOAT/DOUBLE). Returns true
// (vacuously) for every type deferred to checkpoint 3 (heap-pointer
// types, TYPE_INT64/TYPE_UINT64/TYPE_LONG_DOUBLE) -- there is nothing to
// cross-check yet for those. Called unconditionally from freeValue
// (not gated behind DEBUG) so the full test suite actually exercises
// it; remove once checkpoint 3 makes bits the sole representation and
// there is nothing left to compare it against.
bool pscalValueBitsConsistent(const Value *v);
void printValueToStream(Value v, FILE *stream);
size_t encodeUtf8Codepoint(uint32_t codepoint, char out[5]);
size_t encodePascalCharUtf8(int value, char out[5]);
bool isValidUtf8Bytes(const char *text, size_t len);
bool decodeUtf8Codepoint(const char *text, size_t len, uint32_t *out_codepoint, size_t *out_advance);
size_t utf8CodepointCount(const char *text, size_t len);
bool utf8IsAscii(const char *text, size_t len);
size_t utf8ByteOffsetForCodepointIndex(const char *text, size_t len, size_t index);
bool isShellIdentifierStartCodepoint(uint32_t codepoint);
bool isShellIdentifierContinueCodepoint(uint32_t codepoint, bool allow_hash);
bool consumeShellIdentifier(const char *text, size_t len, size_t *out_advance, bool allow_hash);
void writePascalText(FILE *stream, const char *text, size_t len);
/* A lock that is waited with, and the wait: pthread_cond_timedwait, or pthread_cond_wait with no DEADLINE. When a
 * kill ends the thread in there, as it can in the app, the lock is free again. The caller holds no other, and
 * looks again at what it waits for: also a wait with no DEADLINE comes back now and then with nothing new. */
#if defined(PSCAL_TARGET_IOS)
#define PSCAL_WAIT_LOCK PTHREAD_ERRORCHECK_MUTEX_INITIALIZER
#else
#define PSCAL_WAIT_LOCK PTHREAD_MUTEX_INITIALIZER
#endif
int pscalWaitLockInit(pthread_mutex_t *lock);
int pscalCondWait(pthread_cond_t *cond, pthread_mutex_t *lock, const struct timespec *deadline);
#ifdef SUPPRESS_EXIT
/* The VM this thread runs now, or NULL, and the one before it: what pscalRunFail stops. */
struct VM_s *pscalRunOnVm(struct VM_s *vm);
struct VM_s *pscalRunVm(void);
/* Whether it has stopped `vm`: what went wrong is on the screen already. */
bool pscalRunStopped(const struct VM_s *vm);
/* Whether it was called on this thread while none ran, as in a compiler. Asking forgets it. */
bool pscalRunFailed(void);
#endif

/* All that is left to read from `stream`, or a whole file: malloc'd, with a NUL after its `*length`
 * bytes (NULL when they are not asked for). NULL with errno set when it cannot be read, which for a
 * folder is EISDIR. */
char *pscalReadTextStream(FILE *stream, size_t *length);
char *pscalReadTextWith(ssize_t (*get)(void *from, char *into, size_t room), void *from, size_t *length); // get as read()
char *pscalReadTextFile(const char *path, size_t *length);
bool pascalStreamTakesRawBytes(FILE *stream);
int calculateArrayTotalSize(const Value* array_val);

// Unit Stuff
char *findUnitFile(const char *unit_name);
/* The folders it looks in, a line each with why there is no such unit in it; to be freed. */
char *pascalUnitFolders(const char *unit_name);
/* The directory of the Pascal program being compiled. findUnitFile looks
 * there first (and in the current directory) for <unit>.pas, .pp and .pl,
 * as Free Pascal finds a program's own units beside it. */
void pscalSetPascalProgramDir(const char *dir);
void exportUnitEnumMembers(AST *unit_ast);
/* <dir above the running binary>/lib/<language>, which is <prefix>/lib/<language>
 * for an installed binary and the repo's own lib/<language> for ./build/<binary>.
 * False if the binary's path can't be read or doesn't fit. */
bool pscalLibDirBesideExecutable(const char *language, char *out, size_t out_size);
/* Enters what the unit's interface declares under the names the parser gave it. Called again once the unit's routines
 * have code, when the interface was needed before that (units that use each other). */
void linkUnit(AST *unit_ast, int recursion_depth);
Symbol *buildUnitSymbolTable(AST *interface_ast);
void freeUnitSymbolTable(Symbol *symbol_table);

// General helpers
// Helper function to map 0-15 to ANSI FG codes
int map16FgColorToAnsi(int pscalColorCode, bool isBold);
// Helper function to map 0-7 to ANSI BG codes
int map16BgColorToAnsi(int pscalColorCode);
bool applyCurrentTextAttributes(FILE* stream);
void resetTextAttributes(FILE* stream);
uint8_t computeCurrentTextAttr(void);

void markTextAttrDirty(void);

void setCurrentTextAttrFromByte(uint8_t attr);

// Arrays
Value makeArrayND(int dimensions, int *lower_bounds, int *upper_bounds, VarType element_type, AST *type_def);
Value makeEmptyArray(VarType element_type, AST *type_def);
int computeFlatOffset(Value *array, int *indices);
Value makeCopyOfValue(const Value *src);
Value copyDynamicArraySnapshotValue(const Value *src);
bool makeDynamicArraySliceValue(const Value *src, int consumed_dims, const int *indices,
                                 Value *out, bool *out_of_bounds);
/* Shared with vm.c's replaceValueCell(): both sides of a dynamic array's
 * fresh-publish/read race must serialize on this same mutex, or a reader's
 * whole-struct snapshot copy can interleave with a writer's whole-struct
 * publish and observe a torn header. See utils.c for the definition. */
extern pthread_mutex_t dynamic_array_refcount_mutex;
/* Shared with vm.c's copyValueForStack()/replaceValueCell(): VM 2.0 Phase
 * 4j's valueEnsureUnique() (utils.c) must serialize its check-then-clone
 * sequence on this same mutex, or two threads racing a write-time clone
 * (or a clone racing a cheap retain-share copy) against the SAME shared
 * object can each decide independently to clone, then stomp on each
 * other's install/release -- confirmed as a real heap-corruption crash
 * under a multithreaded stress test (two threads concurrently cloning the
 * same shared TYPE_RECORD). See vm.c for the definition. */
extern pthread_mutex_t value_cell_mutex;

/* Whether value_cell_mutex and dynamic_array_refcount_mutex must be taken
 * around a cell copy, clone or swap. They only order threads against each
 * other, so while the process has never had a second thread nothing can race
 * and they are skipped. "Never had a second thread" comes from libc, which
 * sees every thread however it was made (pthread_create, GCD, a framework's
 * own): Darwin's pthread_is_threaded_np() and glibc's __libc_single_threaded.
 * It is not a VM count: exsh's pipeline stages run on threads of their own
 * that share the shell's VM, and the iOS app runs several front ends at once,
 * so there the answer is always "lock". Only the thread that is about to
 * create the second thread can see the answer change, and it does so outside
 * any of these critical sections. -O0 always locks. Elsewhere (no such flag
 * in libc), always lock. */
#if defined(__APPLE__)
extern int pthread_is_threaded_np(void);
#elif defined(__GLIBC__) && defined(__has_include)
#if __has_include(<sys/single_threaded.h>)
#include <sys/single_threaded.h>
#define PSCAL_HAVE_LIBC_SINGLE_THREADED 1
#endif
#endif
static inline bool pscalCellLocksNeeded(void) {
#if defined(__APPLE__)
    if (pthread_is_threaded_np()) {
        return true;
    }
#elif defined(PSCAL_HAVE_LIBC_SINGLE_THREADED)
    if (!__libc_single_threaded) {
        return true;
    }
#else
    return true;
#endif
    return gPscalOptDisabled;
}

// Set operations
Value setUnion(Value setA, Value setB);
Value setDifference(Value setA, Value setB);
Value setIntersection(Value setA, Value setB);

#endif // UTILS_H
