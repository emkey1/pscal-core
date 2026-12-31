// src/core/types.h
#ifndef TYPES_H
#define TYPES_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <stdint.h>
#include <pthread.h> // ChannelObj (VM 2.0 Phase 5b checkpoint 5b-i) embeds a
                     // pthread_mutex_t/pthread_cond_t pair directly, same as
                     // vm.h's Mutex struct does for the mutex builtins.
#include "list.h"
#include <stdbool.h>
#include "common/frontend_symbol_aliases.h"
#include "core/var_type.h"
#include "core/obj_header.h" // ObjHeader is embedded in ClosureEnvPayload/MStream below (VM 2.0 Phase 4b)
#if defined(PSCAL_TARGET_IOS)
#include "runtime/vproc/vproc.h"
#include "runtime/vproc/vproc_stdio_shim.h"
#endif

// Default record size used for untyped files when RESET/REWRITE omit an
// explicit size. Turbo Pascal historically defaults to 128 bytes; mirror that
// so existing code that relies on the legacy behaviour keeps working.
#define PSCAL_DEFAULT_FILE_RECORD_SIZE 128

// Forward declaration of AST struct, as TypeEntry will use AST*
struct AST;

// Define TypeEntry here
typedef struct TypeEntry_s { // Use a named tag for robustness
    char *name;
    struct AST *typeAST; // Uses forward-declared struct AST
    struct TypeEntry_s *next;
    int levels;          // Records and arrays a value of it holds inside each other (type_registry.c)
    struct TypeNames *names; // The first entry of a table has an index of all its names (type_registry.c)
} TypeEntry;

/* Deepest legitimate nesting of embedded records (fields embedding records
 * embedding records...). Real programs stay in the single digits; declaring a
 * type that goes deeper is an error (type_registry.c), and at run time the
 * limit turns an embedding CYCLE into a diagnosable error instead of a
 * stack-overflow segfault. */
#define PSCAL_MAX_RECORD_EMBED_DEPTH 256

struct ValueStruct;
typedef struct FieldValue FieldValue;
struct Symbol_s;

// ObjHeader.type distinguishes TYPE_CLOSURE (a closure's captured-variable
// environment) from TYPE_INTERFACE (the same shape reused for an
// interface's receiver/table/class payload) -- both are set correctly at
// construction time by createClosureEnv's caller (VM 2.0 Phase 4b,
// Docs/pscal_vm2_plan.md §5.10.4/§5.10.3).
//
// A closure's slots[i] points at the variable it captured. While the
// defining frame is live that is the frame's own stack slot; when the frame
// returns, the VM moves the value into a ClosureCell on the heap and points
// slots[i] there (vmCloseCaptures), so a closure that outlives its frame
// never reads a dead slot. cells[i] is the cell slots[i] holds a reference
// to, or NULL while slots[i] still points into a stack (or, for an
// interface payload, at a cell the payload owns outright).
struct ClosureCell;
typedef struct ClosureEnvPayload {
    ObjHeader header;
    uint16_t slot_count;
    struct Symbol_s *symbol;
    struct ValueStruct **slots;
    struct ClosureCell **cells;
} ClosureEnvPayload;

// VarType and the TYPE_INTEGER/TYPE_REAL backwards-compatibility aliases
// live in core/var_type.h (included above), not here -- see that file's
// header comment for why.

typedef struct MStream {
    ObjHeader header; // VM 2.0 Phase 4b: header.type is always TYPE_MEMORYSTREAM
    unsigned char *buffer;
    int size;
    int capacity;
} MStream;

// VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1): a real,
// ObjHeader-refcounted wrapper around a slot in `owner`'s existing
// `threads[VM_MAX_THREADS]` pool -- unlike ClosureObj/InterfaceObj (plain,
// singly-owned, copy-on-construct: those types have genuine Pascal-level
// value semantics), a task has no meaningful value semantics at all -- it
// is a handle to a singular, unrepeatable in-flight computation, so every
// Value copy of a task must refer to the SAME underlying pool slot
// (retain-and-share with real refcounting, the same identity contract
// TYPE_FILE has -- Task values flow through ordinary CALL_BUILTIN argument/
// return paths, not VAR-parameter-only, so an untracked alias would leak or
// double-release). `owner` is the root VM of the program that spawned the
// task: every spawn uses the root's pool, including one issued inside a
// worker (a worker VM's own pool is reset on its next job and freed when it
// exits, which a task handle could outlive). Dropping a Task without ever awaiting/canceling it leaks its
// pool slot exactly as an un-joined THREAD_CREATE handle does today (see
// checkpoint 5a-i's writeup in the plan) -- pre-existing thread-pool
// behavior, not a new regression.
typedef struct TaskObj {
    ObjHeader header; // header.type is always TYPE_TASK
    int threadId;      // slot index in owner->threads[]
    struct VM_s *owner; // VM instance whose threads[] this slot belongs to
    uint32_t generation; // the job's Thread.jobGeneration; a slot reused by a
                         // later job no longer matches, so a stale task is
                         // refused rather than reaching that job
} TaskObj;

// VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2): a
// bounded MPMC ring buffer of Values, ObjHeader-refcounted like TaskObj --
// and, like TaskObj, retain-and-share on every Value copy rather than
// copy-on-construct: a channel has no meaningful value semantics either,
// its whole identity is the shared buffer, so every copy must refer to the
// SAME underlying ChannelObj (the same reasoning as TaskObj's comment
// above, not repeated in full here). Unlike TaskObj, a channel is NOT tied
// to any particular VM's threads[] slot -- it's meant to be created once
// and shared across however many tasks/threads hold a reference, so there
// is deliberately no `owner`/`VM*` field and no VM-level registry (the
// mmap-reservation growable-array machinery threads[]/mutexes[] use exists
// specifically because THOSE arrays hold long-lived pointers taken while a
// lock is held across a blocking wait -- a plain heap-allocated ChannelObj
// has no equivalent "array of slots referenced by index" problem to solve).
// `lock` guards every field below it; `notEmpty` is signaled by a
// successful Send (or broadcast by Close), `notFull` by a successful
// Receive (or broadcast by Close). `buf` is a ring buffer of exactly
// `capacity` Values (capacity is fixed at ChannelCreate time, never
// resized); `head` is the index of the oldest buffered Value, `count` how
// many slots are currently occupied. `closed` is monotonic -- once true,
// never reset to false.
typedef struct ChannelObj {
    ObjHeader header;        // header.type is always TYPE_CHANNEL
    pthread_mutex_t lock;
    pthread_cond_t notEmpty; // signaled/broadcast when count goes 0 -> >0, or on close
    pthread_cond_t notFull;  // signaled/broadcast when count goes capacity -> <capacity, or on close
    struct ValueStruct *buf; // ring buffer of exactly `capacity` Values (forward-referenced via the
                              // struct tag -- the Value typedef itself isn't visible yet this early
                              // in the file, same as FieldValue.storage below does)
    size_t capacity;
    size_t count;
    size_t head;
    bool closed;
} ChannelObj;

// Aether's `Map[Text, T]` (D68). Entries live in insertion order in
// `entries`; `index` is an open-addressed hash table of entry positions
// (-1 empty, -2 deleted) sized to a power of two. `remove` marks an entry
// dead and the table compacts once dead entries outnumber live ones, so
// iteration order is always insertion order. Values are boxed Values of any
// type. A map is a VALUE: copies retain-and-share the MapObj
// (copyValueForStack) and every mutation goes through valueEnsureUnique
// first, which clones a shared map (makeCopyOfValue). `value_type` is the
// declared value type (TYPE_UNKNOWN when not known): stores coerce Int to
// Real for a Real map, and values() builds its array with it.
typedef struct MapEntry {
    char *key;               // owned, NUL-terminated UTF-8
    size_t key_len;
    uint64_t hash;
    struct ValueStruct *value; // owned, one boxed Value
    bool live;
} MapEntry;

typedef struct MapObj {
    ObjHeader header;        // header.type is always TYPE_MAP
    VarType value_type;
    MapEntry *entries;
    int entry_count;         // used slots in entries (live + dead)
    int entry_cap;
    int live_count;
    int32_t *index;          // index_cap slots of entry positions
    int index_cap;           // power of two, or 0 before the first insert
} MapObj;

// VM 2.0 Phase 4c (Docs/pscal_vm2_plan.md §5.10.4/§5.10.3): field names
// (set_size, set_values) intentionally match the pre-4c embedded
// `Value.set_val` struct's field names, so `AS_SET(v).set_size`/
// `.set_values` call sites keep working unchanged once AS_SET dereferences
// a SetObj* instead of returning the embedded struct by value. `capacity`
// is new -- previously this codebase borrowed the unrelated
// `Value.max_length` field (via STRING_MAX_LENGTH) for set growth capacity,
// which stops working once
// STRING_MAX_LENGTH is redefined to reach into StringObj instead; sets now
// get a proper field of their own via SET_CAPACITY.
typedef struct SetObj {
    ObjHeader header; // header.type is always TYPE_SET
    int set_size;
    int capacity;
    long long *set_values;
    // A bit per member in 0..255 (every set of Char or Byte), built from the
    // list the first time it is asked for (pscalSetBitsState in utils.h) and
    // good while the list is the one it was built from: bits_for and bits_n
    // are that list and its length. bits_state: 0 not built; 1 every member
    // is in 0..255 and none is listed twice; 2 otherwise (the bits then hold
    // the members in range). The list stays what a set is; code that writes
    // it need not know of the bits, except to clear bits_state when it
    // replaces a list with another of the same length.
    _Atomic uint64_t bits[4];
    _Atomic(const long long *) bits_for;
    _Atomic int bits_n;
    _Atomic unsigned char bits_state;
    // The list is in the SetObj's own block, after it (pscalSetObjCreateSized):
    // not freed or grown by realloc (pscalSetReserve moves it out).
    unsigned char values_inline;
    // bits_state 3: the set is the union ('+'), difference ('-') or
    // intersection ('*') of lazy_a and lazy_b (both held, both with a list),
    // known so far by its bits alone: no list yet, set_size 0. Whatever
    // needs the list asks pscalSetList first, which builds it as the
    // operation always has (A's members in A's order, then for a union B's
    // that A lacks) and lets the two go; 4 while one thread does that.
    struct SetObj *lazy_a, *lazy_b;
    char lazy_op;
} SetObj;

// VM 2.0 Phase 4c: StringObj replaces the pre-4c pair of independent
// Value-level fields (`s_val` char*, `max_length` int). `buffer` is a
// PLAIN OWNED POINTER, not a flexible array member fused into the same
// allocation as the header -- deliberately, because the existing codebase
// has a widespread idiom of reassigning the whole buffer in place
// (`AS_STRING(v) = new_buf;`, used ~15 times across vm.c/builtin.c/
// symbol.c/exsh's shell_builtins.inc for string growth/concatenation/
// mutation), which a flexible array member cannot support (you cannot
// reassign a flexible array member as a whole, only index into it). This
// costs one extra allocation+indirection versus the single-allocation
// design originally sketched in the plan, but preserves every one of
// those call sites without rewriting the growth/mutation logic itself --
// only construction-order matters now (see pscalStringEnsureObj).
typedef struct StringObj {
    ObjHeader header; // header.type is TYPE_STRING or TYPE_UNICODE_STRING
    int max_length;   // -1 = unbounded (dynamic string); >0 = Pascal string[N]
    char *buffer;     // owned, NUL-terminated, or NULL; reassignable in place
    // Pascal's s[0] := Chr(n) shortening a string keeps the characters it
    // cut off here, as a ShortString keeps them past its length byte, so a
    // later s[0] := Chr(m) brings them back. A character written past the
    // length (s[i] := c, i up to the capacity) lands here too, without
    // changing the length. Owned, short_tail_len bytes (a #0 is a position
    // never written), or NULL.
    char *short_tail;
    size_t short_tail_len;
    // How many of header.refcount's references are character pointers
    // (PointerObj.retained_string) rather than Values holding the string.
    // A character pointer keeps the StringObj alive but is not a second
    // owner of its text, so valueEnsureUnique() discounts these: an
    // aliased s[i] must not make the next write to s clone the string away
    // from under the pointer (Swap(s[1], s[2]) would lose its writes).
    _Atomic uint32_t pins;
} StringObj;

// VM 2.0 Phase 4e/4f (Docs/pscal_vm2_plan.md §5.10.4/§5.10.3): the
// highest-risk type family in Stage A, per the plan's own risk register.
// `raw`/`elements` are plain owned pointers (matching StringObj/SetObj's
// precedent, not the flexible-array-member sketch) -- a real audit found
// the same whole-buffer-reassignment idiom here too (AS_ARRAY(v)=X /
// AS_ARRAY_RAW(v)=X, ~20 sites across vm.c/builtin.c).
//
// `is_dynamic` keeps its full pre-4e/4f semantic weight, not just a
// storage-strategy flag: dynamic (SetLength-managed) arrays have
// reference semantics today (multiple Values legitimately alias one
// ArrayObj, refcounted) while static arrays have Pascal value semantics
// (always deep-copied). This distinction lives in the copy logic
// (makeCopyOfValue), not in this struct's shape, and must survive
// unchanged -- Stage A only changes storage representation, not
// observable behavior (see plan §5.10.6).
//
// `lower_bound`/`upper_bound` (singular) are kept as their own fields,
// deliberately NOT folded into `lower_bounds[0]`/`upper_bounds[0]` even
// though the plan's §5.10.3 flags that fold as a decided-but-gated
// simplification -- bundling it into this already-highest-risk sub-phase
// was judged not worth the extra surface area; revisit as a separate,
// low-risk cleanup once arrays are otherwise stable.
//
// The refcount lives in the embedded ObjHeader (atomic, from Phase 4a),
// replacing the old separately-malloc'd `uint32_t *array_refcount` +
// `dynamic_array_refcount_mutex`-protected manual increment/decrement.
// IMPORTANT: during Stage A (this sub-phase), the mutex itself is NOT
// retired -- `value_cell_mutex`/`dynamic_array_refcount_mutex`'s pairing
// in `replaceValueCell`/`copyDynamicArraySnapshotValue` (vm.c/utils.c)
// still protects against a concurrent reader observing a torn multi-field
// `Value` struct, which remains a real hazard until Value itself shrinks
// to one atomically-storable word in Stage B (4i/4j) -- see the plan's
// §5.10.5 reasoning, which only applies once that precondition holds.
// Only the *counter mechanism* moves to the atomic ObjHeader refcount
// here; the mutex-protected critical sections around it are unchanged.
typedef struct ArrayObj {
    ObjHeader header; // header.type is always TYPE_ARRAY
    VarType element_type;
    struct AST *element_type_def; // AST typedef not yet visible this early in the file
    bool is_packed;
    bool is_dynamic;
    // A Pascal `bitpacked array`: only its Free Pascal layout differs (SizeOf,
    // FillChar, typed files), each ordinal element taking its bits.
    bool is_bitpacked;
    int dimensions;
    int lower_bound;   // single-dim convenience field; see comment above
    int upper_bound;
    int *lower_bounds;
    int *upper_bounds;
    union {
        uint8_t *raw;               // packed-byte storage
        struct ValueStruct *elements; // flat buffer of Value elements
    };
    // Physical element-slot count backing `raw`/`elements`, when it exceeds
    // the logical size implied by lower_bounds/upper_bounds (0 means "not
    // tracked, treat as equal to the logical size" -- every construction
    // site except resizeDynamicArrayValue's amortized-growth fast path
    // leaves this at its calloc-zero default). Lets a 1-D dynamic array
    // grown via repeated SetLength(a, length(a)+1) (the `a = a + [x]`
    // self-append idiom's compiled lowering, see ast_parser.c's
    // buildArrayAppend) over-allocate geometrically instead of resizing to
    // the exact requested length on every single call -- see
    // resizeDynamicArrayValue's "in-place amortized growth" fast path and
    // arrayObjDestroy's use of max(capacity, logical total) when freeing.
    int capacity;
    // What a shorter SetLength cut off stays in its slots, up to this one,
    // while addresses lead into the array (a VAR parameter, a pointer, what
    // a `with` works on). 0 when nothing is kept.
    int kept_to;
    // What was in such slots when a longer SetLength needed them again.
    struct ArrayObj *cut_off;
    // VM 2.0 Phase 4e/4f: non-NULL marks this ArrayObj as a lightweight
    // VIEW produced by makeDynamicArraySliceValue's flat-multi-dimensional
    // case (a partial index into a static array[..,..] yields a sub-array
    // rather than a scalar). A view's lower_bounds/upper_bounds/raw/
    // elements point *into* view_of's own buffers via pointer arithmetic
    // (mirroring the pre-4e/4f design, which shared src's raw pointers +
    // refcount directly) -- it owns none of them. Keeping view_of alive
    // via a retained ObjHeader reference is what keeps those pointers
    // valid; arrayObjDestroy checks this field first and, when set,
    // releases view_of and frees only the view struct itself instead of
    // running the normal full teardown.
    struct ArrayObj *view_of;
    // The view is what an address leads to (pscalKeepRow): its reference on view_of is a pin.
    bool view_pins;
    // References that keep this array alive without sharing its value:
    // addresses into it (PointerObj.retained_array), and a reader on one
    // thread copying the elements while VM threads run (vm.c's
    // copyValueForStack). valueEnsureUnique leaves them out of its shared
    // test, as it does a string's pins, so a writer never clones the array
    // away from other writers because of them, and so does SetLength.
    _Atomic uint32_t pins;
} ArrayObj;

// Definition of Type struct for enum metadata
typedef struct EnumType {
    char *name;         // Name of the enum type
    char **members;     // Array of member names
    int member_count;   // Number of members
} Type;

// VM 2.0 Phase 4g (Docs/pscal_vm2_plan.md sec 5.10.4/5.10.3): deliberately
// keeps `enum_name`, reversing the plan's original "drop it, derive from
// enum_meta->name" sketch -- a research pass (not assumption) found
// `enum_meta` is populated in only two places in the whole tree (both pure
// copy-forward from an already-set operand, never a fresh lookup/registry
// populate), while `enum_name` is load-bearing for actual logic (enum-type
// equality/compatibility checks via strcmp, Low()/High()'s lookupType() by
// name), not just display. Dropping it would need a real interned
// Type/EnumType registry this codebase doesn't have yet -- out of scope
// for a representation-only sub-phase. `enum_meta` moves in alongside it
// (non-owned, shared/interned elsewhere -- see the poison-pragma listing
// in utils.h, already treating it as boxing-adjacent before this sub-phase
// touched it).
// VM 2.0 Phase 4i (Docs/pscal_vm2_plan.md sec 5.10.4/5.10.3): `enum_type_def`
// added by 4i's own research pass -- a dedicated audit of every
// PTR_BASE_TYPE_NODE call site (undertaken because 4i's physical struct
// collapse leaves nowhere left for an unboxed top-level `base_type_node`
// field to live) found TYPE_ENUM values genuinely read/write it too, not
// just TYPE_POINTER: vm.c's Succ/Pred-family arithmetic macro copies it
// forward from operand to result, and symbol.c/utils.c set it at enum
// construction time. This is NOT the same data as `enum_meta` above --
// `enum_meta` is a non-owned pointer to interned member-name metadata,
// while `enum_type_def` is the enum's own AST_ENUM_TYPE definition node
// (used for type-compatibility bookkeeping), a completely different
// piece of state that happened to share one unboxed top-level field with
// TYPE_POINTER's own AST-node/sentinel usage pre-4i. Non-owned (never
// freed by EnumObj's destructor, exactly like enum_meta and exactly like
// the old top-level base_type_node field was never freed for any type).
// `enum_name` is an interned string (pscalInternName): shared by every copy,
// never freed, so copying an enum value no longer strdup's its type name.
typedef struct EnumObj {
    ObjHeader header; // header.type is always TYPE_ENUM
    Type *enum_meta;
    int32_t ordinal;
    const char *enum_name;
    struct AST *enum_type_def; // AST typedef not yet visible this early in the file
} EnumObj;

// VM 2.0 Phase 4g (Docs/pscal_vm2_plan.md sec 5.10.4/5.10.3): revised
// before implementation by 4g's own research pass -- the original sketch
// omitted `element_type`/`element_type_def`, but those are legitimately
// part of a typed file's (`file of X`) state, not dead weight, and are
// exactly the pair whose *array*-side collision already broke TYPE_FILE
// once in 4e/4f (see FILE_ELEMENT_TYPE/FILE_ELEMENT_TYPE_DEF's history
// below). Folding them in now closes that loose end. Exempt from Stage
// B's CoW/uniqueness path entirely (a file's OS handle has identity that
// must never be cloned); makeCopyOfValue's TYPE_FILE case retains the
// same FileObj rather than deep-copying, consistent with that exemption.
typedef struct FileObj {
    ObjHeader header; // header.type is always TYPE_FILE
    FILE *f;
    char *filename;
    int record_size;
    bool record_size_explicit;
    VarType element_type;
    struct AST *element_type_def; // AST typedef not yet visible this early in the file
} FileObj;

// VM 2.0 Phase 4g (Docs/pscal_vm2_plan.md sec 5.10.4/5.10.3): boxed ONLY
// `address` at first -- a 4g audit pass found `base_type_node` read/
// written on TYPE_ENUM and (apparently) TYPE_RECORD values too, not just
// TYPE_POINTER, and concluded boxing it into a TYPE_POINTER-only union
// member would reintroduce the "dual-purpose field reached through a
// type-specific union member" crash class already found twice that
// sub-phase. So `base_type_node` was left as a plain, unboxed top-level
// `Value` field, deliberately unboxed by PointerObj.
//
// **Reversed in 4i, by a follow-up audit forced by the physical struct
// collapse (there is nowhere left for an unboxed top-level field to live
// once `Value` becomes one `uint64_t`).** That audit found 4g's "TYPE-
// AGNOSTIC" conclusion was broader than the evidence supported:
// TYPE_RECORD turned out to be a red herring -- zero actual construction
// site anywhere sets a record's own `base_type_node` (the CALL_METHOD
// class-name lookup that reads it does so on a dereferenced record whose
// `base_type_node` is always NULL in practice; `makeValueForType`'s
// `TYPE_RECORD` case never touches it). Only two real users exist:
// TYPE_POINTER (this struct) and TYPE_ENUM (which gets its own
// `enum_type_def` field on `EnumObj` instead -- see that struct's
// comment). Every "generic assignment-preservation" call site that used
// to read/write `PTR_BASE_TYPE_NODE` on a value of unknown type (vm.c's
// `replaceValueCell`/`vmStoreThreadMyself`/`SET_INDIRECT`'s fallback
// path, `resolveRecordTypeFromBaseValue`, `CALL_METHOD`'s className
// lookup, two `DEBUG_PRINT`s in symbol.c) is now guarded by an explicit
// `VALUE_TYPE(v) == TYPE_POINTER` check before calling
// `PTR_BASE_TYPE_NODE`, matching every other `PSCAL_VALUE_FIELD`-based
// accessor's contract (valid only when the Value is actually that type).
// `PTR_BASE_TYPE_NODE`'s macro body now dereferences `ptr_val`, so an
// unguarded call on a non-pointer Value is a real bug (reads garbage
// through the wrong union member), not a latent-but-harmless no-op the
// way it was pre-4i.
//
// The `mode` field replacing the sentinel-in-`base_type_node` overload
// is still separately deferred (a different audit found the proposed
// 4-value enum covers only 3 of 7 real sentinels across ~90 call sites)
// -- this move ships the sentinel scheme completely unchanged, just
// relocated to live inside PointerObj instead of at Value's top level.
//
// **Copy-on-construct, not copy-on-write -- confirmed necessary, not just
// theoretical.** makeCopyOfValue/copyValueForStack must always allocate a
// FRESH, independent PointerObj per copy (never pscalObjRetain an
// existing one). An earlier draft of this file tried a bare, unretained
// alias instead (reasoning by analogy from FileObj, where CALL_BUILTIN's
// argument cleanup then skipped freeValue for TYPE_FILE specifically) --
// that reasoning does NOT transfer to pointers: unlike file arguments,
// transient TYPE_POINTER copies get freeValue'd directly and
// unconditionally by plenty of opcodes that carry no such skip (found by
// actually running `px := @x; px^ := 99;`, which crashed -- px^'s read
// pushed a bare-aliased copy of px's own PointerObj via GET_GSLOT, and
// SET_INDIRECT's ordinary freeValue on that transient copy released px's
// real, persistent wrapper out from under it). Every copy must therefore
// be genuinely independent (refcount 1, never shared) -- which in turn
// means CALL_BUILTIN's argument cleanup (vm.c) must NOT skip freeValue
// for TYPE_POINTER (nor, now that file copies retain, TYPE_FILE), since a fresh,
// unshared wrapper needs exactly one release to avoid leaking, and
// nothing else will ever provide it. `base_type_node` is copied forward
// into the fresh wrapper by makeCopyOfValue exactly as `address` is --
// see that function's TYPE_POINTER case.
typedef struct PointerObj {
    ObjHeader header; // header.type is always TYPE_POINTER
    struct ValueStruct *address;
    struct AST *base_type_node; // AST typedef not yet visible this early in the file
    // VM 2.0 follow-up to dynamic_array_fresh_publish_race (pscal-core
    // f65432e): GET_ELEMENT_ADDRESS/GET_ELEMENT_ADDRESS_CONST hand out a
    // raw `address` pointing directly INTO a live dynamic ArrayObj's own
    // `elements`/`raw` buffer (needed for SET_INDIRECT, VAR-parameter
    // aliasing, and Inc/Dec-style read-modify-write -- unlike
    // LOAD_ELEMENT_VALUE, this opcode cannot get away with returning a
    // detached copy). A concurrent SetLength() on the same array can free
    // that buffer once this pointer has already been handed out, unless
    // something keeps the owning ArrayObj alive for exactly as long as
    // this PointerObj is. Non-NULL here means this PointerObj holds
    // exactly one retained reference (dynamic_array_refcount_mutex-
    // protected, ObjHeader-refcounted, same convention as ArrayObj's own
    // `view_of`) on the ArrayObj that `address` points into; freeValue's
    // TYPE_POINTER case releases it, and makeCopyOfValue's TYPE_POINTER
    // case re-retains it for the copy (copy-on-construct, matching every
    // other PointerObj field). Deliberately independent of
    // `base_type_node`'s existing sentinel scheme (OWNED_POINTER_SENTINEL
    // et al): unlike those flavors, this pointer's target is not itself a
    // freestanding owned allocation, and base_type_node still needs to
    // carry the real element type AST for chained indexing/field access,
    // so this can't reuse that field the way the sentinels do.
    struct ArrayObj *retained_array;
    // `address` is not that of one of retained_array's elements but lies in
    // storage of its own inside one: a record's field, an element of an inner
    // array. Such storage can begin exactly where the elements end, so the
    // address alone doesn't tell it from one just past them.
    bool inside_element;
    // The same idea for a STRING_CHAR_PTR_SENTINEL address made by
    // GET_ELEMENT_ADDRESS(_CONST)/GET_CHAR_ADDRESS: one retained (and
    // pinned, see StringObj.pins) reference on the StringObj the character
    // lives in, plus its position, so SET_INDIRECT/GET_INDIRECT re-index the
    // string's current buffer (with a bounds check) instead of trusting
    // `address`, which goes stale once the string is reassigned or resized.
    // `string_index` is a byte offset, or a code point index when
    // `string_index_is_codepoint` (a UnicodeString, whose characters are
    // UTF-8 sequences of varying length). NULL for every other pointer,
    // including raw char pointers made elsewhere, which keep using
    // `address`.
    struct StringObj *retained_string;
    size_t string_index;
    bool string_index_is_codepoint;
    // For the address of an element of an array (`buf[0]`) that the pointer
    // does not keep alive: how many elements there are from `address` to the
    // array's end, so that what reads and writes them as untyped memory
    // through the pointer (BlockRead) cannot run past it. Negative once the
    // pointer was moved past it, and of no meaning without extent_known. Ask
    // pscalPointerExtent (utils.h), which knows the array where there is one.
    long long extent;
    bool extent_known;
    // A typed pointer over bytes (Free Pascal's PWord(@s[i]), PUInt64(@buf[k]),
    // or pw := @b[k] for a pw: ^Word): the VarType it reads and writes, that
    // many bytes, little-endian, at a string-byte or raw-byte address.
    // 0 = the pointer's own element. Set by __pas_view_pointer and by an
    // assignment of a byte address to a typed pointer variable.
    uint8_t view_type;
    // The address of a Pascal variant field that shares its record's bytes
    // (FieldValue.overlay_index): the record, retained and pinned
    // (RecordObj.pins), and 1 + the field's index. AS_POINTER brings the
    // field up to date with the other arms before handing out `address`, so
    // reads and writes through the pointer (a VAR parameter, @r.f) meet the
    // arms' stores in order, as Free Pascal's shared bytes do.
    struct RecordObj *overlay_record;
    uint16_t overlay_field;
} PointerObj;

void pscalPointerOverlayClaim(PointerObj *po);

static inline struct ValueStruct **pscalPointerAddressSlot(PointerObj *po) {
    if (po->overlay_record) {
        pscalPointerOverlayClaim(po);
    }
    return &po->address;
}

// VM 2.0 Phase 4i checkpoint 3a (Docs/pscal_vm2_plan.md sec 5.10.3/
// 5.10.4): TYPE_CLOSURE/TYPE_INTERFACE were never actually boxed into a
// single heap pointer in 4b -- that sub-phase ported the *payload*
// (ClosureEnvPayload, `env`/`payload` below) onto ObjHeader, but the
// Value-level union members stayed inline multi-field anonymous structs
// (`entry_offset`+`symbol`+`env`, `type_def`+`payload`). That was fine
// for every prior sub-phase (physical layout was never the concern
// until now), but it means these two types don't fit in a single
// tagged-word `bits` pointer as they stand -- boxing them properly is a
// checkpoint 3 prerequisite, not optional. Field names/order match the
// old inline structs exactly, so every existing `AS_CLOSURE(v).field`/
// `AS_INTERFACE(v).field` call site keeps compiling unchanged once
// AS_CLOSURE/AS_INTERFACE dereference a pointer instead of returning the
// struct by value (same coexistence trick as AS_ENUM/AS_SET).
//
// **Deliberately NOT ObjHeader-based, unlike every other boxed type in
// this file -- a real conflict found only by trying it.** `ObjHeader`'s
// generic retain/release dispatch keys SOLELY on `VarType`, one
// destructor slot per type. But `ClosureEnvPayload` (the `env`/`payload`
// field below) ALREADY claims both `TYPE_CLOSURE` and `TYPE_INTERFACE`
// as ITS OWN `header.type` (see `createClosureEnv`'s `owner_type`
// parameter and `registerClosureEnvDestructor` in core/utils.c, both
// from 4b) -- the payload uses these two tags to distinguish which kind
// of construct owns it, not to mean "this object IS a Value-level
// TYPE_CLOSURE/TYPE_INTERFACE wrapper". A `ClosureObj`/`InterfaceObj`
// with its own embedded `ObjHeader` tagged the same way collides on that
// single destructor slot -- confirmed by `pscalObjRegisterDestructor`
// aborting ("already has a destructor registered") the first time a
// real closure was created and boxed under this scheme.
//
// The fix: these two wrappers don't need refcounting of their own at
// all. The only actually-shared, actually-refcounted resource is
// `env`/`payload` itself (already ObjHeader-based, already retained/
// released via `retainClosureEnv`/`releaseClosureEnv`); `entry_offset`/
// `symbol`/`type_def` are plain copyable data with no ownership
// semantics. So each wrapper is a plain, singly-owned heap allocation
// (no `pscalObjRegisterDestructor`, no `pscalObjRetain`) --
// `makeCopyOfValue` allocates a FRESH wrapper per copy and copies
// `entry_offset`/`symbol`/`type_def` by value, retaining the SAME
// `env`/`payload` (copy-on-construct for the wrapper, share-by-retain
// for the payload it points at) -- observably identical to sharing the
// wrapper itself would have been, since `env`/`payload` identity (not
// wrapper identity) is what every comparison/dispatch site actually
// checks (confirmed: vm.c's closure-equality check compares
// `entry_offset`/`symbol`/`env` field values, never wrapper pointers).
// `freeValue` releases `env`/`payload` then frees the wrapper directly.
typedef struct ClosureObj {
    uint32_t entry_offset;
    struct Symbol_s *symbol;
    ClosureEnvPayload *env;
} ClosureObj;

typedef struct InterfaceObj {
    struct AST *type_def; // AST typedef not yet visible this early in the file
    ClosureEnvPayload *payload;
} InterfaceObj;

// Forward declaration of AST
typedef struct AST AST;

typedef struct RealValue { float f32_val; double d_val; long double r_val; } RealValue;

// VM 2.0 Phase 4i checkpoint 3d: the physical collapse (Docs/
// pscal_vm2_plan.md sec 5.10.1/5.10.4). `Value` shrinks from its
// checkpoint-3c shape (176 bytes: i_val/u_val/RealValue/a union of every
// heap-pointer type/array metadata/file metadata/etc, all coexisting with
// `bits` purely for cross-checking) down to two fields. `bits` is now the
// SOLE storage for every payload -- immediates decode inline via the
// pscalUntagX family (TYPE_INT64/UINT64 hold their raw 64-bit pattern),
// heap-pointer types (including the checkpoint-3c LongDoubleBox and the
// checkpoint-3a ClosureObj/InterfaceObj)
// decode via pscalUntagPointer + PSCAL_VALUE_PTR. `pscalValueBitsConsistent`
// is deleted along with every field it cross-checked -- there is nothing
// left to compare `bits` against.
//
// `type` deliberately stays as an explicit field rather than being
// inferred structurally from `bits` alone (the plan's original sketch),
// discovered to be the right call while implementing this checkpoint:
// every heap-pointer type's wrapper struct starts with an ObjHeader
// carrying its own `.type` EXCEPT ClosureObj/InterfaceObj, which are
// deliberately NOT ObjHeader-based (checkpoint 3a: giving them one would
// collide with ClosureEnvPayload's own reuse of the TYPE_CLOSURE/
// TYPE_INTERFACE destructor-registration tags). Retrofitting a
// discriminant onto two structs specifically to avoid one extra 4-byte
// field on every Value was judged not worth the complexity or the
// pointer-dereference cost on VALUE_TYPE(v), the single most
// frequently-read property of any Value in the VM. sizeof(Value) is 16
// bytes (4-byte VarType + 4 bytes padding + 8-byte bits) -- an 11x
// reduction from 176, achieving Phase 4's actual goal (a small,
// cheap-to-copy Value) without literal single-word purity.
// VM 2.0 Phase 7 (Docs/pscal_vm2_plan.md §7.1): backend_ast/pscal_ext_api.h
// (the plugin ABI header) defines a byte-identical mirror of this struct
// under the same guard, so a translation unit that includes both this file
// and pscal_ext_api.h (true only for the sqlite-as-plugin proof, which sits
// on both sides of the ABI boundary) sees exactly one definition regardless
// of include order, instead of a redefinition error.
#ifndef PSCAL_VALUE_TYPE_DEFINED
#define PSCAL_VALUE_TYPE_DEFINED
typedef struct ValueStruct {
    VarType type;
    uint64_t bits;
} Value;
#endif

// VM 2.0 Phase 4i checkpoint 2: dispatches on `dest->type` (already set by
// every call site below -- every scalar constructor sets `.type` before
// calling SET_INT_VALUE/SET_REAL_VALUE/SET_CHAR_VALUE, and SET_VALUE_TYPE
// itself sets `.type` first thing) to compute the matching tagged word.
// Heap-pointer types and TYPE_INT64/TYPE_UINT64/TYPE_LONG_DOUBLE are
// deferred to checkpoint 3 (see Value's own comment) -- `default: break`
// leaves `bits` whatever SET_VALUE_TYPE last put there for those types,
// which pscalValueBitsConsistent knows to skip.
static inline void pscalValueSetIntBits(Value *dest, long long val) {
    switch (dest->type) {
        case TYPE_BOOLEAN:  dest->bits = pscalTagBoolean(val != 0); break;
        case TYPE_CHAR:     dest->bits = pscalTagChar((char)val); break;
        case TYPE_WIDECHAR: dest->bits = pscalTagWideChar((uint32_t)val); break;
        case TYPE_BYTE:     dest->bits = pscalTagByte((uint8_t)val); break;
        case TYPE_WORD:     dest->bits = pscalTagWord((uint16_t)val); break;
        case TYPE_INT8:     dest->bits = pscalTagInt8((int8_t)val); break;
        case TYPE_UINT8:    dest->bits = pscalTagUInt8((uint8_t)val); break;
        case TYPE_INT16:    dest->bits = pscalTagInt16((int16_t)val); break;
        case TYPE_UINT16:   dest->bits = pscalTagUInt16((uint16_t)val); break;
        case TYPE_INT32:    dest->bits = pscalTagInt32((int32_t)val); break;
        case TYPE_UINT32:   dest->bits = pscalTagUInt32((uint32_t)val); break;
        case TYPE_THREAD:   dest->bits = pscalTagInt32((int32_t)val); break;
        // TYPE_INT64/TYPE_UINT64 store their 64-bit pattern directly in
        // `bits`. They used to be heap-boxed (Int64Box), which cost a
        // malloc per integer result and per copy, and let an in-place
        // update free a box a concurrent reader was still copying. `type`
        // is an explicit field, so nothing needs `bits` itself to say
        // what kind of word it holds.
        case TYPE_INT64:
        case TYPE_UINT64:   dest->bits = (uint64_t)val; break;
        // Currency holds ten-thousandths: the integer n is n * 10000.
        case TYPE_CURRENCY: dest->bits = (uint64_t)((int64_t)val * 10000); break;
        default: break;
    }
}

// A real as Currency's count of ten-thousandths: x * 10000 in double
// precision, rounded to the nearest (ties to even), as Free Pascal does.
static inline int64_t pscalCurrencyRawFromReal(long double val) {
    double scaled = (double)val * 10000.0;
    if (!(scaled > -9223372036854775808.0)) return INT64_MIN;
    if (!(scaled < 9223372036854775808.0)) return INT64_MAX;
    return (int64_t)__builtin_llrint(scaled);
}

static inline void pscalValueSetRealBits(Value *dest, long double val) {
    switch (dest->type) {
        case TYPE_CURRENCY: dest->bits = (uint64_t)pscalCurrencyRawFromReal(val); break;
        case TYPE_FLOAT:  dest->bits = pscalTagFloat((float)val); break;
        case TYPE_DOUBLE: dest->bits = pscalBoxDouble((double)val); break;
        // VM 2.0 Phase 4i checkpoint 3c/3d: same release-then-allocate
        // reasoning as TYPE_INT64/TYPE_UINT64 above.
        case TYPE_LONG_DOUBLE: {
            LongDoubleBox *existing = (LongDoubleBox *)pscalUntagPointer(dest->bits);
            if (existing) {
                pscalObjRelease(&existing->header);
            }
            LongDoubleBox *box = pscalLongDoubleBoxCreate(val);
            dest->bits = pscalTagPointer(box);
            break;
        }
        default: break;
    }
}

static inline void pscalValueSetCharBits(Value *dest, int val) {
    if (dest->type == TYPE_WIDECHAR) {
        dest->bits = pscalTagWideChar((uint32_t)val);
    } else {
        dest->bits = pscalTagChar((char)val);
    }
}

// VM 2.0 Phase 4i checkpoint 3b: mirrors any of the 8 heap-pointer union
// members (s_val/array_val/record_val/f_val/enum_val/ptr_val/set_val/
// mstream) into `bits`, via the generic pointer-tag scheme from
// core/obj_header.h. Unlike the scalar setters above, there is no
// per-type encoding to dispatch on -- every heap pointer is boxed
// identically (pscalTagPointer), and the decode-side consistency check
// (pscalValueBitsConsistent) re-derives which union member to compare
// against from dest->type, matching the scalar precedent. `ptr` may be
// NULL (a not-yet-constructed or just-released wrapper, or a detached
// alias) -- pscalTagPointer(NULL) round-trips cleanly. Callers pass the
// exact pointer just stored in the union member, not the Value's type --
// this function trusts its caller the same way pscalValueSetIntBits
// trusts dest->type to already be correct.
static inline void pscalValueSetHeapPtrBits(Value *dest, const void *ptr) {
    dest->bits = pscalTagPointer(ptr);
}

// Resets `bits` to a zero-valued placeholder matching `t` -- called
// whenever a Value's type changes, so `bits` never silently carries a
// stale kind tag left over from whatever type the Value used to be
// (confirmed necessary, not theoretical: makeWideChar builds on makeChar
// and then overwrites .type, which would otherwise leave a CHAR-kind tag
// on a WIDECHAR value). Deferred (non-scalar) types get bits=0, a
// harmless placeholder pscalValueBitsConsistent knows to skip.
static inline void pscalValueResetBitsForType(Value *dest, VarType t) {
    switch (t) {
        case TYPE_VOID:     dest->bits = pscalTagVoid(); break;
        case TYPE_NIL:      dest->bits = pscalTagNil(); break;
        case TYPE_BOOLEAN:  dest->bits = pscalTagBoolean(false); break;
        case TYPE_CHAR:     dest->bits = pscalTagChar(0); break;
        case TYPE_WIDECHAR: dest->bits = pscalTagWideChar(0); break;
        case TYPE_BYTE:     dest->bits = pscalTagByte(0); break;
        case TYPE_WORD:     dest->bits = pscalTagWord(0); break;
        case TYPE_INT8:     dest->bits = pscalTagInt8(0); break;
        case TYPE_UINT8:    dest->bits = pscalTagUInt8(0); break;
        case TYPE_INT16:    dest->bits = pscalTagInt16(0); break;
        case TYPE_UINT16:   dest->bits = pscalTagUInt16(0); break;
        case TYPE_INT32:    dest->bits = pscalTagInt32(0); break;
        case TYPE_UINT32:   dest->bits = pscalTagUInt32(0); break;
        case TYPE_FLOAT:    dest->bits = pscalTagFloat(0.0f); break;
        case TYPE_DOUBLE:   dest->bits = pscalBoxDouble(0.0); break;
        case TYPE_THREAD:   dest->bits = pscalTagInt32(0); break;
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY: dest->bits = 0; break;
        // VM 2.0 Phase 4i checkpoint 3b: heap-pointer types get a real
        // nil-pointer placeholder (not bare 0) the moment a Value is
        // retyped to one of these, matching the scalar precedent of
        // never leaving a stale kind tag around -- and closing off the
        // same "makeX()-then-retype" hazard checkpoint 2 found for
        // TYPE_THREAD: any retype to a heap type now round-trips through
        // pscalValueBitsConsistent even before the real wrapper exists,
        // instead of leaving bits=0 (which pscalTaggedWordKind would
        // misread as an inline PSCAL_TAG_VOID-shaped immediate, not a
        // pointer, once checkpoint 3b's consistency check below stops
        // treating these types as vacuously true).
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
        case TYPE_ARRAY:
        case TYPE_RECORD:
        case TYPE_FILE:
        case TYPE_ENUM:
        case TYPE_POINTER:
        case TYPE_SET:
        case TYPE_MEMORYSTREAM:
        // VM 2.0 Phase 4i checkpoint 3c: same nil-pointer-placeholder
        // treatment as the heap-pointer types above -- a retype to
        // TYPE_LONG_DOUBLE does NOT itself allocate a box (matching every
        // other boxed type's contract: the caller is responsible for
        // releasing old heap-owned content before retyping away, and the
        // box gets allocated by pscalValueSetRealBits once the
        // numeric value is actually set). Deliberately does NOT touch
        // long_double_box here -- leaving that decision to the
        // dedicated setters keeps this function a pure "what should bits
        // look like" query, with zero risk of double-freeing a box a
        // caller already released.
        case TYPE_LONG_DOUBLE:
        // VM 2.0 Phase 4i checkpoint 3d prep: closing the one bits-mirror
        // gap left open since checkpoint 3a boxed these two types
        // structurally without giving them a mirror (3b/3c's audits were
        // deliberately scoped to the 8-heap-type / 3-numeric-type sets and
        // explicitly did not cover these). Same nil-pointer-placeholder
        // treatment as every other boxed type.
        case TYPE_CLOSURE:
        case TYPE_INTERFACE:
        // VM 2.0 Phase 5a checkpoint 5a-i: TYPE_TASK joins the heap-pointer
        // group above -- same nil-pointer-placeholder treatment.
        case TYPE_TASK:
            dest->bits = pscalTagPointer(NULL); break;
        default:            dest->bits = 0; break;
    }
}

// VM 2.0 Phase 4i checkpoint 3d: VAL_INT/VAL_UINT/VAL_REAL32/64/LD decode
// straight from `bits`+`type` now that i_val/u_val/real are gone. Mirrors
// pscalValueBitsConsistent's old per-type dispatch (which no longer has
// anything to cross-check against and is deleted this checkpoint) --
// same switch shape, now the ONLY source of truth instead of a verifier.
// Deliberately permissive on type mismatch (returns 0/0.0) rather than
// asserting: VAL_INT/UINT/REAL* are documented as "exact, no coercion"
// accessors callers are expected to only use when they already know the
// type matches (AS_INTEGER/AS_REAL in utils.h are the coercing versions).
static inline long long pscalValueDecodeInt(Value v) {
    switch (v.type) {
        case TYPE_BOOLEAN:  return pscalUntagBoolean(v.bits) ? 1 : 0;
        case TYPE_CHAR:     return (long long)(unsigned char)pscalUntagChar(v.bits);
        case TYPE_WIDECHAR: return (long long)pscalUntagWideChar(v.bits);
        case TYPE_BYTE:     return pscalUntagByte(v.bits);
        case TYPE_WORD:     return pscalUntagWord(v.bits);
        case TYPE_INT8:     return pscalUntagInt8(v.bits);
        case TYPE_UINT8:    return pscalUntagUInt8(v.bits);
        case TYPE_INT16:    return pscalUntagInt16(v.bits);
        case TYPE_UINT16:   return pscalUntagUInt16(v.bits);
        case TYPE_INT32:    return pscalUntagInt32(v.bits);
        case TYPE_UINT32:   return (long long)pscalUntagUInt32(v.bits);
        case TYPE_THREAD:   return pscalUntagInt32(v.bits);
        case TYPE_INT64:
        case TYPE_UINT64:   return (long long)v.bits;
        case TYPE_CURRENCY: return (long long)((int64_t)v.bits / 10000);
        default: return 0;
    }
}

static inline unsigned long long pscalValueDecodeUInt(Value v) {
    switch (v.type) {
        case TYPE_BOOLEAN:  return pscalUntagBoolean(v.bits) ? 1u : 0u;
        case TYPE_CHAR:     return (unsigned long long)(unsigned char)pscalUntagChar(v.bits);
        case TYPE_WIDECHAR: return (unsigned long long)pscalUntagWideChar(v.bits);
        case TYPE_BYTE:     return pscalUntagByte(v.bits);
        case TYPE_WORD:     return pscalUntagWord(v.bits);
        case TYPE_INT8:     return (unsigned long long)(long long)pscalUntagInt8(v.bits);
        case TYPE_UINT8:    return pscalUntagUInt8(v.bits);
        case TYPE_INT16:    return (unsigned long long)(long long)pscalUntagInt16(v.bits);
        case TYPE_UINT16:   return pscalUntagUInt16(v.bits);
        case TYPE_INT32:    return (unsigned long long)(long long)pscalUntagInt32(v.bits);
        case TYPE_UINT32:   return pscalUntagUInt32(v.bits);
        case TYPE_THREAD:   return (unsigned long long)(long long)pscalUntagInt32(v.bits);
        case TYPE_INT64:
        case TYPE_UINT64:   return (unsigned long long)v.bits;
        default: return 0;
    }
}

static inline float pscalValueDecodeReal32(Value v) {
    switch (v.type) {
        case TYPE_FLOAT:  return pscalUntagFloat(v.bits);
        case TYPE_DOUBLE: return (float)pscalUnboxDouble(v.bits);
        case TYPE_LONG_DOUBLE:
            return (float)((LongDoubleBox *)pscalUntagPointer(v.bits))->value;
        case TYPE_CURRENCY: return (float)((double)(int64_t)v.bits / 10000.0);
        default: return 0.0f;
    }
}

static inline double pscalValueDecodeReal64(Value v) {
    switch (v.type) {
        case TYPE_FLOAT:  return (double)pscalUntagFloat(v.bits);
        case TYPE_DOUBLE: return pscalUnboxDouble(v.bits);
        case TYPE_LONG_DOUBLE:
            return (double)((LongDoubleBox *)pscalUntagPointer(v.bits))->value;
        case TYPE_CURRENCY: return (double)(int64_t)v.bits / 10000.0;
        default: return 0.0;
    }
}

static inline long double pscalValueDecodeRealLD(Value v) {
    switch (v.type) {
        case TYPE_FLOAT:  return (long double)pscalUntagFloat(v.bits);
        case TYPE_DOUBLE: return (long double)pscalUnboxDouble(v.bits);
        case TYPE_LONG_DOUBLE:
            return ((LongDoubleBox *)pscalUntagPointer(v.bits))->value;
        case TYPE_CURRENCY: return (long double)(int64_t)v.bits / 10000.0L;
        default: return 0.0L;
    }
}

/* Helpers to initialise numeric fields consistently.
 *
 * Each macro captures `val` into a block-scoped local exactly ONCE before
 * using it more than once in the expansion (i_val+u_val+bits for
 * SET_INT_VALUE; c_val+bits for SET_CHAR_VALUE). This is not just style --
 * `val` is substituted literally at every occurrence in a macro expansion,
 * so a caller passing a SELF-REFERENTIAL expression that reads back
 * through `dest` (e.g. `SET_INT_VALUE(&v, -VAL_INT(v))`) would otherwise
 * re-evaluate against an already-mutated field partway through the
 * expansion (the first substitution's write already changed `dest`,
 * so the second/third substitution's read sees the NEW value, not the
 * original) -- confirmed as a real, live bug (VM 2.0 Phase 4i checkpoint
 * 2's bits-consistency verification caught it: a compile-time unary-minus
 * evaluator's `SET_INT_VALUE(&v, -VAL_INT(v))`-shaped call silently
 * corrupted u_val/bits because i_val had already flipped sign by the time
 * the later substitutions ran). SET_REAL_VALUE already derives d_val/
 * f32_val/bits from the just-written r_val field rather than re-reading
 * `val`, so it doesn't need this treatment. */
// VM 2.0 Phase 4i checkpoint 3d: `bits` is the SOLE storage now -- no more
// i_val/u_val/real/c_val fields to keep in sync alongside it, so these
// reduce to a single call into the matching pscalValueSetXBits dispatch
// function. The double-evaluation hazard checkpoint 2 found (and fixed
// with a block-scoped temp capture) is structurally gone: `val` is
// evaluated exactly once, as a normal function-call argument, not
// substituted textually into multiple field-write expressions the way a
// macro body used to. The temp capture is kept anyway for SET_INT_VALUE
// (cheap, and pins the exact evaluation-count contract in one place
// rather than relying on "trust the callee").
#define SET_INT_VALUE(dest, val) \
    do { long long _pscal_set_int_tmp = (long long)(val); \
         pscalValueSetIntBits((dest), _pscal_set_int_tmp); } while(0)
// A TYPE_DOUBLE or TYPE_FLOAT target converts `val` straight to its type:
// widening to long double and back is exact but, where long double is
// software binary128 (Linux/aarch64), costs two emulated conversions per store.
#define SET_REAL_VALUE(dest, val) \
    do { Value *_pscal_srv_dest = (dest); \
         if (PSCAL_VALUE_FIELD(*_pscal_srv_dest, type) == TYPE_DOUBLE) { \
             _pscal_srv_dest->bits = pscalBoxDouble((double)(val)); \
         } else if (PSCAL_VALUE_FIELD(*_pscal_srv_dest, type) == TYPE_FLOAT) { \
             _pscal_srv_dest->bits = pscalTagFloat((float)(val)); \
         } else { \
             pscalValueSetRealBits(_pscal_srv_dest, (long double)(val)); \
         } } while(0)
#define SET_CHAR_VALUE(dest, val) \
    do { pscalValueSetCharBits((dest), (val)); } while(0)
// Retypes `dest` and resets `bits` to the new type's zero placeholder. A
// no-op when `dest` already has type `t`: resetting then would drop a live
// heap wrapper (StringObj, PointerObj, ...) without releasing it, leaking it
// and losing what it carries -- e.g. new(p) on a pointer variable lost the
// PointerObj's base_type_node, so a second new(p) allocated an integer.
#define SET_VALUE_TYPE(dest, t) \
    do { Value *_pscal_svt_dest = (dest); VarType _pscal_svt_t = (t); \
         if (PSCAL_VALUE_FIELD(*_pscal_svt_dest, type) != _pscal_svt_t) { \
             PSCAL_VALUE_FIELD(*_pscal_svt_dest, type) = _pscal_svt_t; \
             pscalValueResetBitsForType(_pscal_svt_dest, _pscal_svt_t); \
         } } while(0)

/*
 * Value tag and payload accessors (VM 2.0 Phase 0 accessor sweep; see
 * Docs/pscal_vm2_plan.md section 4).  Each macro is an exact alias for the
 * underlying field today; Phase 4 re-representation redefines these instead
 * of rewriting call sites.  Where available, C11 _Generic pins the receiver
 * to Value so that accidentally applying a macro to a Symbol/AST/Token
 * (which also carry a `type` member) is a compile error, not a silent
 * semantic change.
 *
 * Reads and pointer-payload writes go through these accessors; writes to
 * immediate payloads (integers, reals, chars, the type tag) go through the
 * SET_*_VALUE helpers above so that Phase 4 can re-encode on store.
 * The representation layer itself (Value constructors, freeValue,
 * makeCopyOfValue, the bytecode-cache serializer) intentionally keeps raw
 * field access.
 */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && !defined(__cplusplus)
#define PSCAL_VALUE_FIELD(v, f) (_Generic((v), Value: (v), const Value: (v)).f)
#else
#define PSCAL_VALUE_FIELD(v, f) ((v).f)
#endif

#define VALUE_TYPE(v)    PSCAL_VALUE_FIELD(v, type)

// VM 2.0 Phase 4i checkpoint 3d: the physical collapse. `Value` no longer
// has a dedicated struct field per heap type -- every heap-pointer type's
// wrapper lives ONLY behind the tagged tagged-word `bits`, decoded via
// pscalUntagPointer. PSCAL_VALUE_PTR is the one new primitive every
// pointer-payload accessor macro below is built on: it replaces what used
// to be `PSCAL_VALUE_FIELD(v, some_union_member)` (a dedicated struct
// field read) with a decode-from-bits expression of the same pointer
// type. Since C allows `(*(T*)ptr).field` as a valid lvalue, every
// existing `MACRO(v) = X` / `MACRO(v).field = X` call site throughout the
// tree keeps compiling and working completely unchanged -- only the
// macro DEFINITIONS below change, not their thousands of call sites.
#define PSCAL_VALUE_PTR(v, T) ((T *)pscalUntagPointer(PSCAL_VALUE_FIELD(v, bits)))

/* Exact immediate-payload accessors (no coercion; contrast AS_INTEGER /
 * AS_REAL in core/utils.h which coerce across the numeric families).
 * VM 2.0 Phase 4i checkpoint 3d: these were plain field-access macros
 * (i_val/u_val/real.*) through checkpoint 3c; now that those fields are
 * gone, they decode from `bits`+`type` via the functions below. This
 * makes them READ-ONLY (a function call is not an lvalue) -- the
 * existing "writes to immediate payloads go through SET_*_VALUE" contract
 * (this file's own doc comment above) was already the intended usage;
 * the two known violations (assignRealToIntChecked's TYPE_UINT64 branch)
 * were fixed to call SET_INT_VALUE/pscalValueSetIntBits directly instead. */
#define VAL_INT(v)       pscalValueDecodeInt(v)
#define VAL_UINT(v)      pscalValueDecodeUInt(v)
#define VAL_REAL32(v)    pscalValueDecodeReal32(v)
#define VAL_REAL64(v)    pscalValueDecodeReal64(v)
#define VAL_REAL_LD(v)   pscalValueDecodeRealLD(v)

/* Heap/pointer payload accessors (lvalue-capable). */
// VM 2.0 Phase 4d: record_val is now a RecordObj*; AS_RECORD dereferences
// to its fields so existing `AS_RECORD(v)` reads keep returning a
// FieldValue* unchanged. No known assignment-through-AS_RECORD call sites
// exist (verified), but the expansion is still a valid lvalue if one ever
// shows up, since `.fields` is a plain reassignable pointer field.
#define AS_RECORD(v)     (PSCAL_VALUE_PTR(v, RecordObj)->fields)
// VM 2.0 Phase 4e/4f: array_val is now an ArrayObj*; AS_ARRAY/AS_ARRAY_RAW
// dereference to its element/raw-byte buffer so existing
// `AS_ARRAY(v) = X` / `AS_ARRAY_RAW(v) = X` whole-buffer-reassignment call
// sites (~20 of them, the same idiom found in 4c for strings) keep working
// unchanged, given the wrapper already exists (see pscalArrayEnsureObj for
// the sites where it doesn't yet).
#define AS_ARRAY(v)      (PSCAL_VALUE_PTR(v, ArrayObj)->elements)
// VM 2.0 Phase 4g: f_val is now a FileObj* (was a plain FILE*); AS_FILE
// dereferences it so existing `AS_FILE(v)` reads/writes (a FILE*) keep
// working unchanged, given the wrapper already exists (see
// pscalFileEnsureObj for the one site where it doesn't yet).
#define AS_FILE(v)       (PSCAL_VALUE_PTR(v, FileObj)->f)
// VM 2.0 Phase 4i checkpoint 3d: AS_MSTREAM used to return the raw union
// member itself (not a field inside a wrapper), so it was the one
// accessor macro that could be assigned a NEW pointer directly
// (`AS_MSTREAM(v) = X`) -- checkpoint 3b found and fixed the two real
// sites doing this. `PSCAL_VALUE_PTR(v, MStream)` is a cast expression,
// not an lvalue, so that assignment shape no longer compiles; both sites
// were rewritten to call `pscalValueSetHeapPtrBits(&v, X)` directly,
// which is the actual mechanism that changes `bits` anyway.
#define AS_MSTREAM(v)    PSCAL_VALUE_PTR(v, MStream)
// VM 2.0 Phase 5a checkpoint 5a-i: returns the TaskObj* directly, same
// pointer-not-lvalue shape as AS_MSTREAM (a Task's fields are set once at
// construction via makeTask(), never reassigned in place afterward).
#define AS_TASK(v)       PSCAL_VALUE_PTR(v, TaskObj)
// VM 2.0 Phase 5b checkpoint 5b-i: returns the ChannelObj* directly, same
// pointer-not-lvalue shape as AS_TASK/AS_MSTREAM.
#define AS_CHANNEL(v)    PSCAL_VALUE_PTR(v, ChannelObj)
// VM 2.0 Phase 4g: ptr_val is now a PointerObj* (was a plain struct
// ValueStruct*); AS_POINTER dereferences it so existing `AS_POINTER(v)`
// reads/writes (an address) keep working unchanged, given the wrapper
// already exists (see pscalPointerEnsureObj for chicken-egg sites).
#define AS_POINTER(v)    (*pscalPointerAddressSlot(PSCAL_VALUE_PTR(v, PointerObj)))
// VM 2.0 Phase 4g: enum_val is now an EnumObj* (was an embedded struct);
// AS_ENUM dereferences it so existing `AS_ENUM(v).enum_name`/`.ordinal`
// call sites keep working with `.` unchanged (EnumObj's field names match
// the old embedded struct's on purpose, same trick as AS_SET/SetObj).
#define AS_ENUM(v)       (*PSCAL_VALUE_PTR(v, EnumObj))
#define AS_CLOSURE(v)    (*PSCAL_VALUE_PTR(v, ClosureObj))
#define AS_INTERFACE(v)  (*PSCAL_VALUE_PTR(v, InterfaceObj))
// VM 2.0 Phase 4c: set_val is now a SetObj* (was an embedded struct); AS_SET
// dereferences it so existing `AS_SET(v).set_size`/`.set_values` call sites
// keep working with `.` unchanged (SetObj's field names match the old
// embedded struct's on purpose -- see core/types.h's SetObj comment).
#define AS_SET(v)        (*PSCAL_VALUE_PTR(v, SetObj))
#define SET_CAPACITY(v)  (PSCAL_VALUE_PTR(v, SetObj)->capacity)
#define AS_ARRAY_RAW(v)  (PSCAL_VALUE_PTR(v, ArrayObj)->raw)

/* Array/string/file/pointer metadata accessors. VM 2.0 Phase 4e/4f moves
 * the array ones into ArrayObj; string ones already moved into StringObj
 * in 4c. All of these require v.array_val/.s_val to already be a valid
 * wrapper -- see pscalArrayEnsureObj/pscalStringEnsureObj for where that
 * isn't guaranteed yet by construction order alone. */
#define ARRAY_LOWER_BOUND(v)       (PSCAL_VALUE_PTR(v, ArrayObj)->lower_bound)
#define ARRAY_UPPER_BOUND(v)       (PSCAL_VALUE_PTR(v, ArrayObj)->upper_bound)
#define ARRAY_LOWER_BOUNDS(v)      (PSCAL_VALUE_PTR(v, ArrayObj)->lower_bounds)
#define ARRAY_UPPER_BOUNDS(v)      (PSCAL_VALUE_PTR(v, ArrayObj)->upper_bounds)
#define ARRAY_DIMENSIONS(v)        (PSCAL_VALUE_PTR(v, ArrayObj)->dimensions)
#define ARRAY_ELEMENT_TYPE(v)      (PSCAL_VALUE_PTR(v, ArrayObj)->element_type)
#define ARRAY_ELEMENT_TYPE_DEF(v)  (PSCAL_VALUE_PTR(v, ArrayObj)->element_type_def)
#define ARRAY_IS_PACKED(v)         (PSCAL_VALUE_PTR(v, ArrayObj)->is_packed)
#define ARRAY_IS_DYNAMIC(v)        (PSCAL_VALUE_PTR(v, ArrayObj)->is_dynamic)
// VM 2.0 Phase 4g: element_type/element_type_def moved inside FileObj
// (folded in during file boxing, closing the loose end 4e/4f's postmortem
// flagged -- see FileObj's comment). Requires v.f_val to already be a
// valid FileObj*.
#define FILE_ELEMENT_TYPE(v)      (PSCAL_VALUE_PTR(v, FileObj)->element_type)
#define FILE_ELEMENT_TYPE_DEF(v)  (PSCAL_VALUE_PTR(v, FileObj)->element_type_def)
// ARRAY_REFCOUNT is intentionally removed (VM 2.0 Phase 4e/4f): the old
// uint32_t* scheme is gone. Every former call site now uses
// pscalObjRetain/pscalObjRelease on &v.array_val->header instead, inside
// the SAME mutex-protected critical sections as before -- see
// core/types.h's ArrayObj comment for why the mutex itself isn't retired
// yet (that's Stage B/4j's job, once Value itself is a single atomic word).
// VM 2.0 Phase 4c: max_length now lives inside StringObj, not directly on
// Value (the old Value.max_length field is dead weight until Phase 4i's
// struct shrink deletes it -- nothing should read it directly anymore).
// Requires v.s_val to already be a valid StringObj*; see AS_STRING's
// comment (core/utils.h) and pscalStringEnsureObj for why/when that holds.
#define STRING_MAX_LENGTH(v)       (PSCAL_VALUE_PTR(v, StringObj)->max_length)
// VM 2.0 Phase 4i: moved inside PointerObj (see that struct's comment for
// the full history -- 4g left this unboxed reasoning from an
// over-broad "type-agnostic" audit finding; 4i's follow-up audit found
// TYPE_RECORD was a red herring and TYPE_ENUM gets its own dedicated
// ENUM_TYPE_DEF macro/field instead). Valid ONLY when VALUE_TYPE(v) ==
// TYPE_POINTER, exactly like every other PSCAL_VALUE_PTR-based
// accessor -- callers that used to call this on a value of unknown type
// (the "generic assignment-preservation" call sites) now check
// VALUE_TYPE first. Requires v.ptr_val to already be a valid PointerObj*
// (always true once a Value is TYPE_POINTER, matching every other boxed
// type's "wrapper always present" invariant).
#define PTR_BASE_TYPE_NODE(v)      (PSCAL_VALUE_PTR(v, PointerObj)->base_type_node)
// VM 2.0 Phase 4i: the enum-specific counterpart to PTR_BASE_TYPE_NODE --
// see EnumObj's comment for why this is a separate field/macro rather
// than sharing PointerObj's. Valid ONLY when VALUE_TYPE(v) == TYPE_ENUM.
// Requires v.enum_val to already be a valid EnumObj*.
#define ENUM_TYPE_DEF(v)           (PSCAL_VALUE_PTR(v, EnumObj)->enum_type_def)
// VM 2.0 Phase 4g: filename/record_size/record_size_explicit moved inside
// FileObj; the old top-level Value fields are dead weight until Phase
// 4i's struct shrink deletes them. Requires v.f_val to already be a valid
// FileObj*.
#define FILE_FILENAME(v)           (PSCAL_VALUE_PTR(v, FileObj)->filename)
#define FILE_RECORD_SIZE(v)        (PSCAL_VALUE_PTR(v, FileObj)->record_size)
#define FILE_RECORD_SIZE_EXPLICIT(v) (PSCAL_VALUE_PTR(v, FileObj)->record_size_explicit)
// VM 2.0 Phase 4g: enum_meta moved inside EnumObj; the old top-level
// Value.enum_meta field is dead weight until Phase 4i's struct shrink
// deletes it -- nothing should read it directly anymore. Requires
// v.enum_val to already be a valid EnumObj* (always true once a Value is
// TYPE_ENUM, matching StringObj/SetObj/RecordObj precedent).
#define ENUM_META(v)               (PSCAL_VALUE_PTR(v, EnumObj)->enum_meta)

typedef struct FieldValue {
    const char *name; // interned (pscalInternName) or NULL; never freed
    struct ValueStruct value;
    struct ValueStruct *storage;
    struct AST *type_def;
    VarType declared_type;
    int slot_index;
    bool owns_storage;
    bool variant_shared; // a variant arm: its storage is shared with other fields
    // Pascal variant parts, for Free Pascal's SizeOf: the variant part
    // (case ... of) the field is in, numbered within its record from 1, and
    // its arm there from 1; 0 and 0 for a field of the fixed part.
    uint16_t variant_section;
    uint16_t variant_arm;
    // 1 + the field's index in its record's field_block when it takes part
    // in the record's variant byte overlay (RecordOverlay in utils.h), else 0.
    uint16_t overlay_index;
    struct FieldValue *next;
} FieldValue;

// VM 2.0 Phase 4d (Docs/pscal_vm2_plan.md §5.10.4/§5.10.3), reshaped for
// allocation cost after the 2026-10-20 VM audit: a record's fields live in
// ONE allocation with the header, `field_count` FieldValues in `field_block`,
// each `next`-linked to the one after it so every `for (f = AS_RECORD(v); f;
// f = f->next)` walk still works. A copy is one allocation plus the field
// values' own copies; a field's name is an interned string
// (pscalInternName), shared, never freed. A field's storage stays where it
// is for the record's whole life, so field addresses (GET_FIELD_ADDRESS,
// VAR parameters) remain valid exactly as long as before. `fields` is
// `field_block` (NULL for an empty record). Builders that assemble a
// FieldValue list node by node hand it to pscalRecordObjCreate, which moves
// it into a block; nothing may relink, append to or free single fields of a
// record afterwards. Record construction always goes through
// makeRecord/makeValueForType/makeCopyOfValue (no `AS_RECORD(v) = X` and no
// SET_VALUE_TYPE(v, TYPE_RECORD) construction sites exist).
typedef struct RecordObj {
    ObjHeader header; // header.type is always TYPE_RECORD
    FieldValue *fields;
    uint32_t field_count;
    // A Pascal record's largest field alignment, for SizeOf: 0 for Free
    // Pascal's natural alignment, 1 for a packed record, N under
    // {$packrecords N} or {$A N}, PSCAL_PACK_BITS for a bitpacked record.
    uint8_t pack_align;
    // A Pascal record with a variant part: a RecordOverlay (utils.h) follows
    // field_block in the same allocation.
    uint8_t has_overlay;
    // References from pointers to its variant fields (PointerObj.
    // overlay_record): they keep it alive without sharing its value, so
    // copy-on-write discounts them.
    _Atomic uint16_t pins;
    FieldValue field_block[];
} RecordObj;

typedef enum {
    TOKEN_PROGRAM, TOKEN_VAR, TOKEN_BEGIN, TOKEN_END, TOKEN_IF, TOKEN_THEN,
    TOKEN_ELSE, TOKEN_WHILE, TOKEN_DO, TOKEN_FOR, TOKEN_TO, TOKEN_DOWNTO,
    TOKEN_REPEAT, TOKEN_UNTIL, TOKEN_PROCEDURE, TOKEN_FUNCTION, TOKEN_CONST,
    TOKEN_TYPE, TOKEN_WRITE, TOKEN_WRITELN, TOKEN_READ, TOKEN_READLN,
    TOKEN_INT_DIV, TOKEN_MOD, TOKEN_RECORD, TOKEN_IDENTIFIER, TOKEN_INTEGER_CONST,
    TOKEN_REAL_CONST, TOKEN_STRING_CONST, TOKEN_SEMICOLON, TOKEN_GREATER,
    TOKEN_GREATER_EQUAL, TOKEN_EQUAL, TOKEN_NOT_EQUAL, TOKEN_LESS_EQUAL,
    TOKEN_LESS, TOKEN_COLON, TOKEN_QUESTION, TOKEN_COMMA, TOKEN_PERIOD, TOKEN_ASSIGN,
    TOKEN_PLUS_EQUAL, TOKEN_MINUS_EQUAL, TOKEN_MUL_EQUAL, TOKEN_SLASH_EQUAL, TOKEN_PERCENT_EQUAL,
    TOKEN_PLUS, TOKEN_MINUS, TOKEN_MUL, TOKEN_SLASH, TOKEN_LPAREN, TOKEN_RPAREN,
    TOKEN_LBRACKET, TOKEN_RBRACKET, TOKEN_DOTDOT, TOKEN_ARRAY, TOKEN_AS, TOKEN_OF,
    TOKEN_AND, TOKEN_OR, TOKEN_TRUE, TOKEN_FALSE, TOKEN_NOT, TOKEN_CASE,
    TOKEN_USES, TOKEN_EOF, TOKEN_HEX_CONST, TOKEN_UNKNOWN, TOKEN_UNIT,
    TOKEN_INTERFACE, TOKEN_IMPLEMENTATION, TOKEN_INITIALIZATION, TOKEN_ENUM,
    TOKEN_IN, TOKEN_IS, TOKEN_XOR, TOKEN_BREAK, TOKEN_CONTINUE, TOKEN_RETURN, TOKEN_OUT, TOKEN_SHL, TOKEN_SHR,
    TOKEN_SET, TOKEN_POINTER, TOKEN_CARET, TOKEN_NIL, TOKEN_INLINE, TOKEN_FORWARD, TOKEN_SPAWN, TOKEN_JOIN,
    TOKEN_TRY, TOKEN_EXCEPT, TOKEN_FINALLY, TOKEN_ON, TOKEN_RAISE, TOKEN_WITH, TOKEN_AT, TOKEN_LABEL, TOKEN_GOTO
} TokenType;

typedef struct {
    TokenType type;
    char *value;
    size_t length;
    int line;
    int column;
    bool is_char_code;
    uint32_t char_code_value;
    /* An identifier's spelling in the source when it differs from `value`
     * (which a case-insensitive lexer lowercases): interned, never owned or
     * freed, NULL otherwise. Only output uses it, for an enumeration value's
     * name; lookups go by `value`. */
    const char *display;
} Token;

/* =======================
   AST DEFINITIONS & HELPERS
   ======================= */
typedef enum {
    AST_NOOP,
    AST_PROGRAM,
    AST_BLOCK,
    AST_CONST_DECL,
    AST_TYPE_DECL,
    AST_VAR_DECL,
    AST_ASSIGN,
    AST_BINARY_OP,
    AST_UNARY_OP,
    AST_TERNARY,
    AST_NUMBER,
    AST_STRING,
    AST_VARIABLE,
    AST_COMPOUND,
    AST_IF,
    AST_WHILE,
    AST_REPEAT,
    AST_FOR_TO,
    AST_FOR_DOWNTO,
    AST_WRITELN,
    AST_WRITE,
    AST_READLN,
    AST_READ,
    AST_RETURN,
    AST_EXPR_STMT,
    AST_PROCEDURE_DECL,
    AST_PROCEDURE_CALL,
    AST_FUNCTION_DECL,
    AST_CASE,
    AST_CASE_BRANCH,
    AST_RECORD_TYPE,
    AST_RECORD_LITERAL,
    AST_FIELD_ACCESS,
    AST_ARRAY_TYPE,
    AST_ARRAY_ACCESS,
    AST_BOOLEAN,
    AST_FORMATTED_EXPR,
    AST_TYPE_REFERENCE,
    AST_TYPE_IDENTIFIER, // Added: Represents a simple type identifier like "integer" or "MyCustomType"
    AST_TYPE_ASSERT,
    AST_SUBRANGE,
    AST_USES_CLAUSE,
    AST_IMPORT,
    AST_UNIT,
    AST_MODULE,
    AST_INTERFACE,
    AST_IMPLEMENTATION,
    AST_INITIALIZATION,
    AST_LIST,
    AST_ENUM_TYPE,
    AST_ENUM_VALUE,
    AST_SET,
    AST_ARRAY_LITERAL,
    AST_BREAK,
    AST_CONTINUE,
    AST_THREAD_SPAWN,
    AST_THREAD_JOIN,
    AST_POINTER_TYPE,
    AST_PROC_PTR_TYPE,
    AST_DEREFERENCE,
    AST_ADDR_OF,
    AST_NIL,
    AST_NEW,
    AST_MATCH,
    AST_MATCH_BRANCH,
    AST_PATTERN_BINDING,
    AST_TRY,
    AST_CATCH,
    AST_FINALLY,
    AST_THROW,
    AST_WITH,
    AST_LABEL_DECL,
    AST_LABEL,
    AST_GOTO,
    AST_FOR_IN   /* Pascal `for x in c do`: child 0 the variable, left the collection, extra the body; the front end lowers it */,
    AST_SEQUENCE /* C's comma: the children are statements, and left is the value afterwards */
} ASTNodeType;

// Define the function pointer type for built-in handlers
typedef Value (*BuiltinHandler)(AST *node);

// Structure to map built-in names to handlers
typedef struct {
    const char *name;       // Lowercase name of the built-in
    BuiltinHandler handler; // Pointer to the C function implementation
} BuiltinMapping;

const char *varTypeToString(VarType type);
const char *tokenTypeToString(TokenType type);
const char *astTypeToString(ASTNodeType type);

// Function prototypes
void setTypeValue(Value *val, VarType type);
VarType inferBinaryOpType(VarType left, VarType right);

#endif // TYPES_H
