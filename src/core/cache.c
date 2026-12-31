/* The bytecode-cache serializer reads and writes a Value's words as they are, so this file is part of the Value
 * representation layer. */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* dl_iterate_phdr */
#endif
#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/loader.h>
#elif defined(__linux__)
#include <elf.h>
#include <link.h>
#endif

#include "core/cache.h"
#include "compiler/bytecode_verify.h"
#include "compiler/bytecode_link.h"
#include "core/utils.h" // for Value constructors
#include "core/globals.h"
#include "core/version.h"
#include "symbol/symbol.h"
#include "core/compiled_function.h"
#include "vm/string_sentinels.h"
#include "common/frontend_kind.h"
#include "ast/ast.h"
#include "compiler/compiler.h" /* evaluateCompileTimeValue */
#include "lexer/lexer.h"       /* the layout state SizeOf reads at run time */
#if defined(PSCAL_TARGET_IOS)
#include "runtime/vproc/vproc.h"
#endif
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <dirent.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include "common/path_virtualization.h"

#define CACHE_ROOT ".pscal"
#define CACHE_DIR "bc_cache"

/* VM 2.0 Phase 1b: PSB3 container (Docs/pscal_vm2_plan.md §5.2). Hard cutover
 * from PSB2: the old reader/writer are deleted, not kept as a fallback. Old
 * cache entries simply miss the magic check and recompile (the cache's
 * normal cold path); explicit .bc files written by a pre-PSB3 build are not
 * loadable (source is always available; that is the whole point of §2's
 * "recompilation is the compatibility mechanism"). */
#define PSB3_MAGIC 0x50534233u /* 'PSB3' */
/* format_ver 2 (VM 2.0 Phase 2a, plan §5.6): the CODE section body gained a
 * cache_count field (writeCodeSection/readCodeSection below) -- the first
 * change to any section's on-disk *shape* since PSB3 was introduced at
 * format_ver 1 (every phase since has only changed what the opaque CODE
 * bytes mean, never how a section frames itself). This is exactly the axis
 * format_ver exists for (Chapter 2: "independent of the VM semantic version
 * ... can move without a VM version bump"): psb3ParseHeader() already
 * hard-rejects any format_ver mismatch before touching a single section
 * body, so bumping this is what makes a pre-Phase-2a .bc/cache entry
 * "invalidated by the normal cache freshness check, not silently misparsed"
 * -- reading its CODE section under the new layout would otherwise
 * misinterpret the first code byte(s) as a bogus cache_count.
 *
 * format_ver 3 (VM 2.0 Phase 2b, plan §5.7): no section shape changed this
 * time -- global_slot_count/global_slots are computed by the load-time link
 * step (compiler/bytecode_link.c), never serialized. Bumped anyway, as a
 * deliberate extension of the format_ver 2 precedent above to a case it
 * didn't anticipate: GET_GLOBAL/SET_GLOBAL/DEFINE_GLOBAL[16]/
 * GET_GLOBAL_ADDRESS[16] (0x20-0x27) are RETIRED opcodes as of this phase,
 * but their opcodes.def entries (and hence pscalOpcodeInfo()/
 * pscalDecodeInstructionLength()) are deliberately kept intact for legacy
 * disassembly -- which means a stale Phase-2a-vintage cache entry
 * containing them is *structurally* indistinguishable from valid bytecode:
 * it has a well-formed cache_count, its GET_GLOBAL 'kc' operands validate
 * cleanly against it, and psb3ReadChunk()/pscalVerifyBytecodeChunk() both
 * accept it without complaint. It would only fail at the vm.c dispatch
 * switch, at runtime, with a confusing "unknown opcode" error instead of
 * the intended "stale cache, recompiling" experience. Bumping format_ver
 * routes this through the normal cache-miss path instead, exactly as it
 * did for format_ver 2 -- the mechanism generalizes to "any change that
 * makes old CODE bytes mean something different or nothing at all",
 * shape changes being only the first instance of that, not the only one.
 *
 * format_ver 4: CONS gained pointer kind 4, a nil pointer with its base type
 * (writePointerValue). Format 3 wrote every nil pointer as kind 3, which
 * reads back as OPAQUE_POINTER_SENTINEL, and field access through an Aether
 * array-of-records element built from one crashed. The reader's element
 * count for a dimensionless array was fixed at the same time, which would
 * otherwise let format-3 files that used to fail cleanly load and crash.
 * Bumped so format-3 files are rejected, not misread. */
/* format_ver 5: the header's `flags` word, reserved and always 0 until now,
 * gained a frontend field in its low byte (PSB3_FLAG_FRONTEND_MASK below) --
 * which FrontendKind's conventions the chunk was compiled under. Nothing
 * outside the header moved, so a format-4 file is not *misread* by this
 * build (its zero flags decode to FRONTEND_KIND_UNKNOWN, which behaves
 * exactly like Pascal). The bump is for the other direction: a format-4
 * reader ignores `flags` entirely, so handing it a format-5 Aether chunk
 * would run 0-based-string bytecode under 1-based string semantics and fail
 * at the first `s[i]` -- silently wrong execution, which is precisely what
 * format_ver rejection exists to prevent. Same reasoning as the format_ver 3
 * bump above: "any change that makes old CODE bytes mean something
 * different", here by changing the conventions they are executed under
 * rather than the bytes themselves. */
/* format_ver 6: CreateThread compiles to [addr, arg, 1] instead of
 * [addr, arg], and the VM dropped its reader for the old layout, which it
 * could not tell from a spawn's [addr, ..., argc] when arg was an integer.
 * A format-5 chunk would hand an integer argument to the spawn path as its
 * argument count. */
/* format_ver 7: each PROC entry ends with its routine's parameter nodes (the
 * children of its type_def: node type, var_type, names, by-ref), which the CALL
 * handlers coerce arguments by. Only a parse put them there before, so a chunk
 * run with nothing parsed in front of it -- pscalvm, a bundled executable --
 * passed ShowReal(2) an Integer and printed "2" for "2.0", and an Aether
 * digitSum(n / 10) kept a Double in an Int parameter. A flags byte before
 * them marks a virtual method, and each parameter carries its type by name: a
 * record's layout gives it a vtable slot when one of its methods is virtual
 * (utils.c recordTypeNeedsVTableSlot), and without that an Aether class's
 * fields were read one slot off.
 * Also in 7: an optional GVAR section (below). */
/* format_ver 8: each serialized token carries a second string, an
 * identifier's source spelling (Token.display), so an enumeration value
 * prints as declared. A format-7 reader would take it for the next field. */
/* format_ver 9: an object of Rea has one slot for its methods' table and not two
 * (its class declares the field, and a hidden one stood before it), so a field's
 * number in a format-8 file means the field before it to this VM, and the other way
 * round. INIT_FIELD_ARRAY16 and WIDE_LOCAL are new in 9 as well, and a captured
 * local's isLocal byte has the high bits of its slot above bit 0.
 * Also in 9: a routine declared inside others names all of them, and not only the
 * one it is in, which the reader took for the first routine of that name. */
#define PSB3_FORMAT_VERSION 9u

unsigned pscalBytecodeFileFormat(void) {
    return PSB3_FORMAT_VERSION;
}

/* Header `flags` layout. Bits 11..31 are still reserved and written 0.
 *
 * The frontend kind lives in the fixed header rather than in a section for
 * two reasons: it has to be readable before any section body is parsed (the
 * value decides how the chunk *executes*, not how it decodes, but a reader
 * that rejects the file should be able to name the frontend in the error),
 * and -- decisively -- META is cache-only, absent from the explicit .bc
 * files `saveBytecodeToFile()` writes, which are exactly the files
 * `pscalvm prog.bc` is handed. A META field would have left distributable
 * bytecode with no frontend at all. */
#define PSB3_FLAG_FRONTEND_MASK 0x000000FFu
/* Bits 8..10 (format 7): the Pascal layout switches SizeOf reads at run time,
 * as the compile left them -- {$mode delphi}/{$packset 1} packed sets (bit 8)
 * and {$packenum N} (bits 9..10: 0 = 4 bytes, 1 = 1, 2 = 2). A run straight
 * after the compile finds them in the lexer; a loaded chunk gets them here. */
#define PSB3_FLAG_PACKED_SETS   0x00000100u
#define PSB3_FLAG_PACKENUM_SHIFT 9
#define PSB3_FLAG_PACKENUM_MASK (0x3u << PSB3_FLAG_PACKENUM_SHIFT)

/* VM 2.0 Phase 1e (Docs/pscal_vm2_plan.md §5.5): the load-time verifier can
 * only be skipped via `PSCAL_VM_SKIP_VERIFY=1` in the *host process's*
 * environment (for benchmarking or callers that re-verify at a different
 * layer). There used to also be a header `flags` bit
 * (PSB3_FLAG_TRUSTED_SKIP_VERIFY) for a chunk to mark itself pre-trusted;
 * that bit was read straight out of the file's own bytes with no
 * signature/provenance binding, so any hand-crafted .bc could set it and
 * skip verification unconditionally -- a live bypass of "the safety story
 * for running model-generated bytecode at scale" (plan §5.5), even though no
 * writer ever set it. Removed rather than fixed: verification is cheap
 * (Tests/vm_bench/bench_verify_overhead.py: ~+2ms against a ~194ms process),
 * so a self-attested skip isn't worth the attack surface. */

#define PSB3_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

#define PSB3_SEC_CODE  PSB3_FOURCC('C', 'O', 'D', 'E')
#define PSB3_SEC_LINE  PSB3_FOURCC('L', 'I', 'N', 'E')
#define PSB3_SEC_CONS  PSB3_FOURCC('C', 'O', 'N', 'S')
#define PSB3_SEC_PROC  PSB3_FOURCC('P', 'R', 'O', 'C')
#define PSB3_SEC_TYPE  PSB3_FOURCC('T', 'Y', 'P', 'E')
#define PSB3_SEC_BMAP  PSB3_FOURCC('B', 'M', 'A', 'P')
#define PSB3_SEC_META  PSB3_FOURCC('M', 'E', 'T', 'A')
#define PSB3_SEC_FILE  PSB3_FOURCC('F', 'I', 'L', 'E') /* optional */
/* Optional: variables the compiler entered in the global table itself, with
 * no DEFINE_GLOBAL in the code -- a Pascal unit's interface variables and the
 * exception globals a raising unit adds. A run straight after the compile finds
 * them in that table; a loaded chunk (pscalvm, a bundled executable) needs them
 * entered again. Read after TYPE, so their types resolve. */
#define PSB3_SEC_GVAR  PSB3_FOURCC('G', 'V', 'A', 'R')
#define PSB3_SECTION_ALIGN 8u

static PSCAL_THREAD_LOCAL uint32_t g_astCacheVersion = 0;

// Why the most recent loadBytecodeFromCache()/loadBytecodeFromFile()/
// loadBytecodeFromFileUnlinked() call returned false (pscalCacheLastLoadError).
// Per thread, like the symbol tables the loaders fill.
static PSCAL_THREAD_LOCAL char g_loadError[768];
// Where inside a section its reader gave up ("constant 3 of 9 (ARRAY)");
// psb3ReadChunk prefixes the section name and cursor position.
static PSCAL_THREAD_LOCAL char g_loadDetail[128];

static bool loadFail(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_loadError, sizeof(g_loadError), fmt, ap);
    va_end(ap);
    return false;
}

// Prefixes the reason already recorded with the file it concerns.
static void prefixLoadError(const char* path) {
    char inner[sizeof(g_loadError)];
    snprintf(inner, sizeof(inner), "%s", g_loadError);
    loadFail("%s: %s", path, inner);
}

const char* pscalCacheLastLoadError(void) {
    return g_loadError;
}

// The value type the most recent save could not store (writeValue has no
// encoding for it), or TYPE_UNKNOWN. Per thread; reset by each save.
static PSCAL_THREAD_LOCAL int g_saveUnstorableType = TYPE_UNKNOWN;

const char* pscalCacheLastSaveError(void) {
    static PSCAL_THREAD_LOCAL char why[128];
    if (g_saveUnstorableType == TYPE_UNKNOWN) return "";
    snprintf(why, sizeof(why), "the program has a %s value (a constant) that bytecode files cannot hold yet",
             varTypeToString((VarType)g_saveUnstorableType));
    return why;
}

#define FNV1A64_OFFSET 1469598103934665603ULL
#define FNV1A64_PRIME 1099511628211ULL


typedef struct {
    const BytecodeChunk** items;
    size_t count;
    size_t capacity;
} ChunkHashContext;

static void fnv1aUpdate(uint64_t* hash, const void* data, size_t len) {
    if (!hash || !data) return;
    const unsigned char* bytes = (const unsigned char*)data;
    for (size_t i = 0; i < len; ++i) {
        *hash ^= bytes[i];
        *hash *= FNV1A64_PRIME;
    }
}

static void fnv1aUpdateUInt32(uint64_t* hash, uint32_t value) {
    fnv1aUpdate(hash, &value, sizeof(value));
}

/* Which build of PSCAL this is, by the ID the linker gave it. What a compiler emits and what the VM
 * and its builtins expect change together, and nothing in an entry shows it: a shell loop saved by
 * one build ran for ever in the next. Dates do not tell either: a release unpacked from an archive
 * is older than the entries the last one wrote in the meantime. */
#if defined(__APPLE__)
static uint64_t thisBuild(void) {
    uint64_t hash = FNV1A64_OFFSET;
    Dl_info info;
    if (dladdr((const void*)(uintptr_t)&thisBuild, &info) && info.dli_fbase) {
        const struct mach_header_64* header = (const struct mach_header_64*)info.dli_fbase;
        const char* at = (const char*)(header + 1);
        for (uint32_t i = 0; i < header->ncmds; ++i) {
            const struct load_command* command = (const struct load_command*)at;
            if (command->cmd == LC_UUID) {
                const struct uuid_command* id = (const struct uuid_command*)command;
                fnv1aUpdate(&hash, id->uuid, sizeof(id->uuid));
                break;
            }
            at += command->cmdsize;
        }
    }
    return hash;
}
#elif defined(__linux__)
static uint64_t thisBuild(void);

static int hashBuildId(struct dl_phdr_info* info, size_t info_size, void* hash) {
    (void)info_size;
    uintptr_t here = (uintptr_t)&thisBuild;
    bool ours = false;
    for (int i = 0; i < info->dlpi_phnum && !ours; ++i) {
        const ElfW(Phdr)* part = &info->dlpi_phdr[i];
        ours = part->p_type == PT_LOAD && here - (info->dlpi_addr + part->p_vaddr) < part->p_memsz;
    }
    for (int i = 0; i < info->dlpi_phnum && ours; ++i) {
        const ElfW(Phdr)* part = &info->dlpi_phdr[i];
        if (part->p_type != PT_NOTE) continue;
        const char* notes = (const char*)(info->dlpi_addr + part->p_vaddr);
        size_t align = part->p_align == 8 ? 8 : 4;
        size_t at = 0;
        while (at + sizeof(ElfW(Nhdr)) <= part->p_memsz) {
            const ElfW(Nhdr)* note = (const ElfW(Nhdr)*)(notes + at);
            size_t id = (at + sizeof(*note) + note->n_namesz + align - 1) & ~(align - 1);
            if (id + note->n_descsz > part->p_memsz) break;
            if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4 && memcmp(note + 1, "GNU", 4) == 0) {
                fnv1aUpdate((uint64_t*)hash, notes + id, note->n_descsz);
                return 1;
            }
            at = (id + note->n_descsz + align - 1) & ~(align - 1);
        }
    }
    return 0;
}

static uint64_t thisBuild(void) {
    uint64_t hash = FNV1A64_OFFSET;
    struct stat st;
    if (!dl_iterate_phdr(hashBuildId, &hash) && stat("/proc/self/exe", &st) == 0) {
        /* A linker that gives none. */
        long long file[] = { (long long)st.st_size, (long long)st.st_mtim.tv_sec, (long long)st.st_mtim.tv_nsec };
        fnv1aUpdate(&hash, file, sizeof(file));
    }
    return hash;
}
#else
static uint64_t thisBuild(void) {
    return FNV1A64_OFFSET;
}
#endif

static void fnv1aUpdateInt(uint64_t* hash, int value) {
    fnv1aUpdate(hash, &value, sizeof(value));
}

static void fnv1aUpdateUInt64(uint64_t* hash, uint64_t value) {
    fnv1aUpdate(hash, &value, sizeof(value));
}

static bool hasPathPrefix(const char* path, const char* prefix) {
    if (!path || !prefix) {
        return false;
    }
    size_t prefix_len = strlen(prefix);
    while (prefix_len > 0) {
#ifndef _WIN32
        if (prefix[prefix_len - 1] != '/') {
            break;
        }
#else
        if (prefix[prefix_len - 1] != '/' && prefix[prefix_len - 1] != '\\') {
            break;
        }
#endif
        prefix_len--;
    }
    if (prefix_len == 0) {
        return false;
    }
    if (strncmp(path, prefix, prefix_len) != 0) {
        return false;
    }
#ifndef _WIN32
    char next = path[prefix_len];
    return next == '/' || next == '\0';
#else
    char next = path[prefix_len];
    return next == '/' || next == '\\' || next == '\0';
#endif
}

static bool isLikelyTemporaryPath(const char* path) {
    if (!path || !path[0]) {
        return false;
    }

    const char* candidates[8];
    size_t candidate_count = 0;

    const char* env_tmp = getenv("TMPDIR");
    if (env_tmp && env_tmp[0]) {
        candidates[candidate_count++] = env_tmp;
    }
    env_tmp = getenv("TEMP");
    if (env_tmp && env_tmp[0]) {
        candidates[candidate_count++] = env_tmp;
    }
    env_tmp = getenv("TMP");
    if (env_tmp && env_tmp[0]) {
        bool duplicate = false;
        for (size_t i = 0; i < candidate_count; ++i) {
            if (strcmp(candidates[i], env_tmp) == 0) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            candidates[candidate_count++] = env_tmp;
        }
    }

#ifndef _WIN32
    const char* defaults[] = { "/tmp", "/var/tmp", "/private/tmp", "/private/var/tmp", "/dev/shm" };
#else
    const char* defaults[] = { "C\\Windows\\Temp", "C:/Windows/Temp", "C\\Temp", "C:/Temp" };
#endif
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); ++i) {
        bool duplicate = false;
        for (size_t j = 0; j < candidate_count; ++j) {
            if (strcmp(candidates[j], defaults[i]) == 0) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            candidates[candidate_count++] = defaults[i];
        }
    }

    for (size_t i = 0; i < candidate_count; ++i) {
        if (hasPathPrefix(path, candidates[i])) {
            return true;
        }
    }
    return false;
}

static uint64_t computePathHash(const char* source_path, const char* sanitized_base) {
    uint64_t hash = FNV1A64_OFFSET;
    const char* path_for_hash = NULL;

    if (source_path && source_path[0]) {
#ifndef _WIN32
        char* resolved = realpath(source_path, NULL);
        if (resolved) {
            path_for_hash = resolved;
        } else {
            path_for_hash = source_path;
        }
#else
        char resolved[_MAX_PATH];
        if (_fullpath(resolved, source_path, _MAX_PATH)) {
            path_for_hash = resolved;
        } else {
            path_for_hash = source_path;
        }
#endif
    }

    bool treat_as_temp = isLikelyTemporaryPath(path_for_hash);
    if (!treat_as_temp && path_for_hash && path_for_hash[0]) {
        fnv1aUpdate(&hash, path_for_hash, strlen(path_for_hash));
    } else if (sanitized_base && sanitized_base[0]) {
        fnv1aUpdate(&hash, sanitized_base, strlen(sanitized_base));
    } else if (path_for_hash && path_for_hash[0]) {
        fnv1aUpdate(&hash, path_for_hash, strlen(path_for_hash));
    } else {
        fnv1aUpdate(&hash, "<none>", 6);
    }

#ifndef _WIN32
    if (path_for_hash && path_for_hash != source_path) {
        free((void*)path_for_hash);
    }
#endif

    return hash;
}

static const char* basenameForPath(const char* path) {
    if (!path) return "";
    const char* last_slash = strrchr(path, '/');
#ifdef _WIN32
    const char* last_backslash = strrchr(path, '\\');
    if (!last_slash || (last_backslash && last_backslash > last_slash)) {
        last_slash = last_backslash;
    }
#endif
    return last_slash ? last_slash + 1 : path;
}

static char* sanitizeFileComponent(const char* name) {
    if (!name) return strdup("");
    size_t len = strlen(name);
    char* sanitized = (char*)malloc(len + 1);
    if (!sanitized) return NULL;
    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)name[i];
        if (isalnum(ch) || ch == '.' || ch == '-' || ch == '_') {
            sanitized[i] = (char)ch;
        } else {
            sanitized[i] = '_';
        }
    }
    sanitized[len] = '\0';
    return sanitized;
}

static bool computeSourceHash(const char* source_path, bool require_file, uint64_t* out_hash) {
    if (!out_hash) return false;
    if (!source_path || source_path[0] == '\0') {
        if (require_file) return false;
        uint64_t fallback = FNV1A64_OFFSET;
        fnv1aUpdate(&fallback, "<none>", 6);
        *out_hash = fallback;
        return true;
    }
    FILE* f = fopen(source_path, "rb");
    if (!f) {
        if (!require_file) {
            uint64_t fallback = FNV1A64_OFFSET;
            fnv1aUpdate(&fallback, source_path, strlen(source_path));
            *out_hash = fallback;
            return true;
        }
        return false;
    }
    uint64_t hash = FNV1A64_OFFSET;
    unsigned char buffer[4096];
    size_t read_bytes = 0;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), f)) > 0) {
        fnv1aUpdate(&hash, buffer, read_bytes);
    }
    if (ferror(f)) {
        fclose(f);
        return false;
    }
    fclose(f);
    *out_hash = hash;
    return true;
}

/* An import is looked for from the working directory too, so one source can compile to two
 * programs from two directories, and the other directory's copy can be older than an entry
 * written for the first. So the hash an entry records covers the files it was compiled from. */
static uint64_t hashWithDependencies(uint64_t source_hash, const char** dependencies, int dep_count) {
    for (int i = 0; dependencies && i < dep_count; ++i) {
        uint64_t dep_hash = 0;
        if (computeSourceHash(dependencies[i], false, &dep_hash)) {
            fnv1aUpdateUInt64(&source_hash, dep_hash);
        }
    }
    return source_hash;
}

/* ================= PSB3 primitives: ByteBuf (write) / Cursor (read) =====
 *
 * Every multi-byte integer in the PSB3 container goes through these helpers
 * so the on-disk format is little-endian and host-int-width independent
 * (VM 2.0 plan §5.2). Cursor reads are bounds-checked against the buffer
 * they were initialized with (never the whole file) and stick an `error`
 * flag on first overrun instead of reading out of bounds (Phase 1d loader
 * hardening); callers check `cur->error` once after a batch of reads
 * instead of per-call.
 */

typedef struct {
    uint8_t* data;
    size_t len;
    size_t cap;
} ByteBuf;

static void bufInit(ByteBuf* b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void bufFree(ByteBuf* b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

static void bufReserve(ByteBuf* b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t new_cap = b->cap ? b->cap * 2 : 64;
    while (new_cap < b->len + extra) new_cap *= 2;
    uint8_t* grown = (uint8_t*)realloc(b->data, new_cap);
    if (!grown) {
        fprintf(stderr, "Memory allocation error (bytecode buffer grow failed)\n");
        EXIT_FAILURE_HANDLER();
        return;
    }
    b->data = grown;
    b->cap = new_cap;
}

static void bufBytes(ByteBuf* b, const void* p, size_t n) {
    if (n == 0) return;
    bufReserve(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static void bufU8(ByteBuf* b, uint8_t v) { bufBytes(b, &v, 1); }

static void bufU16LE(ByteBuf* b, uint16_t v) {
    uint8_t bytes[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    bufBytes(b, bytes, 2);
}

static void bufU32LE(ByteBuf* b, uint32_t v) {
    uint8_t bytes[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    bufBytes(b, bytes, 4);
}

static void bufU64LE(ByteBuf* b, uint64_t v) {
    uint8_t bytes[8];
    for (int i = 0; i < 8; ++i) bytes[i] = (uint8_t)(v >> (8 * i));
    bufBytes(b, bytes, 8);
}

static void bufI32LE(ByteBuf* b, int32_t v) { bufU32LE(b, (uint32_t)v); }

static void bufF32LE(ByteBuf* b, float v) {
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    bufU32LE(b, bits);
}

static void bufF64LE(ByteBuf* b, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    bufU64LE(b, bits);
}

/* Unsigned LEB128 varint: 7 payload bits per byte, MSB = continuation. */
static void bufVarint(ByteBuf* b, uint64_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7F);
        v >>= 7;
        if (v != 0) byte |= 0x80;
        bufU8(b, byte);
    } while (v != 0);
}

/* Zigzag-encoded signed varint (small magnitudes, either sign, stay small). */
static void bufSVarint(ByteBuf* b, int64_t v) {
    uint64_t zigzag = ((uint64_t)v << 1) ^ (uint64_t)(v >> 63);
    bufVarint(b, zigzag);
}

static void bufLenPrefixedBytes(ByteBuf* b, const void* p, size_t n) {
    bufVarint(b, (uint64_t)n);
    bufBytes(b, p, n);
}

typedef struct {
    const uint8_t* data;
    size_t size;
    size_t pos;
    bool error;
    int depth;     /* readAst/readValue nesting; see curEnterNested */
    bool too_deep; /* error was CACHE_MAX_NESTING, not a short section */
} Cursor;

static void curInit(Cursor* c, const uint8_t* data, size_t size) {
    c->data = data;
    c->size = size;
    c->pos = 0;
    c->error = false;
    c->depth = 0;
    c->too_deep = false;
}

/* readAst and readValue recurse once per level of the AST or Value they
 * decode (a node's children, an array's elements, a map's values, a nested
 * shell closure's whole chunk), and they run before the verifier sees
 * anything. Without a limit, a file nesting deeply enough ran the C stack
 * out. No compiler writes anything near this deep: type ASTs nest a few
 * levels per declared type, constants a level per array/map dimension. */
#define CACHE_MAX_NESTING 1000

static bool curEnterNested(Cursor* c) {
    if (c->depth >= CACHE_MAX_NESTING) {
        c->error = true;
        c->too_deep = true;
        return false;
    }
    c->depth++;
    return true;
}

static void curLeaveNested(Cursor* c) {
    c->depth--;
}

static bool curEnsure(Cursor* c, size_t n) {
    if (c->error) return false;
    /* Overflow-safe: avoid c->pos + n wrapping on adversarial huge n. */
    if (n > c->size - c->pos) {
        c->error = true;
        return false;
    }
    return true;
}

static uint8_t curU8(Cursor* c) {
    if (!curEnsure(c, 1)) return 0;
    return c->data[c->pos++];
}

static uint16_t curU16LE(Cursor* c) {
    if (!curEnsure(c, 2)) return 0;
    uint16_t v = (uint16_t)(c->data[c->pos] | ((uint16_t)c->data[c->pos + 1] << 8));
    c->pos += 2;
    return v;
}

static uint32_t curU32LE(Cursor* c) {
    if (!curEnsure(c, 4)) return 0;
    const uint8_t* p = c->data + c->pos;
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    c->pos += 4;
    return v;
}

static uint64_t curU64LE(Cursor* c) {
    if (!curEnsure(c, 8)) return 0;
    const uint8_t* p = c->data + c->pos;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[i]) << (8 * i);
    c->pos += 8;
    return v;
}

static int32_t curI32LE(Cursor* c) { return (int32_t)curU32LE(c); }

static float curF32LE(Cursor* c) {
    uint32_t bits = curU32LE(c);
    float v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static double curF64LE(Cursor* c) {
    uint64_t bits = curU64LE(c);
    double v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}

static bool curBytes(Cursor* c, void* out, size_t n) {
    if (!curEnsure(c, n)) return false;
    if (n > 0) memcpy(out, c->data + c->pos, n);
    c->pos += n;
    return true;
}

static uint64_t curVarint(Cursor* c) {
    uint64_t result = 0;
    int shift = 0;
    for (;;) {
        if (c->error || shift > 63) { c->error = true; return 0; }
        uint8_t byte = curU8(c);
        if (c->error) return 0;
        result |= ((uint64_t)(byte & 0x7F)) << shift;
        if ((byte & 0x80) == 0) break;
        shift += 7;
    }
    return result;
}

static int64_t curSVarint(Cursor* c) {
    uint64_t zigzag = curVarint(c);
    return (int64_t)(zigzag >> 1) ^ -(int64_t)(zigzag & 1);
}

/* Reads a varint length prefix then that many bytes; returns a malloc'd,
 * NUL-terminated buffer (length in *out_len) or NULL on error/truncation. */
static char* curLenPrefixedString(Cursor* c, size_t* out_len) {
    uint64_t len = curVarint(c);
    if (c->error || len > c->size) { c->error = true; return NULL; }
    char* s = (char*)malloc((size_t)len + 1);
    if (!s) { c->error = true; return NULL; }
    if (!curBytes(c, s, (size_t)len)) { free(s); return NULL; }
    s[len] = '\0';
    if (out_len) *out_len = (size_t)len;
    return s;
}

static bool writeChunkCoreInline(ByteBuf* out, const BytecodeChunk* chunk);
static bool readChunkCoreInline(Cursor* in, BytecodeChunk* chunk, uint32_t version);
static bool writeValue(ByteBuf* out, const Value* v);
static bool readValue(Cursor* in, Value* out);
static bool writePointerValue(ByteBuf* out, const Value* v);
static bool readPointerValue(Cursor* in, Value* out);
static bool writeRecordValue(ByteBuf* out, const Value* v);
static bool readRecordValue(Cursor* in, Value* out);
static void countProceduresRecursive(HashTable* table, int* count);
static bool writeProcedureEntriesRecursive(ByteBuf* out, HashTable* table, const ByteBuf* inside);
static void writeShallowTypeAst(ByteBuf* out, const AST* node, int depth);
static AST* readShallowTypeAst(Cursor* in, int depth);
static bool loadProceduresFromStream(Cursor* in, int proc_count, uint32_t chunk_version);
static void hashValue(uint64_t* hash, const Value* v, ChunkHashContext* ctx);
static uint64_t computeChunkHashInternal(const BytecodeChunk* chunk, ChunkHashContext* ctx);
static bool chunkHashContextContains(const ChunkHashContext* ctx, const BytecodeChunk* chunk);
static bool chunkHashContextPush(ChunkHashContext* ctx, const BytecodeChunk* chunk);
static void chunkHashContextPop(ChunkHashContext* ctx);

static uint64_t computeChunkHash(const BytecodeChunk* chunk) {
    ChunkHashContext ctx = {0};
    uint64_t hash = computeChunkHashInternal(chunk, &ctx);
    free(ctx.items);
    return hash;
}

static bool chunkHashContextContains(const ChunkHashContext* ctx, const BytecodeChunk* chunk) {
    if (!ctx || !chunk || ctx->count == 0) {
        return false;
    }
    for (size_t i = 0; i < ctx->count; ++i) {
        if (ctx->items[i] == chunk) {
            return true;
        }
    }
    return false;
}

static bool chunkHashContextPush(ChunkHashContext* ctx, const BytecodeChunk* chunk) {
    if (!ctx || !chunk) {
        return true;
    }
    if (chunkHashContextContains(ctx, chunk)) {
        return true;
    }
    if (ctx->count == ctx->capacity) {
        size_t new_capacity = ctx->capacity ? ctx->capacity * 2 : 8;
        const BytecodeChunk** new_items = (const BytecodeChunk**)realloc(ctx->items, new_capacity * sizeof(const BytecodeChunk*));
        if (!new_items) {
            return false;
        }
        ctx->items = new_items;
        ctx->capacity = new_capacity;
    }
    ctx->items[ctx->count++] = chunk;
    return true;
}

static void chunkHashContextPop(ChunkHashContext* ctx) {
    if (!ctx || ctx->count == 0) {
        return;
    }
    ctx->count--;
}

static uint64_t computeChunkHashInternal(const BytecodeChunk* chunk, ChunkHashContext* ctx) {
    uint64_t hash = FNV1A64_OFFSET;
    if (!chunk) {
        return hash;
    }

    if (chunkHashContextContains(ctx, chunk)) {
        fnv1aUpdateUInt64(&hash, (uint64_t)(uintptr_t)chunk);
        return hash;
    }

    bool pushed = chunkHashContextPush(ctx, chunk);
    if (!pushed) {
        fnv1aUpdateUInt64(&hash, (uint64_t)(uintptr_t)chunk);
        return hash;
    }

    fnv1aUpdateUInt32(&hash, chunk->version);
    fnv1aUpdateInt(&hash, chunk->count);
    if (chunk->code && chunk->count > 0) {
        fnv1aUpdate(&hash, chunk->code, (size_t)chunk->count);
    }
    fnv1aUpdateInt(&hash, chunk->cache_count);
    fnv1aUpdateInt(&hash, chunk->constants_count);
    if (chunk->lines && chunk->count > 0) {
        fnv1aUpdate(&hash, chunk->lines, sizeof(int) * (size_t)chunk->count);
    }
    if (chunk->constants && chunk->constants_count > 0) {
        for (int i = 0; i < chunk->constants_count; ++i) {
            hashValue(&hash, &chunk->constants[i], ctx);
        }
    }

    if (ctx) {
        chunkHashContextPop(ctx);
    }
    return hash;
}

static uint64_t computeCombinedHash(uint64_t source_hash, const BytecodeChunk* chunk) {
    uint64_t combined = FNV1A64_OFFSET;
    fnv1aUpdateUInt64(&combined, source_hash);
    uint64_t chunk_hash = computeChunkHash(chunk);
    fnv1aUpdateUInt64(&combined, chunk_hash);
    return combined;
}

static void resetChunk(BytecodeChunk* chunk, int read_consts) {
    if (!chunk) return;
    if (chunk->constants) {
        for (int i = 0; i < read_consts; ++i) {
            freeValue(&chunk->constants[i]);
        }
    }
    pscalReleaseChunkCode(chunk);
    free(chunk->lines);
    free(chunk->file_spans);
    free(chunk->constants);
    free(chunk->builtin_lowercase_indices);
    free(chunk->builtin_resolved_ids); // pre-existing leak, fixed alongside the field this function is being touched for
    free(chunk->caches);
    free(chunk->field_hints);
    initBytecodeChunk(chunk);
}

static void sanitizeCompilerId(const char* compiler_id, char* buffer, size_t buffer_size) {
    if (!buffer || buffer_size == 0) {
        return;
    }
    size_t out_idx = 0;
    if (compiler_id && compiler_id[0]) {
        for (const char* p = compiler_id; *p && out_idx + 1 < buffer_size; ++p) {
            unsigned char ch = (unsigned char)(*p);
            if ((ch >= 'A' && ch <= 'Z')) {
                buffer[out_idx++] = (char)(ch - 'A' + 'a');
            } else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
                buffer[out_idx++] = (char)ch;
            } else if (*p == '-' || *p == '_') {
                buffer[out_idx++] = '-';
            }
        }
    }
    if (out_idx == 0) {
        strncpy(buffer, "pscal", buffer_size - 1);
        buffer[buffer_size - 1] = '\0';
        out_idx = strlen(buffer);
    }
    if (out_idx >= buffer_size) {
        out_idx = buffer_size - 1;
    }
    buffer[out_idx] = '\0';
}

static char* ensureCacheDirectory(const char* compiler_id, char* out_safe_id, size_t safe_id_size) {
    const char* home = getenv("HOME");
    if (!home) return NULL;
    /* In the iOS app $HOME is the app's name for it (/home), and chmod below has no
     * virtual form: work on the host's name, which every call here takes. */
    char home_host[PATH_MAX];
    const char* home_expanded = pscalPathVirtualized_hostPath(home, home_host);
    if (home_expanded) home = home_expanded;
    size_t root_len = strlen(home) + 1 + strlen(CACHE_ROOT) + 1;
    char* root = (char*)malloc(root_len);
    if (!root) return NULL;
    snprintf(root, root_len, "%s/%s", home, CACHE_ROOT);
    if (mkdir(root, 0700) != 0 && errno != EEXIST) {
        free(root);
        return NULL;
    }

    if (chmod(root, 0700) != 0) {
        free(root);
        return NULL;
    }

    size_t dir_len = strlen(root) + 1 + strlen(CACHE_DIR) + 1;
    char* dir = (char*)malloc(dir_len);
    if (!dir) {
        free(root);
        return NULL;
    }
    snprintf(dir, dir_len, "%s/%s", root, CACHE_DIR);
    // Private, like the root above (it used to be created 0777). chmod too,
    // so a directory an older build created is tightened as well.
    if ((mkdir(dir, 0700) != 0 && errno != EEXIST) || chmod(dir, 0700) != 0) {
        free(dir);
        free(root);
        return NULL;
    }
    free(root);

    if (out_safe_id && safe_id_size > 0) {
        sanitizeCompilerId(compiler_id, out_safe_id, safe_id_size);
    }

    return dir;
}

/* Cache layout: one entry per compiler and source path,
 *     $HOME/.pscal/bc_cache/<compiler>-<file name>-<path hash>.bc
 * so finding a source's entry is a single open(), and compiling a new version
 * of the source replaces the entry instead of adding another. The entry's
 * META section records which source contents it was compiled from
 * (loadBytecodeFromCache compares that hash before using it), along with the
 * integrity hash of the chunk itself.
 *
 * This replaced names that also carried the source and chunk hashes, which
 * made every lookup and save read the whole directory to find the matching
 * prefix (seconds per run once it held a few hundred thousand entries) and
 * kept one entry per source version forever. Entries in that older form are
 * never opened now; they can be deleted. */
static char* cacheEntryPath(const char* dir, const char* safe_id, const char* source_path) {
    char* sanitized_base = sanitizeFileComponent(basenameForPath(source_path));
    if (!sanitized_base) return NULL;

    uint64_t path_hash = computePathHash(source_path, sanitized_base);
    char path_hex[17];
    snprintf(path_hex, sizeof(path_hex), "%016llx", (unsigned long long)path_hash);

    size_t path_len = strlen(dir) + 1 + strlen(safe_id) + 1 + strlen(sanitized_base) + 1 +
                      strlen(path_hex) + strlen(".bc") + 1;
    char* path = (char*)malloc(path_len);
    if (path) {
        snprintf(path, path_len, "%s/%s-%s-%s.bc", dir, safe_id, sanitized_base, path_hex);
    }
    free(sanitized_base);
    return path;
}

char* buildCachePath(const char* source_path, const char* compiler_id) {
    char safe_id[32];
    char* dir = ensureCacheDirectory(compiler_id, safe_id, sizeof(safe_id));
    if (!dir) return NULL;

    char* path = cacheEntryPath(dir, safe_id, source_path);
    free(dir);
    struct stat st;
    if (path && stat(path, &st) != 0) {
        free(path);
        path = NULL;
    }
    return path;
}

static char* resolveExecutablePath(const char* executable) {
    if (!executable || !*executable) return NULL;

#ifdef _WIN32
    if (strchr(executable, '/') || strchr(executable, '\\')) {
        return realpath(executable, NULL);
    }
#else
    if (strchr(executable, '/')) {
        return realpath(executable, NULL);
    }
#endif

#ifdef _WIN32
    const char path_sep = ';';
    const char dir_sep = '\\';
#else
    const char path_sep = ':';
    const char dir_sep = '/';
#endif

    const char* path_env = getenv("PATH");
    if (!path_env || !*path_env) return NULL;

    size_t exe_len = strlen(executable);
    const char* segment_start = path_env;
    while (segment_start && *segment_start) {
        const char* separator = strchr(segment_start, path_sep);
        size_t segment_len = separator ? (size_t)(separator - segment_start) : strlen(segment_start);
        size_t alloc_len = (segment_len ? segment_len + 1 : 0) + exe_len + 1;
        char* candidate = (char*)malloc(alloc_len);
        if (!candidate) {
            return NULL;
        }
        if (segment_len > 0) {
            memcpy(candidate, segment_start, segment_len);
            candidate[segment_len] = dir_sep;
            memcpy(candidate + segment_len + 1, executable, exe_len + 1);
        } else {
            memcpy(candidate, executable, exe_len + 1);
        }

        char* resolved = realpath(candidate, NULL);
        free(candidate);
        if (resolved) {
            return resolved;
        }

        if (!separator) {
            break;
        }
        segment_start = separator + 1;
    }

    return NULL;
}

/* META section body: optional, cache-only (VM 2.0 plan §5.2). Holds the
 * absolute source path plus the source/combined integrity hashes. Omitted
 * entirely (no directory entry) for distributable .bc files written by
 * saveBytecodeToFile, so those artifacts stop embedding local paths. */
static void writeMetaSection(ByteBuf* out, const char* source_path,
                             uint64_t source_hash, uint64_t combined_hash) {
    char* abs = realpath(source_path, NULL);
    const char* src = abs ? abs : (source_path ? source_path : "");
    bufU64LE(out, source_hash);
    bufU64LE(out, combined_hash);
    bufLenPrefixedBytes(out, src, strlen(src));
    bufU64LE(out, thisBuild());
    if (abs) free(abs);
}

typedef struct {
    uint64_t source_hash;
    uint64_t combined_hash;
    char* source_path; /* malloc'd; caller frees */
    uint64_t build;    /* 0 in an entry from before this was written */
} MetaSection;

static bool readMetaSection(Cursor* in, MetaSection* out) {
    memset(out, 0, sizeof(*out));
    out->source_hash = curU64LE(in);
    out->combined_hash = curU64LE(in);
    out->source_path = curLenPrefixedString(in, NULL);
    if (in->error || !out->source_path) return false;
    out->build = in->size - in->pos >= 8 ? curU64LE(in) : 0;
    return true;
}

static bool verifySourcePathString(const char* stored_path, const char* source_path, bool strict) {
    if (!stored_path) return !strict;
    char* abs = realpath(source_path, NULL);
    const char* src = abs ? abs : source_path;
    bool match = (strcmp(stored_path, src) == 0);
    if (abs) free(abs);
    return match || !strict;
}

// NULL when the cache entry is newer than source_path (a frontend binary or a
// dependency), otherwise why it is not.
static const char* cacheStaleness(const char* cache_path, const char* source_path) {
    struct stat src_stat, cache_stat;
    if (stat(source_path, &src_stat) != 0) return "cannot be found";
    if (stat(cache_path, &cache_stat) != 0) return "cannot be compared with the cache entry";
#if defined(__APPLE__)
#define PSCAL_STAT_SEC(st)  ((st).st_mtimespec.tv_sec)
#else
#define PSCAL_STAT_SEC(st)  ((st).st_mtim.tv_sec)
#endif
    /*
     * Some filesystems only provide one-second timestamp resolution. To avoid
     * using stale bytecode, require the cache entry to be strictly newer than
     * the source file in whole seconds.
     */
    if (PSCAL_STAT_SEC(cache_stat) <= PSCAL_STAT_SEC(src_stat)) {
        return "is not older than the cache entry";
    }
    return NULL;
#undef PSCAL_STAT_SEC
}

// ----- AST serialization helpers (little-endian, VM 2.0 plan §5.2) -----
static void writeToken(ByteBuf* out, const Token* tok) {
    bufU8(out, tok != NULL ? 1 : 0);
    if (!tok) return;
    bufU32LE(out, (uint32_t)tok->type);
    size_t len = tok->value ? tok->length : 0;
    bufLenPrefixedBytes(out, tok->value, len);
    bufLenPrefixedBytes(out, tok->display, tok->display ? strlen(tok->display) : 0);
}

static Token* readToken(Cursor* in) {
    uint8_t has = curU8(in);
    if (in->error || !has) return NULL;
    TokenType type = (TokenType)curU32LE(in);
    size_t len = 0;
    char* buf = curLenPrefixedString(in, &len);
    if (in->error || !buf) { free(buf); return NULL; }
    size_t dlen = 0;
    char* dbuf = curLenPrefixedString(in, &dlen);
    if (in->error || !dbuf) { free(buf); free(dbuf); return NULL; }
    Token* tok = (Token*)calloc(1, sizeof(Token));
    if (!tok) { free(buf); free(dbuf); return NULL; }
    tok->display = dlen ? pscalInternName(dbuf) : NULL;
    free(dbuf);
    tok->type = type;
    tok->value = buf;
    tok->length = len;
    tok->line = 0;
    tok->column = 0;
    tok->is_char_code = false;
    tok->char_code_value = 0;
    return tok;
}

static void writeAst(ByteBuf* out, const AST* node);

/* One end of a subrange. A constant expression there (0..(1 shl Bits) - 1) is
 * evaluated against the compiler's constant table whenever the type is sized
 * or instantiated -- at run time too -- and that table is gone in a loaded
 * chunk (pscalvm, a bundled executable). While it is still here, store the
 * value instead: an integer as a number node, a character as a one-character
 * string, which is what a literal bound parses to. Anything else (an enum
 * member, which the run-time global table still names) is stored as it is. */
static void writeSubrangeBound(ByteBuf* out, const AST* bound) {
    if (!bound || bound->type == AST_NUMBER || bound->type == AST_STRING) {
        writeAst(out, bound);
        return;
    }
    Value v = evaluateCompileTimeValue((AST*)bound);
    char text[32];
    Token tok = {0};
    AST node = {0};
    if (isIntegerFamilyType(VALUE_TYPE(v))) {
        snprintf(text, sizeof(text), "%lld", (long long)AS_INTEGER(v));
        tok.type = TOKEN_INTEGER_CONST;
        node.type = AST_NUMBER;
        node.var_type = TYPE_INTEGER;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        text[0] = (char)AS_CHAR(v);
        text[1] = '\0';
        tok.type = TOKEN_STRING_CONST;
        node.type = AST_STRING;
        node.var_type = TYPE_CHAR;
    } else {
        freeValue(&v);
        writeAst(out, bound);
        return;
    }
    freeValue(&v);
    tok.value = text;
    tok.length = strlen(text);
    node.token = &tok;
    writeAst(out, &node);
}

static void writeAst(ByteBuf* out, const AST* node) {
    bufU8(out, node != NULL ? 1 : 0);
    if (!node) return;
    bufU32LE(out, (uint32_t)node->type);
    bufU32LE(out, (uint32_t)node->var_type);
    uint8_t flags = 0;
    if (node->by_ref) flags |= 0x01;
    if (node->is_inline) flags |= 0x02;
    if (node->is_virtual) flags |= 0x04;
    if (node->is_global_scope) flags |= 0x08;
    bufU8(out, flags);
    writeToken(out, node->token);
    bufI32LE(out, (int32_t)node->i_val);
    if (node->type == AST_SUBRANGE) {
        writeSubrangeBound(out, node->left);
        writeSubrangeBound(out, node->right);
    } else {
        writeAst(out, node->left);
        writeAst(out, node->right);
    }
    writeAst(out, node->extra);
    bufI32LE(out, (int32_t)node->child_count);
    for (int i = 0; i < node->child_count; i++) {
        writeAst(out, node->children[i]);
    }
}

static AST* readAstNested(Cursor* in);

static AST* readAst(Cursor* in) {
    if (!curEnterNested(in)) return NULL;
    AST* node = readAstNested(in);
    curLeaveNested(in);
    return node;
}

static AST* readAstNested(Cursor* in) {
    uint8_t has = curU8(in);
    if (in->error || !has) return NULL;
    ASTNodeType t = (ASTNodeType)curU32LE(in);
    VarType vt = (VarType)curU32LE(in);
    uint8_t flags = curU8(in);
    Token* tok = readToken(in);
    if (in->error) { if (tok) freeToken(tok); return NULL; }
    int32_t i_val = curI32LE(in);
    if (in->error) { if (tok) freeToken(tok); return NULL; }
    AST* node = newASTNode(t, tok);
    if (node) {
        setTypeAST(node, vt);
        node->i_val = i_val;
        node->by_ref = (flags & 0x01) != 0;
        node->is_inline = (flags & 0x02) != 0;
        node->is_virtual = (flags & 0x04) != 0;
        node->is_global_scope = (flags & 0x08) != 0;
        node->left = readAst(in); if (node->left) node->left->parent = node;
        node->right = readAst(in); if (node->right) node->right->parent = node;
        node->extra = readAst(in); if (node->extra) node->extra->parent = node;
        if (in->error) { freeAST(node); return NULL; }
        int32_t child_count = curI32LE(in);
        // Each child takes at least its one presence byte, so a count the
        // rest of the section cannot hold is malformed; refuse it before
        // allocating for it.
        if (in->error || child_count < 0 || (size_t)child_count > in->size - in->pos) {
            freeAST(node);
            return NULL;
        }
        if (child_count > 0) {
            node->children = (AST**)malloc(sizeof(AST*) * (size_t)child_count);
            if (!node->children) { freeAST(node); return NULL; }
            node->child_count = child_count;
            node->child_capacity = child_count;
            for (int i = 0; i < child_count; i++) {
                node->children[i] = readAst(in);
                if (node->children[i]) node->children[i]->parent = node;
            }
            if (in->error) { freeAST(node); return NULL; }
        }
    }
    return node;
}


/* A parameter's type node, by name: node type, var type, token, and for a
 * pointer or array its target the same way. A named type is resolved again
 * through the type table (TYPE section), so no subtree is copied -- a method's
 * `self: ^Class` would otherwise carry the whole class with every method. */
#define SHALLOW_TYPE_MAX_DEPTH 4
static void writeShallowTypeAst(ByteBuf* out, const AST* node, int depth) {
    if (!node || depth > SHALLOW_TYPE_MAX_DEPTH) {
        bufU8(out, 0);
        return;
    }
    bufU8(out, 1);
    bufU32LE(out, (uint32_t)node->type);
    bufU32LE(out, (uint32_t)node->var_type);
    writeToken(out, node->token);
    bool follow = node->type == AST_POINTER_TYPE || node->type == AST_ARRAY_TYPE;
    writeShallowTypeAst(out, follow ? node->right : NULL, depth + 1);
}

static AST* readShallowTypeAst(Cursor* in, int depth) {
    uint8_t has = curU8(in);
    if (in->error || !has) return NULL;
    if (depth > SHALLOW_TYPE_MAX_DEPTH) { in->error = true; return NULL; }
    uint32_t node_type = curU32LE(in);
    VarType vt = (VarType)curU32LE(in);
    Token* tok = readToken(in);
    if (in->error || node_type > (uint32_t)AST_FOR_IN) { if (tok) freeToken(tok); in->error = true; return NULL; }
    AST* right = readShallowTypeAst(in, depth + 1);
    if (in->error) { if (tok) freeToken(tok); freeAST(right); return NULL; }
    AST* node = newASTNode((ASTNodeType)node_type, tok); /* copies tok */
    if (tok) freeToken(tok);
    if (!node) { freeAST(right); return NULL; }
    setTypeAST(node, vt);
    if (right) setRight(node, right);
    return node;
}

/* Value payloads, little-endian (VM 2.0 plan §5.2: "reals as IEEE754 bits").
 * TYPE_LONG_DOUBLE has 53, 64 or 113 bits, by the machine: it is stored as
 * C's hexadecimal text, which keeps them all and is read anywhere. */

// How many elements the codec stores for an array with these bounds: the
// product of the dimension spans, and 0 for an array with no dimensions (an
// empty dynamic array, e.g. Aether's `let xs: Int[] = [];`) or no bounds.
// writeValue, readValue and hashValue must all agree on this count. Before
// they did, the reader expected one element for a dimensionless array that
// the writer never wrote, so every later constant was read one value late
// and the CONS section ran out of bytes. -1 when the product overflows.
static int arrayCodecElementCount(int dims, const int* lb, const int* ub) {
    if (dims <= 0 || !lb || !ub) return 0;
    int total = 1;
    for (int i = 0; i < dims; i++) {
        long long span = (long long)ub[i] - (long long)lb[i] + 1;
        if (span <= 0) return 0;
        if (span > INT_MAX / total) return -1;
        total *= (int)span;
    }
    return total;
}

static bool writeValue(ByteBuf* out, const Value* v) {
    bufU32LE(out, (uint32_t)v->type);
    switch (v->type) {
        case TYPE_INTEGER:
        case TYPE_WORD:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT64:
            bufU64LE(out, (uint64_t)VAL_INT(*v)); break;
        case TYPE_CURRENCY:
            bufU64LE(out, v->bits); break;
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
            bufU64LE(out, (uint64_t)VAL_UINT(*v)); break;
        case TYPE_FLOAT:
            bufF32LE(out, VAL_REAL32(*v)); break;
        case TYPE_REAL:
            bufF64LE(out, VAL_REAL64(*v)); break;
        case TYPE_LONG_DOUBLE: {
            char text[64];
            int length = snprintf(text, sizeof(text), "%La", VAL_REAL_LD(*v));
            bufLenPrefixedBytes(out, text, (size_t)length);
            break;
        }
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
            bufU32LE(out, (uint32_t)AS_CHAR(*v)); break;
        case TYPE_THREAD:
            bufU64LE(out, (uint64_t)VAL_INT(*v)); break;
        case TYPE_TASK:
        case TYPE_CHANNEL:
            // Only the unset handle a declaration pools (makeValueForType); a
            // live task or channel has no meaning outside the process.
            if (PSCAL_VALUE_PTR(*v, void)) { g_saveUnstorableType = (int)v->type; return false; }
            break;
        case TYPE_VOID:
            break;
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            /* varint length prefix; NULL vs empty string distinguished by a
             * leading presence byte (varint length alone can't represent -1),
             * which is 2 with the room of a Pascal string[N] behind it. */
            StringObj *str_obj = PSCAL_VALUE_PTR(*v, StringObj);
            const char *buf = (str_obj && str_obj->buffer) ? str_obj->buffer : NULL;
            bool limited = buf && str_obj->max_length > 0;
            bufU8(out, limited ? 2 : buf ? 1 : 0);
            if (limited) bufVarint(out, (uint64_t)str_obj->max_length);
            if (buf) bufLenPrefixedBytes(out, buf, strlen(buf));
            break;
        }
        case TYPE_NIL:
            break;
        case TYPE_ENUM: {
            EnumObj *enum_obj = PSCAL_VALUE_PTR(*v, EnumObj);
            const char *name = enum_obj ? enum_obj->enum_name : NULL;
            size_t len = name ? strlen(name) : 0;
            bufLenPrefixedBytes(out, name, len);
            bufI32LE(out, (int32_t)(enum_obj ? enum_obj->ordinal : 0));
            break;
        }
        case TYPE_SET: {
            SetObj *set_obj = PSCAL_VALUE_PTR(*v, SetObj);
            int32_t sz = set_obj ? set_obj->set_size : 0;
            bufI32LE(out, sz);
            for (int i = 0; i < sz && set_obj->set_values; i++) {
                bufU64LE(out, (uint64_t)set_obj->set_values[i]);
            }
            break;
        }
        case TYPE_ARRAY: {
            ArrayObj *array_obj = PSCAL_VALUE_PTR(*v, ArrayObj);
            int32_t dims = array_obj ? ARRAY_DIMENSIONS(*v) : 0;
            bufI32LE(out, dims);
            /* Bit 16 marks a Pascal bitpacked array (its layout only). */
            bufU32LE(out, (uint32_t)(array_obj ? ARRAY_ELEMENT_TYPE(*v) : TYPE_VOID) |
                              (array_obj && array_obj->is_bitpacked ? 0x10000u : 0u));
            int *lb_arr = array_obj ? ARRAY_LOWER_BOUNDS(*v) : NULL;
            int *ub_arr = array_obj ? ARRAY_UPPER_BOUNDS(*v) : NULL;
            for (int i = 0; i < dims; i++) {
                int32_t lb = lb_arr ? lb_arr[i] : 0;
                int32_t ub = ub_arr ? ub_arr[i] : -1;
                bufI32LE(out, lb);
                bufI32LE(out, ub);
            }
            int total = arrayCodecElementCount(dims, lb_arr, ub_arr);
            if (total < 0) return false;
            if (total > 0 && arrayUsesPackedBytes(v)) {
                if (!AS_ARRAY_RAW(*v)) return false;
                for (int i = 0; i < total; i++) {
                    Value temp = makeByte(AS_ARRAY_RAW(*v)[i]);
                    if (!writeValue(out, &temp)) return false;
                }
            } else {
                for (int i = 0; i < total; i++) {
                    if (!writeValue(out, &AS_ARRAY(*v)[i])) return false;
                }
            }
            break;
        }
        case TYPE_MAP: {
            // The compiler pools the default (empty) value of a declared
            // Aether map; encode its value type, then each entry in order.
            const MapObj *m = PSCAL_VALUE_PTR(*v, MapObj);
            bufU8(out, m ? 1 : 0);
            if (m) {
                bufU8(out, (uint8_t)m->value_type);
                bufU32LE(out, (uint32_t)m->live_count);
                for (int i = 0; i < m->entry_count; i++) {
                    const MapEntry *e = &m->entries[i];
                    if (!e->live) continue;
                    bufLenPrefixedBytes(out, e->key, e->key_len);
                    if (!writeValue(out, e->value)) return false;
                }
            }
            break;
        }
        case TYPE_MEMORYSTREAM: {
            // The compiler pools the default value of an mstream variable
            // (makeValueForType), so a program that merely declares one has a
            // stream constant. Encoded like TYPE_STRING: presence byte, then
            // the contents.
            const MStream *ms = PSCAL_VALUE_PTR(*v, MStream);
            bufU8(out, ms ? 1 : 0);
            if (ms) {
                size_t n = (ms->buffer && ms->size > 0) ? (size_t)ms->size : 0;
                bufLenPrefixedBytes(out, ms->buffer, n);
            }
            break;
        }
        case TYPE_POINTER:
            return writePointerValue(out, v);
        case TYPE_RECORD:
            return writeRecordValue(out, v);
        default:
            g_saveUnstorableType = (int)v->type;
            return false;
    }
    return true;
}

/* ============ PSB3 section bodies (VM 2.0 plan §5.2) ==================
 *
 * Each write*Section/read*Section pair is self-contained: it carries its own
 * varint length/count prefixes, so the same functions serve two callers —
 * (a) the top-level PSB3 container, where each section also gets an
 *     independent directory entry (id/offset/length), and
 * (b) writeChunkCoreInline/readChunkCoreInline, which call all of them back
 *     to back into one shared buffer with no directory at all, for
 *     ShellCompiledFunction values embedded inline in the CONST section
 *     (writePointerValue kind 1). Nested chunks never need mmap/random
 *     section access, so they don't carry the top-level's per-section
 *     addressing overhead.
 */

// VM 2.0 Phase 2a (plan §5.6) added `cache_count` here: the number of
// GET/SET_GLOBAL[16] call sites in this chunk, i.e. how large the loader
// must size chunk->caches[]. It's a compile-time constant (the compiler
// counts cache sites as it emits them), stored right after byte_count since
// both describe the CODE payload that follows. This is why PSB3_FORMAT_VERSION
// bumped from 1 to 2 -- an old-format CODE section has no cache_count varint,
// and reading one under the new layout would misinterpret its first code
// byte(s) as a bogus count instead of cleanly failing.
static void writeCodeSection(ByteBuf* out, const BytecodeChunk* chunk) {
    bufVarint(out, (uint64_t)chunk->count);
    bufVarint(out, (uint64_t)chunk->cache_count);
    if (chunk->count > 0) {
        bufBytes(out, chunk->code, (size_t)chunk->count);
    }
}

/* Far above any compiled program, and low enough that the verifier's
 * per-instruction tables (int-indexed, 4 entries per code byte for the
 * worklist) stay well inside int range. */
#define PSB3_MAX_CODE_BYTES (64u * 1024u * 1024u)

static bool readCodeSection(Cursor* in, BytecodeChunk* chunk) {
    uint64_t count = curVarint(in);
    if (in->error || count > (uint64_t)PSB3_MAX_CODE_BYTES) return false;
    uint64_t cache_count = curVarint(in);
    // cache_id operands are u16 (opcodes.def's 'c' spec), so no chunk can
    // legitimately need more than 65536 distinct cache slots.
    if (in->error || cache_count > 0x10000ull) return false;
    chunk->count = (int)count;
    chunk->capacity = (int)count;
    chunk->cache_count = (int)cache_count;
    chunk->code = NULL;
    if (count > 0) {
        chunk->code = (uint8_t*)malloc((size_t)count);
        if (!chunk->code) return false;
        if (!curBytes(in, chunk->code, (size_t)count)) return false;
    }
    return true;
}

/* LINES: varint (pc_delta, line_delta) run-transition pairs, replacing the
 * old per-code-byte int[] on disk (plan §5.2). Reconstructed in memory as
 * the same flat per-byte chunk->lines[] every other part of the codebase
 * (the disassembler, runtime error reporting) already expects — only the
 * on-disk shape changes. */
static void writeLinesSection(ByteBuf* out, const BytecodeChunk* chunk) {
    int run_count = 0;
    for (int pc = 0; pc < chunk->count; ++pc) {
        if (pc == 0 || chunk->lines[pc] != chunk->lines[pc - 1]) run_count++;
    }
    bufVarint(out, (uint64_t)run_count);
    int prev_pc = 0, prev_line = 0;
    for (int pc = 0; pc < chunk->count; ++pc) {
        int line = chunk->lines[pc];
        if (pc == 0 || line != chunk->lines[pc - 1]) {
            bufVarint(out, (uint64_t)(pc - prev_pc));
            bufSVarint(out, (int64_t)line - (int64_t)prev_line);
            prev_pc = pc;
            prev_line = line;
        }
    }
}

/* Explicit run-count prefix (rather than "decode until the cursor's bytes
 * are exhausted") because this reader also runs inline, sharing one cursor
 * with the sections that follow it in an embedded ShellCompiledFunction
 * blob (readChunkCoreInline) — it must stop after exactly its own runs,
 * not eat bytes belonging to CONST/BMAP/PROCS/TYPES that come after it. */
static bool readLinesSection(Cursor* in, BytecodeChunk* chunk) {
    chunk->lines = NULL;
    uint64_t run_count = curVarint(in);
    if (in->error || run_count > (uint64_t)(chunk->count > 0 ? chunk->count : 0)) {
        return chunk->count == 0 && run_count == 0;
    }
    if (chunk->count <= 0) {
        return run_count == 0;
    }
    chunk->lines = (int*)malloc(sizeof(int) * (size_t)chunk->count);
    if (!chunk->lines) return false;

    int cur_pc = 0, cur_line = 0, fill_from = 0;
    for (uint64_t r = 0; r < run_count; ++r) {
        uint64_t pc_delta = curVarint(in);
        int64_t line_delta = curSVarint(in);
        if (in->error) return false;
        int new_pc = cur_pc + (int)pc_delta;
        if (new_pc < cur_pc || new_pc > chunk->count) return false;
        if (r > 0) {
            for (int i = fill_from; i < new_pc; ++i) chunk->lines[i] = cur_line;
        } else if (new_pc != 0) {
            return false; /* first run must start at pc 0 */
        }
        cur_line = (int)((int64_t)cur_line + line_delta);
        cur_pc = new_pc;
        fill_from = new_pc;
    }
    for (int i = fill_from; i < chunk->count; ++i) chunk->lines[i] = cur_line;
    return true;
}

/* FILE: the paths of the files that the code comes from, and where each file's code starts: how far behind the start
 * before, and which path, 0 for the program's own file. `names_only` keeps just each file's name, for whatever may go
 * to another machine: its run-time errors name the module a stop is in, and the directories are the writer's. */
static void writeFileSection(ByteBuf* out, const BytecodeChunk* chunk, bool names_only) {
    int count = chunk->file_span_count;
    const char** paths = (const char**)malloc(sizeof(*paths) * (size_t)count);
    int* which = (int*)malloc(sizeof(*which) * (size_t)count);
    int path_count = 0;
    if (!paths || !which) count = 0;
    for (int i = 0; i < count; ++i) {
        const char* path = chunk->file_spans[i].path; /* interned, so the pointer tells them apart */
        int at = 0;
        while (path && at < path_count && paths[at] != path) at++;
        if (path && at == path_count) paths[path_count++] = path;
        which[i] = path ? at + 1 : 0;
    }
    bufVarint(out, (uint64_t)path_count);
    for (int i = 0; i < path_count; ++i) {
        const char* slash = names_only ? strrchr(paths[i], '/') : NULL;
        const char* path = slash ? slash + 1 : paths[i];
        bufLenPrefixedBytes(out, path, strlen(path));
    }
    bufVarint(out, (uint64_t)count);
    for (int i = 0; i < count; ++i) {
        bufVarint(out, (uint64_t)(chunk->file_spans[i].start - (i ? chunk->file_spans[i - 1].start : 0)));
        bufVarint(out, (uint64_t)which[i]);
    }
    free(paths);
    free(which);
}

static void readFileSection(Cursor* in, BytecodeChunk* chunk) {
    uint64_t path_count = curVarint(in);
    if (in->error || path_count > (uint64_t)chunk->count) return;
    const char** paths = (const char**)calloc((size_t)path_count + 1, sizeof(*paths));
    for (uint64_t i = 0; paths && i < path_count && !in->error; ++i) {
        char* path = curLenPrefixedString(in, NULL);
        paths[i + 1] = path ? pscalInternName(path) : NULL;
        free(path);
    }
    uint64_t n = curVarint(in);
    struct BytecodeFileSpan* spans = NULL;
    if (paths && !in->error && n <= (uint64_t)chunk->count) spans = calloc((size_t)n + 1, sizeof(*spans));
    uint64_t start = 0;
    int got = 0;
    for (; spans && (uint64_t)got < n; ++got) {
        uint64_t step = curVarint(in), which = curVarint(in);
        if (in->error || step > (uint64_t)chunk->count - start || which > path_count) break;
        start += step;
        spans[got].start = (int)start;
        spans[got].path = paths[which];
    }
    free(paths);
    chunk->file_spans = spans;
    chunk->file_span_count = got;
}

// False when a constant has no encoding. writeValue has already emitted its
// type tag by then, so the section is unreadable and must not be written.
static bool writeConstSection(ByteBuf* out, const BytecodeChunk* chunk) {
    bufVarint(out, (uint64_t)chunk->constants_count);
    for (int i = 0; i < chunk->constants_count; ++i) {
        if (!writeValue(out, &chunk->constants[i])) return false;
    }
    return true;
}

static bool readConstSection(Cursor* in, BytecodeChunk* chunk, int* out_read_consts) {
    uint64_t const_count = curVarint(in);
    *out_read_consts = 0;
    if (in->error || const_count > (uint64_t)INT32_MAX) return false;
    chunk->constants_count = (int)const_count;
    chunk->constants_capacity = (int)const_count;
    chunk->constants = NULL;
    if (const_count == 0) return true;
    chunk->constants = (Value*)calloc((size_t)const_count, sizeof(Value));
    if (!chunk->constants) return false;
    for (int i = 0; i < (int)const_count; ++i) {
        if (!readValue(in, &chunk->constants[i])) {
            snprintf(g_loadDetail, sizeof(g_loadDetail), "constant %d of %d (%s)",
                     i, (int)const_count, varTypeToString(chunk->constants[i].type));
            return false;
        }
        *out_read_consts = i + 1;
    }
    return true;
}

/* BMAP: builtin lowercase-copy map plus a registry fingerprint (VM 2.0 plan
 * §5.2/§9 risk register: "fingerprint = ordered hash of (name,id) pairs
 * actually referenced by the chunk's BMAP, not the whole registry").
 *
 * The fingerprint here is name-only (no id lookup at write time): calling
 * getVmBuiltinID()/the registry resolver from this path runs during
 * saveBytecodeToCache(), which fires right after compilation and before
 * interpretBytecode() has finished bringing up VM/extension-builtin state.
 * Triggering the registry's lazy pthread_once init that early was observed
 * to corrupt unrelated interpreter state (surfaced as nil upvalues in
 * Pascal closures — see the ClosureReturnFunctionRuntime regression this
 * fixed). So this phase only lays the fingerprint groundwork; it never
 * populates `chunk->builtin_resolved_ids` from the cache (stays NULL, as
 * PSB2 always left it), and vm.c's existing per-call-site lazy
 * resolve-by-name path keeps running unchanged for every loaded chunk. A
 * future phase can revisit wholesale-trust once the id lookup can be made
 * safe this early in the load path. */
static uint64_t computeBuiltinFingerprintEntry(const char* lower_name) {
    uint64_t h = FNV1A64_OFFSET;
    if (lower_name) fnv1aUpdate(&h, lower_name, strlen(lower_name));
    return h;
}

static void writeBmapSection(ByteBuf* out, const BytecodeChunk* chunk) {
    int builtin_map_count = 0;
    if (chunk->builtin_lowercase_indices) {
        for (int i = 0; i < chunk->constants_count; ++i) {
            int lower_idx = chunk->builtin_lowercase_indices[i];
            if (lower_idx >= 0 && lower_idx < chunk->constants_count) builtin_map_count++;
        }
    }
    bufVarint(out, (uint64_t)builtin_map_count);
    uint64_t fingerprint = FNV1A64_OFFSET;
    if (chunk->builtin_lowercase_indices) {
        for (int i = 0; i < chunk->constants_count; ++i) {
            int lower_idx = chunk->builtin_lowercase_indices[i];
            if (lower_idx < 0 || lower_idx >= chunk->constants_count) continue;
            const char* lname = (VALUE_TYPE(chunk->constants[lower_idx]) == TYPE_STRING)
                                     ? AS_STRING(chunk->constants[lower_idx]) : NULL;
            bufVarint(out, (uint64_t)i);
            bufVarint(out, (uint64_t)lower_idx);
            fnv1aUpdateUInt64(&fingerprint, computeBuiltinFingerprintEntry(lname));
        }
    }
    bufU64LE(out, fingerprint);
}

static bool readBmapSection(Cursor* in, BytecodeChunk* chunk) {
    chunk->builtin_lowercase_indices = NULL;
    chunk->builtin_resolved_ids = NULL;
    int cap = chunk->constants_capacity;
    if (cap > 0) {
        chunk->builtin_lowercase_indices = (int*)malloc(sizeof(int) * (size_t)cap);
        if (!chunk->builtin_lowercase_indices) return false;
        for (int i = 0; i < cap; ++i) chunk->builtin_lowercase_indices[i] = -1;
    }

    uint64_t builtin_map_count = curVarint(in);
    if (in->error) return false;
    bool ok = true;
    for (uint64_t n = 0; ok && n < builtin_map_count; ++n) {
        uint64_t orig_idx = curVarint(in);
        uint64_t lower_idx = curVarint(in);
        if (in->error) { ok = false; break; }
        if (orig_idx >= (uint64_t)cap || lower_idx >= (uint64_t)chunk->constants_count) {
            ok = false;
            break;
        }
        chunk->builtin_lowercase_indices[orig_idx] = (int)lower_idx;
    }
    curU64LE(in); /* stored fingerprint: currently informational only, not consumed */
    if (!ok || in->error) return false;
    return true;
}

// False when a global constant has no encoding (see writeConstSection).
static bool writeProcsSection(ByteBuf* out) {
    int proc_count = 0;
    countProceduresRecursive(procedure_table, &proc_count);
    bufVarint(out, (uint64_t)proc_count);
    writeProcedureEntriesRecursive(out, procedure_table, NULL);

    int const_sym_count = 0;
    if (globalSymbols) {
        for (int i = 0; i < HASHTABLE_SIZE; i++) {
            for (Symbol* sym = globalSymbols->buckets[i]; sym; sym = sym->next) {
                if (sym->is_alias || !sym->is_const) continue;
                const_sym_count++;
            }
        }
    }
    bufVarint(out, (uint64_t)const_sym_count);
    if (globalSymbols) {
        for (int i = 0; i < HASHTABLE_SIZE; i++) {
            for (Symbol* sym = globalSymbols->buckets[i]; sym; sym = sym->next) {
                if (sym->is_alias || !sym->is_const) continue;
                bufLenPrefixedBytes(out, sym->name, strlen(sym->name));
                bufU32LE(out, (uint32_t)sym->type);
                Value tmp = makeVoid();
                if (!writeValue(out, sym->value ? sym->value : &tmp)) return false;
            }
        }
    }
    return true;
}

static bool readProcsSection(Cursor* in, BytecodeChunk* chunk) {
    uint64_t proc_count = curVarint(in);
    if (in->error || proc_count > (uint64_t)INT32_MAX) return false;
    if (!loadProceduresFromStream(in, (int)proc_count, chunk->version)) return false;

    uint64_t const_sym_count = curVarint(in);
    if (in->error) return false;
    for (uint64_t i = 0; i < const_sym_count; ++i) {
        size_t name_len = 0;
        char* name = curLenPrefixedString(in, &name_len);
        if (in->error || !name) { free(name); return false; }
        VarType type = (VarType)curU32LE(in);
        Value val = {0};
        if (in->error || !readValue(in, &val)) { free(name); return false; }

        insertGlobalSymbol(name, type, NULL);
        Symbol* sym = lookupGlobalSymbol(name);
        if (sym && sym->value) {
            freeValue(sym->value);
            *(sym->value) = val;
            sym->is_const = true;
            insertConstGlobalSymbol(name, *(sym->value));
        } else {
            freeValue(&val);
        }
        free(name);
    }
    return true;
}

/* Non-constant, non-alias globals: name, type, type definition, by name so
 * that the bytes do not depend on the table's chain order (pscalasm rebuilds
 * a chunk from pscald's text and must write the same section). Returns how
 * many it wrote; the section is left out when that is none. */
static int compareSymbolNames(const void* a, const void* b) {
    const Symbol* sa = *(const Symbol* const*)a;
    const Symbol* sb = *(const Symbol* const*)b;
    return strcmp(sa->name, sb->name);
}

static int writeGlobalVarsSection(ByteBuf* out) {
    int count = 0;
    if (globalSymbols) {
        for (int i = 0; i < HASHTABLE_SIZE; i++) {
            for (Symbol* sym = globalSymbols->buckets[i]; sym; sym = sym->next) {
                if (sym->is_alias || sym->is_const || !sym->name) continue;
                count++;
            }
        }
    }
    Symbol** syms = count > 0 ? (Symbol**)malloc(sizeof(Symbol*) * (size_t)count) : NULL;
    if (!syms) count = 0;
    int n = 0;
    for (int i = 0; syms && i < HASHTABLE_SIZE; i++) {
        for (Symbol* sym = globalSymbols->buckets[i]; sym; sym = sym->next) {
            if (sym->is_alias || sym->is_const || !sym->name) continue;
            syms[n++] = sym;
        }
    }
    if (n > 1) qsort(syms, (size_t)n, sizeof(Symbol*), compareSymbolNames);
    bufVarint(out, (uint64_t)n);
    for (int i = 0; i < n; i++) {
        bufLenPrefixedBytes(out, syms[i]->name, strlen(syms[i]->name));
        bufU32LE(out, (uint32_t)syms[i]->type);
        writeAst(out, syms[i]->type_def);
    }
    free(syms);
    return n;
}

static bool readGlobalVarsSection(Cursor* in) {
    uint64_t count = curVarint(in);
    if (in->error || count > (uint64_t)INT32_MAX) return false;
    for (uint64_t i = 0; i < count; ++i) {
        size_t name_len = 0;
        char* name = curLenPrefixedString(in, &name_len);
        if (in->error || !name) { free(name); return false; }
        VarType type = (VarType)curU32LE(in);
        AST* type_def = readAst(in);
        if (in->error) { free(name); freeAST(type_def); return false; }
        if (!lookupGlobalSymbol(name)) {
            insertGlobalSymbol(name, type, type_def); /* deep-copies type_def */
        }
        freeAST(type_def);
        free(name);
    }
    return true;
}

/* A name can be in the type table twice (a class's, a recursive record's), and
 * a lookup finds the first. The others are left out of a saved program: loading
 * puts each type in the place of the one a lookup finds, so the last one saved
 * would be found, not the first. */
static bool typeIsFound(const TypeEntry* entry) {
    return lookupType(entry->name) == entry->typeAST;
}

static void writeTypesSection(ByteBuf* out) {
    int type_count = 0;
    for (TypeEntry* entry = type_table; entry; entry = entry->next) type_count += typeIsFound(entry);
    bufVarint(out, (uint64_t)type_count);
    for (TypeEntry* entry = type_table; entry; entry = entry->next) {
        if (!typeIsFound(entry)) continue;
        bufLenPrefixedBytes(out, entry->name, strlen(entry->name));
        writeAst(out, entry->typeAST);
    }
}

static bool readTypesSection(Cursor* in) {
    uint64_t type_count = curVarint(in);
    if (in->error) return false;
    for (uint64_t i = 0; i < type_count; ++i) {
        size_t name_len = 0;
        char* name = curLenPrefixedString(in, &name_len);
        if (in->error || !name) { free(name); return false; }
        AST* type_ast = readAst(in);
        if (in->error || !type_ast) { free(name); freeAST(type_ast); return false; }
        insertType(name, type_ast);
        freeAST(type_ast);
        free(name);
    }
    return true;
}

/* Sequential embed used only for ShellCompiledFunction values nested inside
 * a CONST section (writePointerValue kind 1): all six pieces back to back
 * in one buffer, no section directory. */
static bool writeChunkCoreInline(ByteBuf* out, const BytecodeChunk* chunk) {
    uint32_t prev_version = g_astCacheVersion;
    g_astCacheVersion = chunk->version;
    writeCodeSection(out, chunk);
    writeLinesSection(out, chunk);
    if (!writeConstSection(out, chunk)) {
        g_astCacheVersion = prev_version;
        return false;
    }
    writeBmapSection(out, chunk);
    bool procs_ok = writeProcsSection(out);
    writeTypesSection(out);
    g_astCacheVersion = prev_version;
    return procs_ok;
}

static bool readChunkCoreInline(Cursor* in, BytecodeChunk* chunk, uint32_t version) {
    chunk->code = NULL;
    chunk->lines = NULL;
    chunk->file_spans = NULL;
    chunk->file_span_count = 0;
    chunk->emit_file = NULL;
    chunk->constants = NULL;
    chunk->builtin_lowercase_indices = NULL;
    chunk->builtin_resolved_ids = NULL;
    chunk->cache_count = 0;
    chunk->caches = NULL;
    chunk->field_hints = NULL;
    chunk->field_hint_count = 0;

    uint32_t prev_version = g_astCacheVersion;
    g_astCacheVersion = version;
    int read_consts = 0;
    bool ok = readCodeSection(in, chunk) &&
              readLinesSection(in, chunk) &&
              readConstSection(in, chunk, &read_consts) &&
              readBmapSection(in, chunk) &&
              readProcsSection(in, chunk) &&
              readTypesSection(in);
    g_astCacheVersion = prev_version;
    if (!ok) {
        resetChunk(chunk, read_consts);
        return false;
    }
    return true;
}

// VM 2.0 Phase 4i fix: this pair previously read/wrote `v->ptr_val`
// directly, which was correct pre-4g (when ptr_val WAS the raw address)
// but has been wrong since 4g introduced the PointerObj wrapper --
// v->ptr_val is now the wrapper itself, and the raw address/sentinel
// payload lives at AS_POINTER(*v)/PTR_BASE_TYPE_NODE(*v). This bug was
// latent (never caught by the full suite) because the only live caller
// in practice is exsh's SHELL_FUNCTION_PTR_SENTINEL path (a shell
// function literal embedded in a cached bytecode constant pool); found
// and fixed as part of 4i's base_type_node relocation audit, which
// required actually reading this function's body.
/* A record value: the compiler pools records in constants, e.g. the TVarRec
 * elements of a Pascal `array of const` argument and typed record constants.
 *
 *   u8  present (0: no RecordObj)
 *   u32 field_count, u8 pack_align, u8 has_overlay
 *   [overlay] i32 active, u32 nbytes, u32 nfields,
 *             nfields x i32 offset, nfields x i32 size, nbytes bytes
 *   per field: u8 has_name [+ name], u32 declared_type, i32 slot_index,
 *             u8 variant_shared, u16 variant_section, u16 variant_arm,
 *             u16 overlay_index, AST type_def (a copy, as pointer base types
 *             are stored), i32 owner (index of the earlier field whose
 *             storage it shares, or -1) and, when -1, the field's Value.
 */
static int recordFieldStorageOwner(const RecordObj* r, uint32_t i) {
    const FieldValue* f = &r->field_block[i];
    if (f->owns_storage) return -1;
    const Value* storage = fieldValueStorageConst(f);
    uintptr_t base = (uintptr_t)r->field_block;
    uintptr_t at = (uintptr_t)storage;
    if (at >= base && at < (uintptr_t)f &&
        (at - base) % sizeof(FieldValue) == offsetof(FieldValue, value)) {
        size_t j = (at - base) / sizeof(FieldValue);
        if (r->field_block[j].owns_storage) return (int)j;
    }
    return -1;
}

static bool writeRecordValue(ByteBuf* out, const Value* v) {
    RecordObj* r = PSCAL_VALUE_PTR(*v, RecordObj);
    bufU8(out, r ? 1 : 0);
    if (!r) return true;
    RecordOverlay* ov = recordOverlayOf(r);
    bufU32LE(out, r->field_count);
    bufU8(out, r->pack_align);
    bufU8(out, ov ? 1 : 0);
    if (ov) {
        bufI32LE(out, ov->active);
        bufU32LE(out, ov->nbytes);
        bufU32LE(out, ov->nfields);
        int32_t* offs = recordOverlayOffsets(ov);
        int32_t* sizes = recordOverlaySizes(ov);
        for (uint32_t k = 0; k < ov->nfields; k++) bufI32LE(out, offs[k]);
        for (uint32_t k = 0; k < ov->nfields; k++) bufI32LE(out, sizes[k]);
        bufBytes(out, recordOverlayBytes(ov), ov->nbytes);
    }
    for (uint32_t i = 0; i < r->field_count; i++) {
        const FieldValue* f = &r->field_block[i];
        bufU8(out, f->name ? 1 : 0);
        if (f->name) bufLenPrefixedBytes(out, f->name, strlen(f->name));
        bufU32LE(out, (uint32_t)f->declared_type);
        bufI32LE(out, (int32_t)f->slot_index);
        bufU8(out, f->variant_shared ? 1 : 0);
        bufU16LE(out, f->variant_section);
        bufU16LE(out, f->variant_arm);
        bufU16LE(out, ov ? f->overlay_index : 0);
        writeAst(out, f->type_def);
        int owner = recordFieldStorageOwner(r, i);
        bufI32LE(out, owner);
        if (owner < 0) {
            const Value* storage = fieldValueStorageConst(f);
            if (!storage || !writeValue(out, storage)) return false;
        }
    }
    return true;
}

static bool readRecordValue(Cursor* in, Value* out) {
    uint8_t present = curU8(in);
    if (in->error) return false;
    if (!present) {
        pscalValueSetHeapPtrBits(out, NULL);
        return true;
    }
    uint32_t count = curU32LE(in);
    uint8_t pack_align = curU8(in);
    uint8_t has_overlay = curU8(in);
    if (in->error || count > in->size - in->pos) return false;

    int32_t active = -1;
    uint32_t nbytes = 0, nfields = 0;
    if (has_overlay) {
        active = curI32LE(in);
        nbytes = curU32LE(in);
        nfields = curU32LE(in);
        if (in->error || nfields > count || nbytes > in->size - in->pos) return false;
    }
    size_t extra = has_overlay ? recordOverlayAllocSize(nfields, nbytes) : 0;
    RecordObj* r = pscalRecordObjAllocateRaw(count, extra);
    r->pack_align = pack_align;
    /* From here the caller frees *out on failure; unread fields own nothing. */
    pscalValueSetHeapPtrBits(out, r);
    if (has_overlay) {
        r->has_overlay = 1;
        RecordOverlay* ov = recordOverlayOf(r);
        ov->active = active;
        ov->nbytes = nbytes;
        ov->nfields = nfields;
        int32_t* offs = recordOverlayOffsets(ov);
        int32_t* sizes = recordOverlaySizes(ov);
        for (uint32_t k = 0; k < nfields; k++) offs[k] = curI32LE(in);
        for (uint32_t k = 0; k < nfields; k++) sizes[k] = curI32LE(in);
        if (in->error || !curBytes(in, recordOverlayBytes(ov), nbytes)) return false;
        if (active >= (int32_t)count) return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        FieldValue* d = &r->field_block[i];
        d->storage = &d->value;
        d->value.type = TYPE_VOID;
        uint8_t has_name = curU8(in);
        if (in->error) return false;
        if (has_name) {
            size_t nlen = 0;
            char* name = curLenPrefixedString(in, &nlen);
            if (in->error || !name) { free(name); return false; }
            d->name = pscalInternName(name);
            free(name);
        }
        d->declared_type = (VarType)curU32LE(in);
        d->slot_index = curI32LE(in);
        d->variant_shared = curU8(in) != 0;
        d->variant_section = curU16LE(in);
        d->variant_arm = curU16LE(in);
        d->overlay_index = curU16LE(in);
        if (in->error) return false;
        if (d->overlay_index > nfields) return false;
        /* Like a pointer's base type, the copy lives for the process. */
        d->type_def = readAst(in);
        int32_t owner = curI32LE(in);
        if (in->error) return false;
        if (owner >= 0) {
            if ((uint32_t)owner >= i || !r->field_block[owner].owns_storage) return false;
            d->storage = &r->field_block[owner].value;
            d->owns_storage = false;
        } else {
            if (!readValue(in, &d->value)) { freeValue(&d->value); return false; }
            d->owns_storage = true;
        }
    }
    return true;
}

static bool writePointerValue(ByteBuf* out, const Value* v) {
    if (!v || !PSCAL_VALUE_PTR(*v, PointerObj)) {
        bufU8(out, 0);
        return true;
    }

    AST *base = PTR_BASE_TYPE_NODE(*v);
    void *address = (void*)AS_POINTER(*v);

    if (base == STRING_CHAR_PTR_SENTINEL || base == SERIALIZED_CHAR_PTR_SENTINEL) {
        const char *text = (const char *)address;
        if (!text) return false;
        bufU8(out, 2);
        bufLenPrefixedBytes(out, text, strlen(text));
        return true;
    }

    if (base == SHELL_FUNCTION_PTR_SENTINEL) {
        ShellCompiledFunction* compiled = (ShellCompiledFunction*)address;
        if (!compiled || compiled->magic != SHELL_COMPILED_FUNCTION_MAGIC) {
            return false;
        }
        bufU8(out, 1);
        bufU32LE(out, compiled->chunk.version);
        return writeChunkCoreInline(out, &compiled->chunk);
    }

    // A nil pointer with its base type (or none), e.g. each element of an
    // Aether array-of-records literal before its object is stored. Field
    // access hydrates records from this type, so it must survive: kind 3
    // reloads any pointer as OPAQUE_POINTER_SENTINEL, which the VM then
    // dereferences as an AST. The type is stored as a copy, as the TYPE
    // section stores types.
    if (!address && base != OPAQUE_POINTER_SENTINEL &&
        base != STRING_LENGTH_SENTINEL && base != BYTE_ARRAY_PTR_SENTINEL) {
        bufU8(out, 4);
        writeAst(out, base);
        return true;
    }

    bufU8(out, 3);
    bufU64LE(out, (uint64_t)(uintptr_t)address);
    return true;
}

static bool readPointerValue(Cursor* in, Value* out) {
    uint8_t kind = curU8(in);
    if (in->error) return false;
    if (kind == 0) {
        pscalValueSetHeapPtrBits(out, NULL);
        return true;
    }
    pscalPointerEnsureObj(out);
    if (kind == 2) {
        size_t len = 0;
        char* text = curLenPrefixedString(in, &len);
        if (in->error || !text) { free(text); return false; }
        AS_POINTER(*out) = (Value*)text;
        PTR_BASE_TYPE_NODE(*out) = SERIALIZED_CHAR_PTR_SENTINEL;
        return true;
    }
    if (kind == 3) {
        uint64_t raw_addr = curU64LE(in);
        if (in->error) return false;
        AS_POINTER(*out) = (Value*)(uintptr_t)raw_addr;
        PTR_BASE_TYPE_NODE(*out) = OPAQUE_POINTER_SENTINEL;
        return true;
    }
    if (kind == 4) {
        // Like the program AST in a fresh compile, the copy lives for the
        // process: a pointer borrows its base type and never frees it.
        AST* base = readAst(in);  // NULL for an untyped nil pointer
        if (in->error) { freeAST(base); return false; }
        AS_POINTER(*out) = NULL;
        PTR_BASE_TYPE_NODE(*out) = base;
        return true;
    }
    if (kind != 1) {
        return false;
    }

    ShellCompiledFunction* compiled = (ShellCompiledFunction*)calloc(1, sizeof(ShellCompiledFunction));
    if (!compiled) return false;
    compiled->magic = SHELL_COMPILED_FUNCTION_MAGIC;
    initBytecodeChunk(&compiled->chunk);

    uint32_t version = curU32LE(in);
    if (in->error) { free(compiled); return false; }
    compiled->chunk.version = version;

    if (!readChunkCoreInline(in, &compiled->chunk, version)) {
        freeBytecodeChunk(&compiled->chunk);
        free(compiled);
        return false;
    }

    // VM 2.0 Phase 2b (plan §5.7): link before verify, same ordering as the
    // top-level loaders below -- exsh's own opcodes never reference a
    // global slot (see bytecode_link.c's module comment), so this is
    // effectively a no-op walk for a shell closure chunk, but running it
    // unconditionally keeps "every chunk is linked before it's verified"
    // true without a special case here.
    char link_err[256];
    if (!pscalLinkGlobalSlots(&compiled->chunk, link_err, sizeof(link_err))) {
        fprintf(stderr, "Warning: rejecting corrupt embedded closure bytecode: %s\n", link_err);
        freeBytecodeChunk(&compiled->chunk);
        free(compiled);
        return false;
    }

    // The nested chunk is a fully independent BytecodeChunk (its own CODE/
    // CONST/etc. sections), executed directly by interpretBytecode() when the
    // enclosing closure is invoked (see shell_word_expansion.inc). It must be
    // verified here, same as any top-level chunk loaded by
    // loadBytecodeFromCache/loadBytecodeFromFile -- otherwise a well-formed
    // outer chunk whose constant pool embeds a malformed inner chunk would
    // load successfully and only hit undefined behavior later, when the
    // closure is called.
    char verify_err[256];
    if (!pscalVerifyBytecodeChunk(&compiled->chunk, procedure_table, verify_err, sizeof(verify_err))) {
        fprintf(stderr, "Warning: rejecting corrupt embedded closure bytecode: %s\n", verify_err);
        freeBytecodeChunk(&compiled->chunk);
        free(compiled);
        return false;
    }

    AS_POINTER(*out) = (Value*)compiled;
    PTR_BASE_TYPE_NODE(*out) = SHELL_FUNCTION_PTR_SENTINEL;
    return true;
}

static void hashValue(uint64_t* hash, const Value* v, ChunkHashContext* ctx) {
    if (!hash) return;
    if (!v) {
        int marker = -1;
        fnv1aUpdateInt(hash, marker);
        return;
    }
    fnv1aUpdateInt(hash, v->type);
    switch (v->type) {
        case TYPE_INTEGER:
        case TYPE_WORD:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY: {
            long long i_val = VALUE_TYPE(*v) == TYPE_CURRENCY ? (long long)v->bits : VAL_INT(*v);
            fnv1aUpdate(&(*hash), &i_val, sizeof(i_val));
            break;
        }
        case TYPE_FLOAT: {
            float f32_val = VAL_REAL32(*v);
            fnv1aUpdate(hash, &f32_val, sizeof(f32_val));
            break;
        }
        case TYPE_REAL: {
            double d_val = VAL_REAL64(*v);
            fnv1aUpdate(hash, &d_val, sizeof(d_val));
            break;
        }
        case TYPE_LONG_DOUBLE: {
            double d_val = (double)VAL_REAL_LD(*v); /* the same on every machine, with no padding in it */
            fnv1aUpdate(hash, &d_val, sizeof(d_val));
            break;
        }
        case TYPE_CHAR: {
            int c_val = AS_CHAR(*v);
            fnv1aUpdate(hash, &c_val, sizeof(c_val));
            break;
        }
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            StringObj *str_obj = PSCAL_VALUE_PTR(*v, StringObj);
            const char *buf = (str_obj && str_obj->buffer) ? str_obj->buffer : NULL;
            int len = buf ? (int)strlen(buf) : -1;
            fnv1aUpdateInt(hash, len);
            if (len > 0) {
                fnv1aUpdate(hash, buf, (size_t)len);
            }
            break;
        }
        case TYPE_ENUM: {
            EnumObj *enum_obj = PSCAL_VALUE_PTR(*v, EnumObj);
            const char *name = enum_obj ? enum_obj->enum_name : NULL;
            int len = name ? (int)strlen(name) : 0;
            fnv1aUpdateInt(hash, len);
            if (len > 0) {
                fnv1aUpdate(hash, name, (size_t)len);
            }
            fnv1aUpdateInt(hash, enum_obj ? enum_obj->ordinal : 0);
            break;
        }
        case TYPE_SET: {
            SetObj *set_obj = PSCAL_VALUE_PTR(*v, SetObj);
            int sz = set_obj ? set_obj->set_size : 0;
            fnv1aUpdateInt(hash, sz);
            if (sz > 0 && set_obj->set_values) {
                fnv1aUpdate(hash, set_obj->set_values, sizeof(long long) * (size_t)sz);
            }
            break;
        }
        case TYPE_ARRAY: {
            ArrayObj *array_obj = PSCAL_VALUE_PTR(*v, ArrayObj);
            int dims = array_obj ? ARRAY_DIMENSIONS(*v) : 0;
            fnv1aUpdateInt(hash, dims);
            fnv1aUpdateInt(hash, array_obj ? ARRAY_ELEMENT_TYPE(*v) : TYPE_VOID);
            int *lb_arr = array_obj ? ARRAY_LOWER_BOUNDS(*v) : NULL;
            int *ub_arr = array_obj ? ARRAY_UPPER_BOUNDS(*v) : NULL;
            for (int i = 0; i < dims; ++i) {
                int lb = lb_arr ? lb_arr[i] : 0;
                int ub = ub_arr ? ub_arr[i] : -1;
                fnv1aUpdateInt(hash, lb);
                fnv1aUpdateInt(hash, ub);
            }
            int total = arrayCodecElementCount(dims, lb_arr, ub_arr);
            // Must check arrayUsesPackedBytes() FIRST: raw/elements are a
            // union inside ArrayObj (VM 2.0 Phase 4e/4f), so AS_ARRAY(*v)
            // is non-NULL for a packed array too (same bits as .raw) --
            // unlike the pre-4e/4f representation, where array_val/
            // array_raw were separate fields and a NULL-pointer check could
            // tell them apart.
            if (total > 0 && arrayUsesPackedBytes(v) && AS_ARRAY_RAW(*v)) {
                fnv1aUpdate(hash, AS_ARRAY_RAW(*v), (size_t)total);
            } else if (total > 0 && array_obj && AS_ARRAY(*v)) {
                for (int i = 0; i < total; ++i) {
                    hashValue(hash, &AS_ARRAY(*v)[i], ctx);
                }
            }
            break;
        }
        case TYPE_POINTER: {
            // VM 2.0 Phase 4i fix: same v->ptr_val-as-raw-address bug as
            // writePointerValue/readPointerValue above -- see that
            // function's comment.
            if (!PSCAL_VALUE_PTR(*v, PointerObj)) {
                fnv1aUpdateUInt64(hash, 0);
                break;
            }
            AST *base = PTR_BASE_TYPE_NODE(*v);
            void *address = (void*)AS_POINTER(*v);
            if (base == STRING_CHAR_PTR_SENTINEL ||
                base == SERIALIZED_CHAR_PTR_SENTINEL) {
                const char *text = (const char *)address;
                int len = text ? (int)strlen(text) : 0;
                fnv1aUpdateInt(hash, len);
                if (len > 0 && text) {
                    fnv1aUpdate(hash, text, (size_t)len);
                }
                break;
            }
            if (base == SHELL_FUNCTION_PTR_SENTINEL) {
                ShellCompiledFunction* compiled = (ShellCompiledFunction*)address;
                if (!compiled || compiled->magic != SHELL_COMPILED_FUNCTION_MAGIC) {
                    fnv1aUpdateUInt64(hash, (uint64_t)(uintptr_t)address);
                    break;
                }
                fnv1aUpdateUInt32(hash, compiled->chunk.version);
                uint64_t nested = computeChunkHashInternal(&compiled->chunk, ctx);
                fnv1aUpdateUInt64(hash, nested);
                break;
            }
            fnv1aUpdateUInt64(hash, (uint64_t)(uintptr_t)address);
            break;
        }
        case TYPE_MAP: {
            const MapObj *m = PSCAL_VALUE_PTR(*v, MapObj);
            fnv1aUpdateInt(hash, m ? (int)m->value_type : -1);
            fnv1aUpdateInt(hash, m ? m->live_count : -1);
            for (int i = 0; m && i < m->entry_count; i++) {
                const MapEntry *e = &m->entries[i];
                if (!e->live) continue;
                fnv1aUpdateInt(hash, (int)e->key_len);
                fnv1aUpdate(hash, e->key, e->key_len);
                hashValue(hash, e->value, ctx);
            }
            break;
        }
        case TYPE_MEMORYSTREAM: {
            // By content, as the PSB3 codec stores it: the address differs in
            // the process that loads the cache, so hashing it rejected every
            // cached chunk that pools a stream (any `mstream` declaration).
            const MStream *ms = PSCAL_VALUE_PTR(*v, MStream);
            int len = ms ? ((ms->buffer && ms->size > 0) ? ms->size : 0) : -1;
            fnv1aUpdateInt(hash, len);
            if (len > 0) {
                fnv1aUpdate(hash, ms->buffer, (size_t)len);
            }
            break;
        }
        case TYPE_FILE:
        case TYPE_THREAD:
            fnv1aUpdateUInt64(hash, (uint64_t)(uintptr_t)PSCAL_VALUE_PTR(*v, void));
            break;
        case TYPE_NIL:
        case TYPE_VOID:
        case TYPE_UNKNOWN:
        case TYPE_RECORD:
            break;
        default: {
            long long i_val = VAL_INT(*v);
            fnv1aUpdate(&(*hash), &i_val, sizeof(i_val));
            break;
        }
    }
}

static bool readValueNested(Cursor* in, Value* out);

static bool readValue(Cursor* in, Value* out) {
    if (!out) return false;
    if (!curEnterNested(in)) {
        memset(out, 0, sizeof(Value));
        return false;
    }
    bool ok = readValueNested(in, out);
    curLeaveNested(in);
    return ok;
}

static bool readValueNested(Cursor* in, Value* out) {
    memset(out, 0, sizeof(Value));
    out->type = (VarType)curU32LE(in);
    if (in->error) return false;
    switch (out->type) {
        case TYPE_INTEGER:
        case TYPE_WORD:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT64:
            SET_INT_VALUE(out, (long long)curU64LE(in));
            break;
        case TYPE_CURRENCY:
            out->bits = curU64LE(in);
            break;
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64: {
            unsigned long long tmp = curU64LE(in);
            // SET_INT_VALUE stores the exact 64-bit pattern (VAL_UINT
            // reads it back as unsigned), so no separate raw-field write
            // is needed to preserve range.
            SET_INT_VALUE(out, (long long)tmp);
            break;
        }
        case TYPE_FLOAT: {
            float tmp = curF32LE(in);
            SET_REAL_VALUE(out, tmp);
            break; }
        case TYPE_REAL: {
            double tmp = curF64LE(in);
            SET_REAL_VALUE(out, tmp);
            break; }
        case TYPE_LONG_DOUBLE: {
            char* text = curLenPrefixedString(in, NULL);
            if (!text) return false;
            SET_REAL_VALUE(out, strtold(text, NULL));
            free(text);
            break; }
        case TYPE_CHAR: {
            char c_val = (char)curU32LE(in);
            SET_INT_VALUE(out, c_val);
            break;
        }
        case TYPE_WIDECHAR: {
            uint32_t cp = curU32LE(in);
            if (in->error) return false;
            *out = makeWideChar((int)cp);
            break;
        }
        case TYPE_THREAD:
            SET_INT_VALUE(out, (long long)curU64LE(in));
            break;
        case TYPE_TASK:
        case TYPE_CHANNEL:
            pscalValueSetHeapPtrBits(out, NULL);
            break;
        case TYPE_VOID:
            out->bits = pscalTagVoid();
            break;
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            uint8_t present = curU8(in);
            uint64_t room = present == 2 ? curVarint(in) : 0;
            if (in->error || present > 2 || (present == 2 && (room == 0 || room > 255))) return false;
            StringObj *str_obj = pscalStringObjCreate(room ? (int)room : -1, out->type);
            pscalValueSetHeapPtrBits(out, str_obj);
            if (present) {
                size_t len = 0;
                str_obj->buffer = curLenPrefixedString(in, &len);
                if (in->error || !str_obj->buffer || (room && len > room)) return false;
                if (room) {
                    char *wider = realloc(str_obj->buffer, (size_t)room + 1);
                    if (!wider) return false;
                    str_obj->buffer = wider;
                }
            } else {
                str_obj->buffer = NULL;
            }
            break;
        }
        case TYPE_NIL:
            out->bits = pscalTagNil();
            break;
        case TYPE_ENUM: {
            pscalEnumEnsureObj(out);
            EnumObj *enum_obj = PSCAL_VALUE_PTR(*out, EnumObj);
            size_t len = 0;
            char *enum_name = curLenPrefixedString(in, &len);
            if (in->error) { free(enum_name); return false; }
            enum_obj->enum_name = (len == 0) ? NULL : pscalInternName(enum_name);
            free(enum_name);
            enum_obj->ordinal = curI32LE(in);
            if (in->error) return false;
            break;
        }
        case TYPE_SET: {
            int32_t sz = curI32LE(in);
            if (in->error || sz < 0) return false;
            SetObj *set_obj = pscalSetObjCreate();
            pscalValueSetHeapPtrBits(out, set_obj);
            set_obj->set_size = sz;
            if (sz > 0) {
                set_obj->set_values = (long long*)malloc(sizeof(long long) * (size_t)sz);
                if (!set_obj->set_values) return false;
                for (int i = 0; i < sz; i++) {
                    set_obj->set_values[i] = (long long)curU64LE(in);
                }
                if (in->error) return false;
                set_obj->capacity = sz;
            }
            break;
        }
        case TYPE_ARRAY: {
            int32_t dims = curI32LE(in);
            if (in->error || dims < 0) return false;
            pscalArrayEnsureObj(out);
            ArrayObj *a = PSCAL_VALUE_PTR(*out, ArrayObj);
            a->dimensions = dims;
            uint32_t elem_word = curU32LE(in);
            if (in->error) return false;
            a->element_type = (VarType)(elem_word & 0xFFFFu);
            a->is_bitpacked = (elem_word & 0x10000u) != 0;
            a->is_packed = isPackedByteElementType(a->element_type);
            a->is_dynamic = false;
            if (dims > 0) {
                a->lower_bounds = (int*)malloc(sizeof(int) * (size_t)dims);
                a->upper_bounds = (int*)malloc(sizeof(int) * (size_t)dims);
                if (!a->lower_bounds || !a->upper_bounds) return false;
                for (int i = 0; i < dims; i++) {
                    a->lower_bounds[i] = curI32LE(in);
                    a->upper_bounds[i] = curI32LE(in);
                }
                if (in->error) return false;
                a->lower_bound = a->lower_bounds[0];
                a->upper_bound = a->upper_bounds[0];
            } else {
                // As makeEmptyArray builds it: no elements. Bounds 0..0 made
                // Aether's `[]` one element long once it came from the cache.
                a->lower_bounds = a->upper_bounds = NULL;
                a->lower_bound = 0;
                a->upper_bound = -1;
            }
            int total = arrayCodecElementCount(dims, a->lower_bounds, a->upper_bounds);
            if (total < 0) return false;
            // Every element starts with its 4-byte type, so bounds the rest
            // of the section cannot hold are malformed; refuse them before
            // allocating for them.
            if ((size_t)total > (in->size - in->pos) / 4) return false;
            if (total > 0) {
                if (a->is_packed) {
                    a->raw = (uint8_t*)calloc((size_t)total, sizeof(uint8_t));
                    if (!a->raw) return false;
                    for (int i = 0; i < total; i++) {
                        Value temp;
                        if (!readValue(in, &temp)) return false;
                        a->raw[i] = (unsigned char)AS_INTEGER(temp);
                        freeValue(&temp);
                    }
                } else {
                    a->elements = (Value*)calloc((size_t)total, sizeof(Value));
                    if (!a->elements) return false;
                    for (int i = 0; i < total; i++) {
                        if (!readValue(in, &a->elements[i])) return false;
                    }
                }
            }
            break;
        }
        case TYPE_MAP: {
            uint8_t present = curU8(in);
            if (in->error) return false;
            if (!present) {
                pscalValueSetHeapPtrBits(out, NULL);
                break;
            }
            uint8_t vt = curU8(in);
            uint32_t count = curU32LE(in);
            if (in->error) return false;
            MapObj *m = pscalMapObjCreate((VarType)vt);
            pscalValueSetHeapPtrBits(out, m);
            for (uint32_t i = 0; i < count; i++) {
                size_t klen = 0;
                char *key = curLenPrefixedString(in, &klen);
                if (in->error || !key) { free(key); return false; }
                Value item;
                memset(&item, 0, sizeof(item));
                if (!readValue(in, &item)) { free(key); return false; }
                pscalMapSet(m, key, klen, item);
                free(key);
            }
            break;
        }
        case TYPE_MEMORYSTREAM: {
            uint8_t present = curU8(in);
            if (in->error) return false;
            if (!present) {  // a NULL stream, as written
                pscalValueSetHeapPtrBits(out, NULL);
                break;
            }
            size_t len = 0;
            char *bytes = curLenPrefixedString(in, &len);
            if (in->error || !bytes) return false;
            MStream *ms = createMStream();
            pscalValueSetHeapPtrBits(out, ms);
            if (len > 0) {
                // NUL-terminated, capacity size+1: makeCopyOfValue's layout.
                ms->buffer = (unsigned char *)bytes;
                ms->size = (int)len;
                ms->capacity = (int)len + 1;
            } else {
                free(bytes);
            }
            break;
        }
        case TYPE_POINTER:
            return readPointerValue(in, out);
        case TYPE_RECORD:
            return readRecordValue(in, out);
        default:
            return false;
    }
    return true;
}

uint64_t pscalCacheContentsHash(const BytecodeChunk* chunk) {
    ByteBuf buf;
    bufInit(&buf);
    uint32_t prev_version = g_astCacheVersion;
    g_astCacheVersion = chunk->version;
    bufU32LE(&buf, (uint32_t)frontendGetKind());
    bufU32LE(&buf, pscalLexerPackedSets() ? 1u : 0u);
    bufU32LE(&buf, (uint32_t)pscalLexerPackEnum());
    for (int i = 0; i < chunk->constants_count; ++i) {
        const Value* v = &chunk->constants[i];
        bufU8(&buf, (uint8_t)VALUE_TYPE(*v));
        if (VALUE_TYPE(*v) == TYPE_POINTER && PSCAL_VALUE_PTR(*v, PointerObj) &&
            PTR_BASE_TYPE_NODE(*v) == SHELL_FUNCTION_PTR_SENTINEL) continue;
        writeValue(&buf, v);
    }
    writeProcsSection(&buf);
    writeGlobalVarsSection(&buf);
    uint64_t hash = FNV1A64_OFFSET;
    fnv1aUpdate(&hash, buf.data, buf.len);
    /* Loading a program turns its type table around, so the types are added up,
     * each by itself: the same program must hash the same from its cache. */
    for (TypeEntry* entry = type_table; entry; entry = entry->next) {
        if (!typeIsFound(entry)) continue;
        buf.len = 0;
        bufLenPrefixedBytes(&buf, entry->name, strlen(entry->name));
        writeAst(&buf, entry->typeAST);
        uint64_t one = FNV1A64_OFFSET;
        fnv1aUpdate(&one, buf.data, buf.len);
        hash += one;
    }
    g_astCacheVersion = prev_version;
    bufFree(&buf);
    return hash;
}

/* VM 2.0 Phase 6 (Docs/pscal_vm2_plan.md §6.3): self-framed (varint
 * length-prefixed) single-Value records for the record/replay journal.
 * Reuses writeValue/readValue verbatim -- same codec as the PSB3 constant
 * pool -- rather than inventing a second Value serialization scheme. */
bool pscalCacheWriteValueFramed(FILE* out, const Value* v) {
    if (!out || !v) return false;
    ByteBuf buf;
    bufInit(&buf);
    bool ok = writeValue(&buf, v);
    if (ok) {
        ByteBuf framed;
        bufInit(&framed);
        bufLenPrefixedBytes(&framed, buf.data, buf.len);
        if (fwrite(framed.data, 1, framed.len, out) != framed.len) ok = false;
        bufFree(&framed);
    }
    bufFree(&buf);
    return ok;
}

bool pscalCacheReadValueFramed(FILE* in, Value* out) {
    if (!in || !out) return false;
    /* Varint length prefix, byte at a time (frames are small: single
     * builtin-call results/writebacks, not bulk data). */
    uint64_t len = 0;
    int shift = 0;
    for (;;) {
        int byte = fgetc(in);
        if (byte == EOF) return false;
        len |= (uint64_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80)) break;
        shift += 7;
        if (shift > 63) return false;
    }
    if (len > (64u * 1024 * 1024)) return false; /* sanity ceiling */
    uint8_t* bytes = (uint8_t*)malloc(len > 0 ? len : 1);
    if (!bytes) return false;
    if (len > 0 && fread(bytes, 1, (size_t)len, in) != len) {
        free(bytes);
        return false;
    }
    Cursor cur;
    curInit(&cur, bytes, (size_t)len);
    bool ok = readValue(&cur, out) && !cur.error;
    free(bytes);
    return ok;
}

typedef struct {
    Symbol* symbol;
    Symbol* parent;
    char* parent_name;
} EnclosingFixup;

/* The symbol a cached procedure entry describes: the non-alias routine of exactly
 * that name in `table`, or NULL when there is none.
 *
 * The writer skips aliases, so every entry was written from a real routine under
 * its own name. By the time a cache is loaded the frontend has already parsed the
 * source and registered its routines, aliases included, and an alias can sit under
 * the entry's name in front of the routine (hashTableInsert prepends) or instead of
 * it. Following that alias applied the entry to whatever it points at: a free
 * function `gadget` landed on class Gadget's constructor `gadget.gadget`,
 * overwriting its address, type and arity. When no routine of the name exists --
 * nothing was parsed (pscalvm), or the compiler made the routine after parsing, as
 * compileDefinedFunction does for a definition the parse did not register -- the
 * caller creates it, at the head of the bucket just as the compiler did. */
static Symbol* findCachedRoutineSymbol(HashTable* table, const char* name) {
    if (!table || !name) return NULL;
    char lower[MAX_SYMBOL_LENGTH];
    strncpy(lower, name, sizeof(lower) - 1);
    lower[sizeof(lower) - 1] = '\0';
    toLowerString(lower);
    for (Symbol* sym = table->buckets[hashFunctionName(lower)]; sym; sym = sym->next) {
        if (!sym->is_alias && sym->name && strcmp(sym->name, lower) == 0) {
            return sym;
        }
    }
    return NULL;
}

/* The routine that `path` names (routinePath), or NULL. */
static Symbol* findRoutineByPath(const char* path) {
    HashTable* table = procedure_table;
    Symbol* found = NULL;
    while (*path) {
        char name[MAX_SYMBOL_LENGTH];
        size_t length = strcspn(path, "\n");
        snprintf(name, sizeof(name), "%.*s", (int)length, path);
        found = findCachedRoutineSymbol(table, name);
        if (!found) return NULL;
        table = found->type_def ? (HashTable*)found->type_def->symbol_table : NULL;
        path += length;
        if (*path) path++;
    }
    return found;
}

/* The table of the routines declared inside `routine`, made if there is none. */
static HashTable* routineScope(Symbol* routine) {
    if (!routine) return NULL;
    if (!routine->type_def) routine->type_def = newASTNode(AST_PROCEDURE_DECL, NULL);
    if (routine->type_def && !routine->type_def->symbol_table) routine->type_def->symbol_table = (Symbol*)createScopeTable();
    return routine->type_def ? (HashTable*)routine->type_def->symbol_table : NULL;
}

/* The routines declared inside `routine`, or NULL. Not those of one without code: a
 * method of a module's class is in the table as `c.go`, compiled, and as `m.c.go`,
 * declared, and both have the same table of routines inside. */
static HashTable* routinesInside(const Symbol* routine) {
    return routine->is_defined && routine->type_def ? (HashTable*)routine->type_def->symbol_table : NULL;
}

static void countProceduresRecursive(HashTable* table, int* count) {
    if (!table || !count) return;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        for (Symbol* sym = table->buckets[i]; sym; sym = sym->next) {
            if (sym->is_alias) continue;
            (*count)++;
            countProceduresRecursive(routinesInside(sym), count);
        }
    }
}

/* The routine and those around it, outermost first, a line feed between: the
 * name alone is not enough, as two routines may each have their own `x`. */
static void routinePath(ByteBuf* path, Symbol* routine) {
    Symbol* around = resolveSymbolAlias(routine->enclosing);
    if (around && around->name) {
        routinePath(path, around);
        bufU8(path, '\n');
    }
    bufBytes(path, routine->name, strlen(routine->name));
}

enum { ENCLOSING_NONE, ENCLOSING_HAS_IT, ENCLOSING_ELSEWHERE };

/* `inside` is the path of the routine whose table this is, NULL for the table of all. */
static bool writeProcedureEntriesRecursive(ByteBuf* out, HashTable* table, const ByteBuf* inside) {
    if (!table) return true;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        for (Symbol* sym = table->buckets[i]; sym; sym = sym->next) {
            if (!sym || sym->is_alias) continue;
            bufLenPrefixedBytes(out, sym->name, strlen(sym->name));
            /* Only a compiled routine has an address: the peephole pass remaps
             * defined routines alone (compiler.c), and an undefined one keeps
             * whatever it was registered with, usually 0. The loader marks every
             * entry defined, so a 0 made a bodiless routine callable at the top of
             * the program -- a call re-ran global initialisation forever instead of
             * failing with "has no compiled body" as it does uncached. -1 keeps
             * that refusal. */
            bufI32LE(out, sym->is_defined ? (int32_t)sym->bytecode_address : -1);
            bufU16LE(out, sym->locals_count);
            bufU8(out, sym->upvalue_count);
            bufU32LE(out, (uint32_t)sym->type);
            bufU8(out, sym->arity);
            bufU8(out, sym->closure_captures ? 1 : 0);
            bufU8(out, sym->closure_escapes ? 1 : 0);
            Symbol* enclosing = resolveSymbolAlias(sym->enclosing);
            /* A method of a type declared inside a routine (`fn label() { type Tag
             * { fn shout() ... } }`) is in the top table, with that routine as its
             * enclosing one, and may come before it. */
            bool elsewhere = !inside && enclosing && enclosing->name;
            bufU8(out, inside ? ENCLOSING_HAS_IT : elsewhere ? ENCLOSING_ELSEWHERE : ENCLOSING_NONE);
            if (inside) bufLenPrefixedBytes(out, inside->data, inside->len);
            if (elsewhere) {
                ByteBuf path;
                bufInit(&path);
                routinePath(&path, enclosing);
                bufLenPrefixedBytes(out, path.data, path.len);
                bufFree(&path);
            }
            for (int uv = 0; uv < sym->upvalue_count; uv++) {
                /* A slot's high bits go with the flag, so that this reads as it did when a slot had one byte. */
                bufU8(out, (uint8_t)sym->upvalues[uv].index);
                bufU8(out, (uint8_t)((sym->upvalues[uv].index >> 8) << 1 | (sym->upvalues[uv].isLocal ? 1 : 0)));
                bufU8(out, sym->upvalues[uv].is_ref ? 1 : 0);
            }
            {
                AST* td = sym->type_def;
                bufU8(out, (td && td->is_virtual) ? 1 : 0);
                int params = (td && td->children) ? td->child_count : 0;
                if (params > 255) params = 255;
                bufU8(out, (uint8_t)params);
                for (int p = 0; p < params; p++) {
                    AST* param = td->children[p];
                    bufU16LE(out, param ? (uint16_t)param->type : 0);
                    bufU32LE(out, param ? (uint32_t)param->var_type : 0);
                    int names = param ? param->child_count : 0;
                    bufU8(out, (uint8_t)(names > 255 ? 255 : (names < 0 ? 0 : names)));
                    bufU8(out, (param && param->by_ref) ? 1 : 0);
                    writeShallowTypeAst(out, param ? param->right : NULL, 0);
                }
            }
            HashTable* nested = routinesInside(sym);
            if (nested) {
                ByteBuf path;
                bufInit(&path);
                if (inside) {
                    bufBytes(&path, inside->data, inside->len);
                    bufU8(&path, '\n');
                }
                bufBytes(&path, sym->name, strlen(sym->name));
                bool written = writeProcedureEntriesRecursive(out, nested, &path);
                bufFree(&path);
                if (!written) return false;
            }
        }
    }
    return true;
}

static bool appendEnclosingFixup(EnclosingFixup** fixups,
                                 int* count,
                                 int* capacity,
                                 Symbol* sym,
                                 char* parent_name,
                                 Symbol* parent) {
    if (!fixups || !count || !capacity || !sym) return false;
    if (*count == *capacity) {
        int new_cap = (*capacity == 0) ? 8 : (*capacity * 2);
        EnclosingFixup* new_arr = (EnclosingFixup*)realloc(*fixups, (size_t)new_cap * sizeof(EnclosingFixup));
        if (!new_arr) {
            return false;
        }
        *fixups = new_arr;
        *capacity = new_cap;
    }
    (*fixups)[*count].symbol = sym;
    (*fixups)[*count].parent = parent;
    (*fixups)[*count].parent_name = parent_name;
    (*count)++;
    return true;
}

static void ensureProcedureAlias(HashTable* table, const char* alias_name, Symbol* target) {
    if (!table || !alias_name || !*alias_name || !target) {
        return;
    }

    Symbol* existing = hashTableLookup(table, alias_name);
    if (existing) {
        if (existing == target) {
            return;
        }
        if (existing->is_alias) {
            existing->real_symbol = target;
            existing->type = target->type;
        }
        return;
    }

    Symbol* alias = (Symbol*)calloc(1, sizeof(Symbol));
    if (!alias) {
        return;
    }

    alias->name = strdup(alias_name);
    if (!alias->name) {
        free(alias);
        return;
    }

    alias->is_alias = true;
    alias->real_symbol = target;
    alias->type = target->type;
    alias->type_def = NULL;
    alias->value = NULL;

    hashTableInsert(table, alias);
}

static void restoreConstructorAliasesImpl(HashTable* table) {
    if (!table) {
        return;
    }

    for (int bucket = 0; bucket < HASHTABLE_SIZE; ++bucket) {
        for (Symbol* sym = table->buckets[bucket]; sym; sym = sym->next) {
            const char* last_dot = NULL;
            const char* method_name = NULL;
            size_t prefix_len = 0;
            char class_name_buf[MAX_SYMBOL_LENGTH];
            const char* simple_start = NULL;
            const char* simple_name = NULL;

            if (!sym || !sym->name || sym->is_alias) {
                continue;
            }

            last_dot = strrchr(sym->name, '.');
            if (!last_dot || last_dot == sym->name) {
                continue;
            }

            method_name = last_dot + 1;
            if (!method_name || *method_name == '\0') {
                continue;
            }

            prefix_len = (size_t)(last_dot - sym->name);
            if (prefix_len == 0 || prefix_len >= MAX_SYMBOL_LENGTH) {
                continue;
            }

            memcpy(class_name_buf, sym->name, prefix_len);
            class_name_buf[prefix_len] = '\0';

            simple_start = strrchr(class_name_buf, '.');
            simple_name = simple_start ? simple_start + 1 : class_name_buf;
            if (!simple_name || *simple_name == '\0') {
                continue;
            }

            if (strcmp(method_name, simple_name) != 0) {
                continue;
            }

            ensureProcedureAlias(table, simple_name, sym);
            if (strcmp(class_name_buf, simple_name) != 0) {
                ensureProcedureAlias(table, class_name_buf, sym);
            }
        }
    }
}

void restoreProcedureConstructorAliases(HashTable* table) {
    restoreConstructorAliasesImpl(table);
}

static bool loadProceduresFromStream(Cursor* in, int proc_count, uint32_t chunk_version) {
    (void)chunk_version; /* PSB3 hard cutover: no pre-PSB3 procedure layouts to branch on. */
    EnclosingFixup* fixups = NULL;
    int fixup_count = 0;
    int fixup_capacity = 0;
    bool ok = true;

    for (int i = 0; ok && i < proc_count; ++i) {
        size_t name_len_sz = 0;
        char* name = curLenPrefixedString(in, &name_len_sz);
        if (in->error || !name) {
            free(name);
            ok = false;
            break;
        }

        int32_t addr = curI32LE(in);
        uint16_t locals = curU16LE(in);
        uint8_t upvals = curU8(in);
        VarType type = (VarType)curU32LE(in);
        uint8_t arity = curU8(in);
        uint8_t closure_captures = curU8(in);
        uint8_t closure_escapes = curU8(in);
        uint8_t has_enclosing = curU8(in);
        if (in->error) {
            free(name);
            ok = false;
            break;
        }

        char* enclosing_name = NULL;
        if (has_enclosing) {
            size_t parent_len_sz = 0;
            enclosing_name = curLenPrefixedString(in, &parent_len_sz);
            if (in->error || !enclosing_name) {
                free(name);
                free(enclosing_name);
                ok = false;
                break;
            }
        }

        Symbol* parent_sym = NULL;
        HashTable* scope_table = procedure_table;
        if (has_enclosing == ENCLOSING_HAS_IT) {
            /* Those around a routine come before it. */
            parent_sym = findRoutineByPath(enclosing_name);
            scope_table = routineScope(parent_sym);
            if (!scope_table) {
                free(name);
                free(enclosing_name);
                ok = false;
                break;
            }
        }

        Symbol* sym = findCachedRoutineSymbol(scope_table, name);
        if (!sym) {
            sym = (Symbol*)calloc(1, sizeof(Symbol));
            if (!sym) {
                free(name);
                if (enclosing_name) free(enclosing_name);
                ok = false;
                break;
            }
            sym->name = strdup(name);
            if (!sym->name) {
                free(sym);
                free(name);
                if (enclosing_name) free(enclosing_name);
                ok = false;
                break;
            }
            toLowerString(sym->name);
            sym->value = NULL;
            sym->is_alias = false;
            sym->is_local_var = false;
            sym->is_const = false;
            sym->is_inline = false;
            sym->type_def = NULL;
            sym->next = NULL;
            sym->real_symbol = NULL;
            sym->enclosing = NULL;
            hashTableInsert(scope_table ? scope_table : procedure_table, sym);
        }

        sym->bytecode_address = addr;
        sym->locals_count = locals;
        sym->upvalue_count = upvals;
        sym->type = type;
        sym->arity = arity;
        sym->closure_captures = (bool)closure_captures;
        sym->closure_escapes = (bool)closure_escapes;
        sym->is_defined = true;
        /* A cached chunk is fully compiled: every address in it is final, so the
         * "body emitted yet?" question the compiler asks during codegen is already
         * settled. Nothing re-emits code against these symbols, but keep the two
         * flags consistent so a stale-address gate never mis-fires on a cache hit. */
        sym->is_body_compiled = true;
        sym->enclosing = NULL;

        bool upvalues_ok = true;
        for (int uv = 0; uv < upvals; uv++) {
            uint8_t idx = curU8(in);
            uint8_t isLocal = curU8(in);
            uint8_t isRef = curU8(in);
            if (in->error) {
                upvalues_ok = false;
                break;
            }
            sym->upvalues[uv].index = (uint16_t)((isLocal >> 1) << 8 | idx);
            sym->upvalues[uv].isLocal = isLocal & 1;
            sym->upvalues[uv].is_ref = (bool)isRef;
        }

        /* The parameter nodes. A parse has put the full ones there already (a cache
         * hit); with nothing parsed (pscalvm, a bundle) these are all the CALL
         * handlers have to coerce arguments by. */
        uint8_t routine_flags = upvalues_ok ? curU8(in) : 0;
        uint8_t param_count = upvalues_ok ? curU8(in) : 0;
        bool build_params = upvalues_ok && (param_count > 0 || routine_flags != 0) &&
                            (!sym->type_def || sym->type_def->child_count == 0);
        if (build_params && !sym->type_def) {
            sym->type_def = newASTNode(type == TYPE_VOID ? AST_PROCEDURE_DECL : AST_FUNCTION_DECL, NULL);
            if (!sym->type_def) upvalues_ok = false;
        }
        if (build_params && sym->type_def && (routine_flags & 0x01)) {
            /* A virtual method: a record's layout gives it a vtable slot by this. */
            sym->type_def->is_virtual = true;
        }
        for (int p = 0; upvalues_ok && p < param_count; p++) {
            uint16_t node_type = curU16LE(in);
            uint32_t var_type = curU32LE(in);
            uint8_t names = curU8(in);
            uint8_t by_ref = curU8(in);
            AST* param_type = readShallowTypeAst(in, 0);
            if (in->error || node_type > (uint16_t)AST_FOR_IN) {
                freeAST(param_type);
                upvalues_ok = false;
                break;
            }
            if (!build_params) { freeAST(param_type); continue; }
            AST* param = newASTNode((ASTNodeType)node_type, NULL);
            if (!param) { freeAST(param_type); upvalues_ok = false; break; }
            if (param_type) setRight(param, param_type);
            setTypeAST(param, (VarType)var_type);
            param->by_ref = by_ref != 0;
            for (int n = 0; n < names; n++) {
                AST* name_node = newASTNode(AST_VARIABLE, NULL);
                if (name_node) addChild(param, name_node);
            }
            addChild(sym->type_def, param);
        }

        if (!upvalues_ok) {
            if (enclosing_name) free(enclosing_name);
            free(name);
            ok = false;
            break;
        }

        if (has_enclosing) {
            if (!appendEnclosingFixup(&fixups, &fixup_count, &fixup_capacity, sym, enclosing_name, parent_sym)) {
                free(enclosing_name);
                free(name);
                ok = false;
                break;
            }
        } else if (enclosing_name) {
            free(enclosing_name);
        }

        free(name);
    }

    if (ok) {
        for (int i = 0; i < fixup_count; ++i) {
            Symbol* parent = fixups[i].parent;
            if (!parent && fixups[i].parent_name) {
                parent = findRoutineByPath(fixups[i].parent_name);
            }
            fixups[i].symbol->enclosing = parent;
            free(fixups[i].parent_name);
        }
    } else {
        for (int i = 0; i < fixup_count; ++i) {
            free(fixups[i].parent_name);
        }
    }

    free(fixups);
    return ok;
}

/* ============ Top-level PSB3 container (VM 2.0 plan §5.2) =============
 *
 * [magic u32le 'PSB3'] [format_ver u16] [vm_ver u16] [flags u32] [section_count u32]
 *   flags bits 0..7: FrontendKind (PSB3_FLAG_FRONTEND_MASK); bits 8..10: Pascal's layout switches; bits 11..31 reserved
 * section_count * { id:u32  offset:u32  length:u32 }      -- directory
 * section bodies, each starting on an 8-byte boundary
 *
 * Unknown section ids are simply not looked up (future sections can be
 * added without another format break). This is a hard cutover: the old PSB2
 * reader/writer are gone, not kept as a fallback (Docs/pscal_vm2_plan.md §2)
 * — a pre-PSB3 cache entry just misses the magic check below and recompiles,
 * which is the cache's normal cold path.
 */
typedef struct {
    uint32_t id;
    uint32_t offset;
    uint32_t length;
} Psb3SectionEntry;

typedef struct {
    uint8_t* file_data;
    size_t file_size;
    uint16_t format_version;
    uint16_t vm_version;
    uint32_t flags;
    FrontendKind frontend_kind; /* decoded out of `flags`; see psb3ParseHeader */
    Psb3SectionEntry* sections;
    uint32_t section_count;
} Psb3File;

static void psb3FileFree(Psb3File* pf) {
    free(pf->file_data);
    free(pf->sections);
    memset(pf, 0, sizeof(*pf));
}

/* Phase 1d loader hardening: every section's [offset, offset+length) must be
 * fully inside the file and sections must not overlap, checked once here
 * before any section body is parsed (so a corrupt directory can never send
 * a reader off the end of the buffer). */
static const char* psb3SectionName(uint32_t id, char out[5]) {
    for (int i = 0; i < 4; ++i) {
        char ch = (char)((id >> (8 * i)) & 0xFF);
        out[i] = isprint((unsigned char)ch) ? ch : '?';
    }
    out[4] = '\0';
    return out;
}

static bool psb3ParseHeader(Psb3File* pf) {
    Cursor c;
    curInit(&c, pf->file_data, pf->file_size);
    uint32_t magic = curU32LE(&c);
    uint16_t format_ver = curU16LE(&c);
    uint16_t vm_ver = curU16LE(&c);
    uint32_t flags = curU32LE(&c);
    uint32_t section_count = curU32LE(&c);
    if (c.error) return loadFail("truncated header (%zu bytes)", pf->file_size);
    if (magic != PSB3_MAGIC) return loadFail("not a PSB3 bytecode file");
    if (format_ver != PSB3_FORMAT_VERSION) { /* no reader for other container-format epochs */
        return loadFail("container format %u, this build reads format %u",
                        (unsigned)format_ver, (unsigned)PSB3_FORMAT_VERSION);
    }
    if (section_count > 64) { /* sanity bound; real files carry <= 7 */
        return loadFail("implausible section count %u", section_count);
    }
    /* Rejected rather than clamped to UNKNOWN: a code this build has no
     * predicate for is a file from a future build, and running it under
     * Pascal's conventions is the exact silent-miscompile the field exists
     * to stop. */
    uint32_t frontend_code = flags & PSB3_FLAG_FRONTEND_MASK;
    if (!frontendKindIsValid((int)frontend_code)) {
        return loadFail("unknown frontend kind %u in header", (unsigned)frontend_code);
    }
    pf->format_version = format_ver;
    pf->vm_version = vm_ver;
    pf->flags = flags;
    pf->frontend_kind = (FrontendKind)frontend_code;
    pf->section_count = section_count;
    pf->sections = (Psb3SectionEntry*)malloc(sizeof(Psb3SectionEntry) * (section_count ? section_count : 1));
    if (!pf->sections) return loadFail("out of memory");
    for (uint32_t i = 0; i < section_count; ++i) {
        pf->sections[i].id = curU32LE(&c);
        pf->sections[i].offset = curU32LE(&c);
        pf->sections[i].length = curU32LE(&c);
    }
    if (c.error) return loadFail("truncated section directory");

    for (uint32_t i = 0; i < section_count; ++i) {
        uint64_t start = pf->sections[i].offset;
        uint64_t len = pf->sections[i].length;
        char name[5];
        if (len > 0 && (start >= pf->file_size || len > pf->file_size - start)) {
            return loadFail("%s section runs past the end of the file",
                            psb3SectionName(pf->sections[i].id, name));
        }
        uint64_t end = start + len;
        for (uint32_t j = i + 1; j < section_count; ++j) {
            uint64_t ostart = pf->sections[j].offset;
            uint64_t oend = ostart + (uint64_t)pf->sections[j].length;
            if (start < oend && ostart < end) {
                char other[5];
                return loadFail("%s and %s sections overlap",
                                psb3SectionName(pf->sections[i].id, name),
                                psb3SectionName(pf->sections[j].id, other));
            }
        }
    }
    return true;
}

static bool psb3FindSection(const Psb3File* pf, uint32_t id, Cursor* out) {
    for (uint32_t i = 0; i < pf->section_count; ++i) {
        if (pf->sections[i].id == id) {
            curInit(out, pf->file_data + pf->sections[i].offset, pf->sections[i].length);
            return true;
        }
    }
    return false;
}

static bool psb3Load(const char* path, Psb3File* pf) {
    memset(pf, 0, sizeof(*pf));
    FILE* f = fopen(path, "rb");
    if (!f) return loadFail("cannot open: %s", strerror(errno));
    pf->file_data = (uint8_t*)pscalReadTextStream(f, &pf->file_size);
    int read_error = errno;
    fclose(f);
    if (!pf->file_data) return loadFail("cannot read: %s", strerror(read_error));
    if (!psb3ParseHeader(pf)) {
        psb3FileFree(pf);
        return false;
    }
    return true;
}

/* As psb3Load, from bytes already in memory (copied: the Psb3File owns its
 * buffer). A bundled executable's program comes this way (core/bundle.c). */
static bool psb3LoadMemory(const void* data, size_t size, Psb3File* pf) {
    memset(pf, 0, sizeof(*pf));
    pf->file_data = (uint8_t*)malloc(size > 0 ? size : 1);
    if (!pf->file_data) return loadFail("out of memory");
    if (size > 0) memcpy(pf->file_data, data, size);
    pf->file_size = size;
    if (!psb3ParseHeader(pf)) {
        psb3FileFree(pf);
        return false;
    }
    return true;
}

static bool psb3ReadChunk(const Psb3File* pf, BytecodeChunk* chunk) {
    chunk->version = pf->vm_version;
    /* Overwrites what initBytecodeChunk() stamped from the *loading* process's
     * frontend: the file's own record is what governs, which is the whole
     * point for a host like pscalvm that has no frontend of its own. */
    chunk->frontend_kind = pf->frontend_kind;
    {
        uint32_t enum_code = (pf->flags & PSB3_FLAG_PACKENUM_MASK) >> PSB3_FLAG_PACKENUM_SHIFT;
        pscalLexerSetRuntimeLayout((pf->flags & PSB3_FLAG_PACKED_SETS) != 0,
                                   enum_code == 1 ? 1 : (enum_code == 2 ? 2 : 4));
    }
    chunk->code = NULL;
    chunk->lines = NULL;
    chunk->file_spans = NULL;
    chunk->file_span_count = 0;
    chunk->emit_file = NULL;
    chunk->constants = NULL;
    chunk->builtin_lowercase_indices = NULL;
    chunk->builtin_resolved_ids = NULL;
    chunk->cache_count = 0;
    chunk->caches = NULL;
    chunk->field_hints = NULL;
    chunk->field_hint_count = 0;

    Cursor code_c, lines_c, const_c, bmap_c, procs_c, types_c;
    static const uint32_t required[] = {
        PSB3_SEC_CODE, PSB3_SEC_LINE, PSB3_SEC_CONS, PSB3_SEC_BMAP, PSB3_SEC_PROC, PSB3_SEC_TYPE
    };
    Cursor* cursors[] = { &code_c, &lines_c, &const_c, &bmap_c, &procs_c, &types_c };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); ++i) {
        if (!psb3FindSection(pf, required[i], cursors[i])) {
            char name[5];
            return loadFail("no %s section", psb3SectionName(required[i], name));
        }
    }

    g_loadDetail[0] = '\0';
    int read_consts = 0;
    const char* failed = NULL;
    const Cursor* at = NULL;
    if (!readCodeSection(&code_c, chunk)) { failed = "CODE"; at = &code_c; }
    else if (!readLinesSection(&lines_c, chunk)) { failed = "LINE"; at = &lines_c; }
    else if (!readConstSection(&const_c, chunk, &read_consts)) { failed = "CONS"; at = &const_c; }
    else if (!readBmapSection(&bmap_c, chunk)) { failed = "BMAP"; at = &bmap_c; }
    else if (!readProcsSection(&procs_c, chunk)) { failed = "PROC"; at = &procs_c; }
    else if (!readTypesSection(&types_c)) { failed = "TYPE"; at = &types_c; }
    Cursor gvar_c;
    if (!failed && psb3FindSection(pf, PSB3_SEC_GVAR, &gvar_c) && !readGlobalVarsSection(&gvar_c)) {
        failed = "GVAR"; at = &gvar_c;
    }
    if (!failed) {
        Cursor file_c;
        if (psb3FindSection(pf, PSB3_SEC_FILE, &file_c)) readFileSection(&file_c, chunk);
        return true;
    }

    resetChunk(chunk, read_consts);
    if (at->too_deep) {
        return loadFail("%s section%s%s: nested more than %d levels deep at byte %zu of %zu", failed,
                        g_loadDetail[0] ? ", " : "", g_loadDetail, CACHE_MAX_NESTING,
                        at->pos, at->size);
    }
    return loadFail("%s section%s%s: %s at byte %zu of %zu", failed,
                    g_loadDetail[0] ? ", " : "", g_loadDetail,
                    at->error ? "read past the end of the section" : "malformed data",
                    at->pos, at->size);
}

static bool psb3VerificationSkipped(const Psb3File* pf) {
    (void)pf; // no per-file skip mechanism; see the PSB3_FLAG_TRUSTED_SKIP_VERIFY removal note above
    const char* env = getenv("PSCAL_VM_SKIP_VERIFY");
    return env && env[0] && env[0] != '0';
}

static bool psb3ReadMeta(const Psb3File* pf, MetaSection* meta) {
    Cursor meta_c;
    if (!psb3FindSection(pf, PSB3_SEC_META, &meta_c)) return false;
    return readMetaSection(&meta_c, meta);
}

/* Shared writer for both the bytecode cache (include_meta=true: embeds
 * source path + integrity hashes, cache-only) and explicit .bc files and
 * bundles (include_meta=false: no local-path leakage in distributable
 * artifacts, so of the modules only the file names). */
static bool psb3Write(FILE* f, const BytecodeChunk* chunk,
                      const char* source_path,
                      uint64_t source_hash, uint64_t combined_hash,
                      bool include_meta) {
    ByteBuf code_buf, lines_buf, const_buf, bmap_buf, procs_buf, types_buf, meta_buf, file_buf, gvar_buf;
    bufInit(&code_buf); bufInit(&lines_buf); bufInit(&const_buf);
    bufInit(&bmap_buf); bufInit(&procs_buf); bufInit(&types_buf); bufInit(&meta_buf);
    bufInit(&file_buf); bufInit(&gvar_buf);

    uint32_t prev_version = g_astCacheVersion;
    g_astCacheVersion = chunk->version;
    g_saveUnstorableType = TYPE_UNKNOWN;
    writeCodeSection(&code_buf, chunk);
    writeLinesSection(&lines_buf, chunk);
    bool consts_ok = writeConstSection(&const_buf, chunk);
    writeBmapSection(&bmap_buf, chunk);
    bool procs_ok = writeProcsSection(&procs_buf);
    writeTypesSection(&types_buf);
    int gvar_count = writeGlobalVarsSection(&gvar_buf);
    g_astCacheVersion = prev_version;
    if (include_meta) {
        writeMetaSection(&meta_buf, source_path, source_hash, combined_hash);
    }
    if (chunk->file_span_count > 0) writeFileSection(&file_buf, chunk, !include_meta);

    struct { uint32_t id; ByteBuf* buf; } sections[9];
    int n = 0;
    sections[n].id = PSB3_SEC_CODE; sections[n++].buf = &code_buf;
    sections[n].id = PSB3_SEC_LINE; sections[n++].buf = &lines_buf;
    sections[n].id = PSB3_SEC_CONS; sections[n++].buf = &const_buf;
    sections[n].id = PSB3_SEC_BMAP; sections[n++].buf = &bmap_buf;
    sections[n].id = PSB3_SEC_PROC; sections[n++].buf = &procs_buf;
    sections[n].id = PSB3_SEC_TYPE; sections[n++].buf = &types_buf;
    if (gvar_count > 0) {
        sections[n].id = PSB3_SEC_GVAR; sections[n++].buf = &gvar_buf;
    }
    if (include_meta) {
        sections[n].id = PSB3_SEC_META; sections[n++].buf = &meta_buf;
    }
    if (chunk->file_span_count > 0) {
        sections[n].id = PSB3_SEC_FILE; sections[n++].buf = &file_buf;
    }

    ByteBuf header;
    bufInit(&header);
    bufU32LE(&header, PSB3_MAGIC);
    bufU16LE(&header, (uint16_t)PSB3_FORMAT_VERSION);
    bufU16LE(&header, (uint16_t)chunk->version);
    /* The chunk's own record, not frontendGetKind(): a chunk can be written
     * by a process whose pushed kind has since changed (and pscalasm builds
     * chunks with no frontend at all while pushing Pascal). */
    {
        uint32_t header_flags = (uint32_t)chunk->frontend_kind & PSB3_FLAG_FRONTEND_MASK;
        if (pscalLexerPackedSets()) header_flags |= PSB3_FLAG_PACKED_SETS;
        int pack_enum = pscalLexerPackEnum();
        uint32_t enum_code = pack_enum == 1 ? 1u : (pack_enum == 2 ? 2u : 0u);
        header_flags |= enum_code << PSB3_FLAG_PACKENUM_SHIFT;
        bufU32LE(&header, header_flags);
    }
    bufU32LE(&header, (uint32_t)n);

    size_t dir_entry_size = 12;
    size_t running_offset = header.len + (size_t)n * dir_entry_size;
    running_offset = (running_offset + (PSB3_SECTION_ALIGN - 1)) & ~((size_t)PSB3_SECTION_ALIGN - 1);

    uint32_t offsets[9];
    for (int i = 0; i < n; ++i) {
        offsets[i] = (uint32_t)running_offset;
        running_offset += sections[i].buf->len;
        running_offset = (running_offset + (PSB3_SECTION_ALIGN - 1)) & ~((size_t)PSB3_SECTION_ALIGN - 1);
    }

    ByteBuf directory;
    bufInit(&directory);
    for (int i = 0; i < n; ++i) {
        bufU32LE(&directory, sections[i].id);
        bufU32LE(&directory, offsets[i]);
        bufU32LE(&directory, (uint32_t)sections[i].buf->len);
    }

    bool ok = consts_ok && procs_ok;
    if (ok && fwrite(header.data, 1, header.len, f) != header.len) ok = false;
    if (ok && fwrite(directory.data, 1, directory.len, f) != directory.len) ok = false;

    size_t written = header.len + directory.len;
    static const uint8_t zeros[PSB3_SECTION_ALIGN] = {0};
    for (int i = 0; ok && i < n; ++i) {
        while (written < offsets[i]) {
            size_t pad = offsets[i] - written;
            size_t chunklen = pad < PSB3_SECTION_ALIGN ? pad : PSB3_SECTION_ALIGN;
            if (fwrite(zeros, 1, chunklen, f) != chunklen) { ok = false; break; }
            written += chunklen;
        }
        if (!ok) break;
        if (sections[i].buf->len > 0 &&
            fwrite(sections[i].buf->data, 1, sections[i].buf->len, f) != sections[i].buf->len) {
            ok = false;
            break;
        }
        written += sections[i].buf->len;
        size_t aligned = (written + (PSB3_SECTION_ALIGN - 1)) & ~((size_t)PSB3_SECTION_ALIGN - 1);
        while (written < aligned) {
            size_t pad = aligned - written;
            size_t chunklen = pad < PSB3_SECTION_ALIGN ? pad : PSB3_SECTION_ALIGN;
            if (fwrite(zeros, 1, chunklen, f) != chunklen) { ok = false; break; }
            written += chunklen;
        }
    }

    bufFree(&code_buf); bufFree(&lines_buf); bufFree(&const_buf);
    bufFree(&bmap_buf); bufFree(&procs_buf); bufFree(&types_buf); bufFree(&meta_buf); bufFree(&file_buf); bufFree(&gvar_buf);
    bufFree(&header); bufFree(&directory);
    return ok;
}

/* `sh /dev/stdin` or `pascal /dev/stdin` on a pipe: hashing would take the source from the
 * compiler, and every such program would hash alike. Only a file has contents to key on. */
static bool cacheSourceIsFile(const char* source_path) {
#if defined(PSCAL_TARGET_IOS)
    /* A command's own descriptors, which this file's stat and fopen would take for the host's. */
    if (vprocPathNamedFd(source_path) >= 0) {
        return false;
    }
#endif
    struct stat st;
    return source_path && stat(source_path, &st) == 0 && S_ISREG(st.st_mode);
}

bool loadBytecodeFromCache(const char* source_path,
                           const char* compiler_id,
                           const char* frontend_path,
                           const char** dependencies,
                           int dep_count,
                           BytecodeChunk* chunk) {
    g_loadError[0] = '\0';
    if (!chunk || chunk->count > 0) {
        // By design (f844805): the Pascal frontend compiles used units into
        // the chunk while parsing, and a cached chunk cannot replace them.
        return loadFail("the chunk already holds bytecode (units compiled while parsing)");
    }

    if (!cacheSourceIsFile(source_path)) {
        return loadFail("the source %s is not a file", source_path ? source_path : "(none)");
    }

    char safe_id[32];
    char* dir = ensureCacheDirectory(compiler_id, safe_id, sizeof(safe_id));
    if (!dir) return loadFail("no usable cache directory under $HOME/" CACHE_ROOT "/" CACHE_DIR);

    uint64_t source_hash = 0;
    if (!computeSourceHash(source_path, true, &source_hash)) {
        free(dir);
        return loadFail("cannot read the source %s", source_path);
    }
    source_hash = hashWithDependencies(source_hash, dependencies, dep_count);

    char* cache_path = cacheEntryPath(dir, safe_id, source_path);
    if (!cache_path) {
        free(dir);
        return loadFail("out of memory");
    }

    char* resolved_frontend = NULL;
    const char* frontend_for_cache = NULL;
    if (frontend_path && frontend_path[0]) {
        struct stat frontend_stat;
        if (stat(frontend_path, &frontend_stat) == 0) {
            frontend_for_cache = frontend_path;
        } else {
            resolved_frontend = resolveExecutablePath(frontend_path);
            if (resolved_frontend) {
                frontend_for_cache = resolved_frontend;
            }
        }
    }
    /* If we cannot resolve the frontend path, avoid using potentially stale
     * cached bytecode that was produced by a different binary (common when
     * in-process tool runners set argv[0] to just the tool name). */
    if (frontend_path && frontend_path[0] && !frontend_for_cache) {
        free(cache_path);
        free(dir);
        return loadFail("cannot find the frontend binary %s to check the cache against", frontend_path);
    }

    bool ok = false;
    bool abort_all = false;
    const char* strict_env = getenv("PSCAL_STRICT_VM");
    bool strict = strict_env && strict_env[0] != '\0';
    uint32_t vm_ver = pscal_vm_version();

    struct stat entry_stat;
    bool have_entry = stat(cache_path, &entry_stat) == 0;
    if (!have_entry) {
        loadFail("no cache entry for this source");
    }

    // Each check below that rejects the entry breaks out of this block (and
    // most delete the entry, which the recompile then rewrites).
    do {
        if (!have_entry) break;

        /*
         * Rely on the source hash recorded in the entry's META section to
         * validate the script contents. Tools like shellbench rewrite
         * temporary scripts for each run, so their file modification times are
         * always newer than any cached bytecode. Ignoring the source mtime
         * allows those callers to benefit from caching while still invalidating
         * entries when the frontend binary changes.
         */
        const char* stale = frontend_for_cache ? cacheStaleness(cache_path, frontend_for_cache) : NULL;
        if (stale) {
            loadFail("%s: the frontend binary %s %s", cache_path, frontend_for_cache, stale);
            unlink(cache_path);
            break;
        }

        for (int dep_idx = 0; dependencies && dep_idx < dep_count && !stale; ++dep_idx) {
            stale = cacheStaleness(cache_path, dependencies[dep_idx]);
            if (stale) {
                loadFail("%s: the dependency %s %s", cache_path, dependencies[dep_idx], stale);
            }
        }
        if (stale) {
            unlink(cache_path);
            break;
        }

        Psb3File pf;
        if (!psb3Load(cache_path, &pf)) {
            prefixLoadError(cache_path);
            unlink(cache_path);
            break;
        }

        uint32_t ver = pf.vm_version;
        if (ver > vm_ver) {
            if (strict) {
                fprintf(stderr,
                        "Cached bytecode requires VM version %u but current VM version is %u\n",
                        ver, vm_ver);
                loadFail("%s: requires VM version %u, this VM is version %u", cache_path, ver, vm_ver);
                psb3FileFree(&pf);
                abort_all = true;
                break;
            } else {
                fprintf(stderr,
                        "Warning: cached bytecode targets VM version %u but running version is %u\n",
                        ver, vm_ver);
            }
        }

        MetaSection meta;
        if (!psb3ReadMeta(&pf, &meta)) {
            loadFail("%s: no readable META section", cache_path);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }

        if (meta.build != thisBuild()) {
            loadFail("%s: written by another build", cache_path);
            free(meta.source_path);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }

        if (meta.source_hash != source_hash) {
            loadFail("%s: written for different source contents", cache_path);
            free(meta.source_path);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }

        if (!verifySourcePathString(meta.source_path, source_path, strict)) {
            loadFail("%s: written for %s", cache_path, meta.source_path ? meta.source_path : "another path");
            free(meta.source_path);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }
        free(meta.source_path);

        // Header and META parsed, so this file came from the current writer:
        // a body the reader cannot parse is a writer/reader mismatch, never a
        // stale entry. Say so rather than silently recompiling every run.
        if (!psb3ReadChunk(&pf, chunk)) {
            prefixLoadError(cache_path);
            fprintf(stderr, "Warning: rejecting unreadable cached bytecode %s\n", g_loadError);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }

        uint64_t computed_combined = computeCombinedHash(source_hash, chunk);
        if (computed_combined != meta.combined_hash) {
            loadFail("%s: the chunk does not match its integrity hash", cache_path);
            resetChunk(chunk, chunk->constants_count);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }

        // VM 2.0 Phase 2b (plan §5.7): the load-time link step must run
        // before verification -- see bytecode_link.c's module comment for
        // why. Runs unconditionally, even when verification itself is
        // skipped for a trusted chunk, since linking is a functional
        // necessity (GET_GSLOT/SET_GSLOT are not executable without it),
        // not a safety-only step.
        char link_err[256];
        if (!pscalLinkGlobalSlots(chunk, link_err, sizeof(link_err))) {
            fprintf(stderr, "Warning: rejecting cached bytecode %s: %s\n", cache_path, link_err);
            loadFail("%s: %s", cache_path, link_err);
            resetChunk(chunk, chunk->constants_count);
            psb3FileFree(&pf);
            unlink(cache_path);
            break;
        }

        if (!psb3VerificationSkipped(&pf)) {
            char verify_err[256];
            if (!pscalVerifyBytecodeChunk(chunk, procedure_table, verify_err, sizeof(verify_err))) {
                fprintf(stderr, "Warning: rejecting corrupt cached bytecode %s: %s\n",
                        cache_path, verify_err);
                loadFail("%s: %s", cache_path, verify_err);
                resetChunk(chunk, chunk->constants_count);
                psb3FileFree(&pf);
                unlink(cache_path);
                break;
            }
        }

        psb3FileFree(&pf);

        restoreProcedureConstructorAliases(procedure_table);

        g_loadError[0] = '\0';
        ok = true;
    } while (0);

    if (resolved_frontend) free(resolved_frontend);
    free(cache_path);
    free(dir);

    if (!ok || abort_all) {
        resetChunk(chunk, chunk->constants_count);
    }
    if (abort_all) {
        return false;
    }
    return ok;
}

static bool loadBytecodeFromPsb3(const char* file_path, Psb3File* loaded, BytecodeChunk* chunk);

// Reports every failure on stderr itself, with the reason, so callers need
// not add their own line.
bool loadBytecodeFromFile(const char* file_path, BytecodeChunk* chunk) {
    g_loadError[0] = '\0';
    Psb3File pf;
    if (!psb3Load(file_path, &pf)) {
        fprintf(stderr, "Failed to load bytecode from %s: %s\n", file_path, g_loadError);
        return false;
    }
    return loadBytecodeFromPsb3(file_path, &pf, chunk);
}

bool loadBytecodeFromMemory(const void* data, size_t size, const char* label, BytecodeChunk* chunk) {
    g_loadError[0] = '\0';
    if (!label) label = "<memory>";
    Psb3File pf;
    if (!psb3LoadMemory(data, size, &pf)) {
        fprintf(stderr, "Failed to load bytecode from %s: %s\n", label, g_loadError);
        return false;
    }
    return loadBytecodeFromPsb3(label, &pf, chunk);
}

/* The rest of loadBytecodeFromFile(), for a container already read and
 * parsed: version check, read, link, verify. Frees *loaded. */
static bool loadBytecodeFromPsb3(const char* file_path, Psb3File* loaded, BytecodeChunk* chunk) {
    Psb3File pf = *loaded;

    const char* strict_env = getenv("PSCAL_STRICT_VM");
    bool strict = strict_env && strict_env[0] != '\0';
    uint32_t vm_ver = pscal_vm_version();
    if (pf.vm_version > vm_ver) {
        if (strict) {
            fprintf(stderr,
                    "Bytecode requires VM version %u but this VM only supports version %u\n",
                    pf.vm_version, vm_ver);
            loadFail("requires VM version %u, this VM is version %u", (unsigned)pf.vm_version, vm_ver);
            psb3FileFree(&pf);
            return false;
        }
        fprintf(stderr,
                "Warning: bytecode targets VM version %u but running version is %u\n",
                pf.vm_version, vm_ver);
    }

    bool ok = psb3ReadChunk(&pf, chunk);
    if (!ok) {
        fprintf(stderr, "Failed to load bytecode from %s: %s\n", file_path, g_loadError);
    }

    // VM 2.0 Phase 2b (plan §5.7): link before verify -- see
    // bytecode_link.c's module comment and the loadBytecodeFromCache()
    // comment above for the same ordering rationale.
    if (ok) {
        char link_err[256];
        if (!pscalLinkGlobalSlots(chunk, link_err, sizeof(link_err))) {
            fprintf(stderr, "Failed to load bytecode from %s: %s\n", file_path, link_err);
            loadFail("%s", link_err);
            resetChunk(chunk, chunk->constants_count);
            ok = false;
        }
    }

    if (ok && !psb3VerificationSkipped(&pf)) {
        char verify_err[256];
        if (!pscalVerifyBytecodeChunk(chunk, procedure_table, verify_err, sizeof(verify_err))) {
            fprintf(stderr, "Failed to load bytecode from %s: %s\n", file_path, verify_err);
            loadFail("%s", verify_err);
            resetChunk(chunk, chunk->constants_count);
            ok = false;
        }
    }

    psb3FileFree(&pf);

    if (ok) {
        restoreProcedureConstructorAliases(procedure_table);
    } else {
        initBytecodeChunk(chunk);
    }
    return ok;
}

bool loadBytecodeFromFileUnlinked(const char* file_path, BytecodeChunk* chunk) {
    g_loadError[0] = '\0';
    Psb3File pf;
    if (!psb3Load(file_path, &pf)) {
        return false;
    }

    bool ok = psb3ReadChunk(&pf, chunk);
    psb3FileFree(&pf);

    if (!ok) {
        initBytecodeChunk(chunk);
    }
    return ok;
}

void saveBytecodeToCache(const char* source_path, const char* compiler_id, const BytecodeChunk* chunk) {
    saveBytecodeToCacheWithDependencies(source_path, compiler_id, NULL, 0, chunk);
}

void saveBytecodeToCacheWithDependencies(const char* source_path,
                                         const char* compiler_id,
                                         const char** dependencies,
                                         int dep_count,
                                         const BytecodeChunk* chunk) {
    if (!chunk || !cacheSourceIsFile(source_path)) return;

    uint64_t source_hash = 0, combined_hash = 0;
    if (!computeSourceHash(source_path, true, &source_hash)) {
        return;
    }
    source_hash = hashWithDependencies(source_hash, dependencies, dep_count);
    combined_hash = computeCombinedHash(source_hash, chunk);

    char safe_id[32];
    char* dir = ensureCacheDirectory(compiler_id, safe_id, sizeof(safe_id));
    if (!dir) return;

    char* cache_path = cacheEntryPath(dir, safe_id, source_path);
    free(dir);
    if (!cache_path) return;

    // Written beside the entry and renamed over it, so a reader -- another
    // process compiling or running the same source -- sees the old entry or
    // the new one, never a partly written file. The pid and thread keep two
    // writers' temporaries apart (on iOS two writers can be one process); one a
    // crashed writer left behind is replaced.
    size_t tmp_len = strlen(cache_path) + 64;
    char* tmp_path = (char*)malloc(tmp_len);
    if (!tmp_path) {
        free(cache_path);
        return;
    }
    snprintf(tmp_path, tmp_len, "%s.tmp.%ld.%lx", cache_path, (long)getpid(), (unsigned long)(uintptr_t)pthread_self());
    // fopen, not open and fdopen: on iOS open returns a vproc slot, and fdopen took
    // that number for a host descriptor. It wrote the entry into whatever had the
    // number and then closed it, which killed the Go runtime when that was its kqueue.
    FILE* f = fopen(tmp_path, "wbx");
    if (!f && errno == EEXIST) {
        unlink(tmp_path);
        f = fopen(tmp_path, "wbx");
    }
    if (!f) {
        free(tmp_path);
        free(cache_path);
        return;
    }
    (void)chmod(tmp_path, 0600);
    bool ok = psb3Write(f, chunk, source_path, source_hash, combined_hash, true);
    if (fclose(f) != 0) ok = false;
    if (!ok || rename(tmp_path, cache_path) != 0) {
        unlink(tmp_path);
    }
    free(tmp_path);
    free(cache_path);
}

bool saveBytecodeToStream(FILE* f, const char* source_path, const BytecodeChunk* chunk) {
    if (!chunk || !f) return false;
    uint64_t source_hash = 0, combined_hash = 0;
    computeSourceHash(source_path, false, &source_hash);
    combined_hash = computeCombinedHash(source_hash, chunk);
    return psb3Write(f, chunk, source_path, source_hash, combined_hash, false);
}

bool saveBytecodeToFile(const char* file_path, const char* source_path, const BytecodeChunk* chunk) {
    if (!chunk) return false;
    FILE* f = fopen(file_path, "wb");
    if (!f) return false;
    bool ok = saveBytecodeToStream(f, source_path, chunk);
    if (fclose(f) != 0) ok = false;
    if (!ok) unlink(file_path);  // as saveBytecodeToCache: no truncated file left behind
    return ok;
}

/* ---- pruneBytecodeCache: one rule, stated in full ----
 *
 * An entry is removed when the source file its META section records no
 * longer exists. Nothing else is judged -- not age, size, or whether a path
 * looks temporary -- so `ls` on the recorded path explains every removal.
 * What the rule cannot settle is kept and counted: files that do not read
 * as an entry, entries recording no absolute path, and sources stat() cannot
 * answer for (a permission error, an unreachable mount). Only an explicit
 * --prune-cache runs this; no load or save ever does. */

/* The source path an entry's META section records (malloc'd), or NULL with
 * *why saying what the file is instead. Unlike psb3Load this reads every
 * container format up to this build's: META has been framed the same way
 * since PSB3's first format, and entries older builds left behind are
 * exactly the ones a prune has to judge. A newer format's META is not this
 * build's to interpret, so those are left alone. Reads the header, the
 * section directory and META only, never the chunk. */
static char* cacheEntrySourcePath(const char* entry_path, const char** why) {
    FILE* f = fopen(entry_path, "rb");
    if (!f) {
        *why = "cannot be opened";
        return NULL;
    }
    char* result = NULL;
    uint8_t* body = NULL;
    *why = "is not a PSB3 cache entry";
    do {
        struct stat st;
        uint8_t header[16];
        if (fstat(fileno(f), &st) != 0 || fread(header, 1, sizeof(header), f) != sizeof(header)) break;
        Cursor c;
        curInit(&c, header, sizeof(header));
        uint32_t magic = curU32LE(&c);
        uint16_t format_ver = curU16LE(&c);
        (void)curU16LE(&c); /* vm_ver */
        (void)curU32LE(&c); /* flags */
        uint32_t section_count = curU32LE(&c);
        if (magic != PSB3_MAGIC || format_ver == 0 || section_count > 64) break;
        if (format_ver > PSB3_FORMAT_VERSION) {
            *why = "was written by a newer build";
            break;
        }
        uint8_t directory[64 * 12];
        size_t directory_size = (size_t)section_count * 12;
        if (fread(directory, 1, directory_size, f) != directory_size) break;
        curInit(&c, directory, directory_size);
        bool found = false;
        uint32_t meta_offset = 0, meta_length = 0;
        for (uint32_t i = 0; i < section_count; ++i) {
            uint32_t id = curU32LE(&c);
            uint32_t offset = curU32LE(&c);
            uint32_t length = curU32LE(&c);
            if (id == PSB3_SEC_META && !found) {
                found = true;
                meta_offset = offset;
                meta_length = length;
            }
        }
        *why = "has no readable META section";
        if (!found || meta_length < 17 || meta_length > (1u << 20) ||
            (uint64_t)meta_offset + meta_length > (uint64_t)st.st_size) {
            break;
        }
        body = (uint8_t*)malloc(meta_length);
        if (!body || fseek(f, (long)meta_offset, SEEK_SET) != 0 ||
            fread(body, 1, meta_length, f) != meta_length) {
            break;
        }
        curInit(&c, body, meta_length);
        (void)curU64LE(&c); /* source hash */
        (void)curU64LE(&c); /* combined hash */
        size_t path_len = 0;
        char* path = curLenPrefixedString(&c, &path_len);
        if (!path || c.error || strlen(path) != path_len) {
            free(path);
            break;
        }
        result = path;
        *why = NULL;
    } while (0);
    free(body);
    fclose(f);
    return result;
}

int pruneBytecodeCache(FILE* out, bool verbose) {
    const char* home = getenv("HOME");
    if (!home || !home[0]) {
        fprintf(stderr, "Cannot prune the bytecode cache: HOME is not set.\n");
        return 1;
    }
    size_t dir_len = strlen(home) + 1 + strlen(CACHE_ROOT) + 1 + strlen(CACHE_DIR) + 1;
    char* dir = (char*)malloc(dir_len);
    if (!dir) {
        fprintf(stderr, "Cannot prune the bytecode cache: out of memory.\n");
        return 1;
    }
    snprintf(dir, dir_len, "%s/%s/%s", home, CACHE_ROOT, CACHE_DIR);

    DIR* d = opendir(dir);
    if (!d) {
        int err = errno;
        if (err == ENOENT) {
            fprintf(out, "No bytecode cache at %s; nothing to prune.\n", dir);
            free(dir);
            return 0;
        }
        fprintf(stderr, "Cannot read the bytecode cache %s: %s\n", dir, strerror(err));
        free(dir);
        return 1;
    }
    /* Every name first, then the removals: whether readdir() still returns
     * the remaining names while the directory is being unlinked from is
     * unspecified, and some filesystems skip some. */
    char** names = NULL;
    size_t name_count = 0, name_cap = 0;
    bool out_of_memory = false;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        if (len <= 3 || strcmp(de->d_name + len - 3, ".bc") != 0) continue;
        if (name_count == name_cap) {
            size_t new_cap = name_cap ? name_cap * 2 : 256;
            char** grown = (char**)realloc(names, new_cap * sizeof(char*));
            if (!grown) {
                out_of_memory = true;
                break;
            }
            names = grown;
            name_cap = new_cap;
        }
        if (!(names[name_count] = strdup(de->d_name))) {
            out_of_memory = true;
            break;
        }
        name_count++;
    }
    closedir(d);

    size_t entries = 0, removed = 0, unsettled = 0, failed = 0;
    for (size_t i = 0; i < name_count && !out_of_memory; ++i) {
        size_t entry_len = strlen(dir) + 1 + strlen(names[i]) + 1;
        char* entry = (char*)malloc(entry_len);
        if (!entry) {
            out_of_memory = true;
            break;
        }
        snprintf(entry, entry_len, "%s/%s", dir, names[i]);
        struct stat st;
        // Gone since the listing, or not a plain file: not an entry.
        if (lstat(entry, &st) != 0 || !S_ISREG(st.st_mode)) {
            free(entry);
            continue;
        }
        entries++;
        const char* why = NULL;
        char* source = cacheEntrySourcePath(entry, &why);
        struct stat source_stat;
        if (!source) {
            unsettled++;
            if (verbose) fprintf(out, "kept %s: it %s\n", entry, why);
        } else if (source[0] != '/') {
            unsettled++;
            if (verbose) fprintf(out, "kept %s: it records no absolute source path ('%s')\n", entry, source);
        } else if (stat(source, &source_stat) == 0) {
            // The source exists: the rule does not apply.
        } else if (errno != ENOENT && errno != ENOTDIR) {
            unsettled++;
            if (verbose) fprintf(out, "kept %s: cannot check its source %s: %s\n", entry, source, strerror(errno));
        } else if (unlink(entry) == 0) {
            removed++;
            if (verbose) fprintf(out, "removed %s: its source %s no longer exists\n", entry, source);
        } else if (errno != ENOENT) {
            failed++;
            fprintf(stderr, "Cannot remove %s: %s\n", entry, strerror(errno));
        }
        free(source);
        free(entry);
    }
    for (size_t i = 0; i < name_count; ++i) free(names[i]);
    free(names);

    if (out_of_memory) {
        fprintf(stderr, "Cannot finish pruning the bytecode cache %s: out of memory.\n", dir);
        free(dir);
        return 1;
    }
    fprintf(out, "Removed %zu of %zu bytecode cache entries in %s: their source files no longer exist.\n",
            removed, entries, dir);
    if (unsettled) {
        fprintf(out, "Kept %zu entries whose source could not be checked%s.\n", unsettled,
                verbose ? "" : " (--verbose lists them)");
    }
    free(dir);
    return failed ? 1 : 0;
}
