/* Value constructors, freeValue, makeCopyOfValue and the like are the Value representation layer: they alone use its
 * fields as they are. */

#include "utils.h"
#include "core/globals.h"
#include "core/type_registry.h"
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include "common/frontend_kind.h"
#include "common/stack_guard.h"
#include "ast/ast.h"
#include "compiler/compiler.h"
#include "compiler/bytecode.h" // isPointerSentinel
#include <stdio.h>
#include "symbol/symbol.h"
#include "types.h"
#include "backend_ast/builtin.h"
#include "common/runtime_tty.h"
#include "vm/string_sentinels.h"
#include "vm/vm.h" // vmOwnCellForWrite
#include <sys/ioctl.h> // Make sure this is included
#include <unistd.h>    // For STDOUT_FILENO
#include <sys/stat.h>  // For stat
#include <limits.h>    // For PATH_MAX
#include <stdint.h>    // For SIZE_MAX
#include <stddef.h>    // For offsetof
#include <stdatomic.h>
#include <pthread.h>
#ifdef __linux__
#include <linux/limits.h>
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#include <pscal_paths.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include "common/path_virtualization.h"

/* Also guards the whole-struct copy in copyDynamicArraySnapshotValue()
 * below, so it must be the SAME mutex the VM's replaceValueCell() takes
 * around its whole-struct `*target = replacement` publish (vm.c). Two
 * different mutexes here would let a reader's struct-copy interleave with
 * a writer's in-progress multi-word store and observe a torn dynamic-array
 * header (dims/bounds disagreeing with the data pointer). */
pthread_mutex_t dynamic_array_refcount_mutex = PTHREAD_MUTEX_INITIALIZER;

static const uint16_t kCp437ToUnicode[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
    0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
    0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
    0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0
};

int pscalWaitLockInit(pthread_mutex_t *lock) {
#if defined(PSCAL_TARGET_IOS)
    /* Darwin acts on a kill that comes just before the wait without the lock: by then another thread may hold
     * it, and what a kill runs must not unlock it for that one. */
    pthread_mutexattr_t kind;
    pthread_mutexattr_init(&kind);
    pthread_mutexattr_settype(&kind, PTHREAD_MUTEX_ERRORCHECK);
    int rc = pthread_mutex_init(lock, &kind);
    pthread_mutexattr_destroy(&kind);
    return rc;
#else
    return pthread_mutex_init(lock, NULL);
#endif
}

#if defined(PSCAL_TARGET_IOS)
static void pscalUnlockAtKill(void *lock) {
    (void)pthread_mutex_unlock((pthread_mutex_t *)lock);
}
#endif

int pscalCondWait(pthread_cond_t *cond, pthread_mutex_t *lock, const struct timespec *deadline) {
    int rc;
#if defined(PSCAL_TARGET_IOS)
    /* Darwin can lose a kill that comes right behind a wake-up (about 3 of 1,000): the thread waits on, and no
     * other kill, signal or wake-up reaches it any more. At its next wait it hears of it, so none is endless. */
    const bool endless = !deadline;
    struct timespec look_again;
    if (endless) {
        clock_gettime(CLOCK_REALTIME, &look_again);
        look_again.tv_sec += 1;
        deadline = &look_again;
    }
    pthread_cleanup_push(pscalUnlockAtKill, lock);
#endif
    rc = deadline ? pthread_cond_timedwait(cond, lock, deadline) : pthread_cond_wait(cond, lock);
#if defined(PSCAL_TARGET_IOS)
    pthread_cleanup_pop(0);
    if (endless && rc == ETIMEDOUT) {
        rc = 0;
    }
#endif
    return rc;
}

#ifdef SUPPRESS_EXIT
static PSCAL_PER_THREAD struct VM_s *t_running_vm = NULL;
static PSCAL_PER_THREAD struct VM_s *t_stopped_vm = NULL;
static PSCAL_PER_THREAD bool t_run_failed = false;

struct VM_s *pscalRunOnVm(struct VM_s *vm) {
    struct VM_s *previous = t_running_vm;
    t_running_vm = vm;
    t_stopped_vm = NULL;
    return previous;
}

struct VM_s *pscalRunVm(void) {
    return t_running_vm;
}

void pscalRunFail(void) {
    if (t_running_vm) {
        t_stopped_vm = t_running_vm;
        vmStopAfterError(t_running_vm);
    } else {
        t_run_failed = true;
    }
}

bool pscalRunStopped(const struct VM_s *vm) {
    return vm && vm == t_stopped_vm;
}

bool pscalRunFailed(void) {
    bool failed = t_run_failed;
    t_run_failed = false;
    return failed;
}
#endif

char *pscalReadTextWith(ssize_t (*get)(void *from, char *into, size_t room), void *from, size_t *length) {
    /* To the end and not by its size: a program can come from a pipe, and a folder has one too. */
    size_t capacity = 16384, used = 0;
    ssize_t got = 0;
    char *text = (char *)malloc(capacity);
    while (text && (got = get(from, text + used, capacity - used - 1)) > 0) {
        used += (size_t)got;
        if (used + 1 < capacity) continue;
        char *grown = capacity <= SIZE_MAX / 2 ? (char *)realloc(text, capacity * 2) : NULL;
        if (!grown) free(text);
        text = grown;
        capacity *= 2;
    }
    if (!text) {
        errno = ENOMEM;
        return NULL;
    }
    if (got < 0) {
        int error = errno;
        free(text);
        errno = error ? error : EIO;
        return NULL;
    }
    text[used] = '\0';
    if (length) *length = used;
    return text;
}

static ssize_t readFromStream(void *from, char *into, size_t room) {
    size_t got = fread(into, 1, room, (FILE *)from);
    return got == 0 && ferror((FILE *)from) ? -1 : (ssize_t)got;
}

char *pscalReadTextStream(FILE *stream, size_t *length) {
    return pscalReadTextWith(readFromStream, stream, length);
}

char *pscalReadTextFile(const char *path, size_t *length) {
    if (!path || !*path) {
        errno = ENOENT;
        return NULL;
    }
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    char *text = pscalReadTextStream(file, length);
    int error = errno;
    fclose(file);
    errno = error;
    return text;
}

size_t encodeUtf8Codepoint(uint32_t codepoint, char out[5]) {
    if (!out) {
        return 0;
    }
    if (codepoint > UNICODE_MAX || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
        codepoint = 0xFFFD;
    }

    if (codepoint <= 0x7F) {
        out[0] = (char)codepoint;
        out[1] = '\0';
        return 1;
    }
    if (codepoint <= 0x7FF) {
        out[0] = (char)(0xC0 | (codepoint >> 6));
        out[1] = (char)(0x80 | (codepoint & 0x3F));
        out[2] = '\0';
        return 2;
    }
    if (codepoint <= 0xFFFF) {
        out[0] = (char)(0xE0 | (codepoint >> 12));
        out[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        out[2] = (char)(0x80 | (codepoint & 0x3F));
        out[3] = '\0';
        return 3;
    }

    out[0] = (char)(0xF0 | (codepoint >> 18));
    out[1] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
    out[3] = (char)(0x80 | (codepoint & 0x3F));
    out[4] = '\0';
    return 4;
}

size_t encodePascalCharUtf8(int value, char out[5]) {
    uint32_t codepoint = 0;
    if (value < 0) {
        codepoint = 0xFFFD;
    } else if (value <= 0x7F) {
        codepoint = (uint32_t)value;
    } else if (value <= 0xFF) {
        codepoint = kCp437ToUnicode[(unsigned int)value - 0x80u];
    } else {
        codepoint = 0xFFFD;
    }
    return encodeUtf8Codepoint(codepoint, out);
}

bool isValidUtf8Bytes(const char *text, size_t len) {
    size_t i = 0;
    if (!text) {
        return true;
    }
    while (i < len) {
        unsigned char c = (unsigned char)text[i];
        size_t remaining = len - i;
        if (c <= 0x7F) {
            i++;
            continue;
        }

        if (c >= 0xC2 && c <= 0xDF) {
            if (remaining < 2) return false;
            if (((unsigned char)text[i + 1] & 0xC0) != 0x80) return false;
            i += 2;
            continue;
        }

        if (c == 0xE0) {
            if (remaining < 3) return false;
            if ((unsigned char)text[i + 1] < 0xA0 || (unsigned char)text[i + 1] > 0xBF) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
            continue;
        }
        if (c >= 0xE1 && c <= 0xEC) {
            if (remaining < 3) return false;
            if (((unsigned char)text[i + 1] & 0xC0) != 0x80) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
            continue;
        }
        if (c == 0xED) {
            if (remaining < 3) return false;
            if ((unsigned char)text[i + 1] < 0x80 || (unsigned char)text[i + 1] > 0x9F) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
            continue;
        }
        if (c >= 0xEE && c <= 0xEF) {
            if (remaining < 3) return false;
            if (((unsigned char)text[i + 1] & 0xC0) != 0x80) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
            continue;
        }

        if (c == 0xF0) {
            if (remaining < 4) return false;
            if ((unsigned char)text[i + 1] < 0x90 || (unsigned char)text[i + 1] > 0xBF) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            if (((unsigned char)text[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
            continue;
        }
        if (c >= 0xF1 && c <= 0xF3) {
            if (remaining < 4) return false;
            if (((unsigned char)text[i + 1] & 0xC0) != 0x80) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            if (((unsigned char)text[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
            continue;
        }
        if (c == 0xF4) {
            if (remaining < 4) return false;
            if ((unsigned char)text[i + 1] < 0x80 || (unsigned char)text[i + 1] > 0x8F) return false;
            if (((unsigned char)text[i + 2] & 0xC0) != 0x80) return false;
            if (((unsigned char)text[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
            continue;
        }

        return false;
    }
    return true;
}

bool decodeUtf8Codepoint(const char *text, size_t len, uint32_t *out_codepoint, size_t *out_advance) {
    if (!text || len == 0 || !out_codepoint || !out_advance) {
        return false;
    }

    unsigned char c0 = (unsigned char)text[0];
    if (c0 <= 0x7F) {
        *out_codepoint = c0;
        *out_advance = 1;
        return true;
    }

    if (c0 >= 0xC2 && c0 <= 0xDF) {
        if (len < 2) return false;
        unsigned char c1 = (unsigned char)text[1];
        if ((c1 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x1F) << 6) | (uint32_t)(c1 & 0x3F);
        *out_advance = 2;
        return true;
    }

    if (c0 == 0xE0) {
        if (len < 3) return false;
        unsigned char c1 = (unsigned char)text[1];
        unsigned char c2 = (unsigned char)text[2];
        if (c1 < 0xA0 || c1 > 0xBF || (c2 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x0F) << 12) |
                         ((uint32_t)(c1 & 0x3F) << 6) |
                         (uint32_t)(c2 & 0x3F);
        *out_advance = 3;
        return true;
    }

    if ((c0 >= 0xE1 && c0 <= 0xEC) || (c0 >= 0xEE && c0 <= 0xEF)) {
        if (len < 3) return false;
        unsigned char c1 = (unsigned char)text[1];
        unsigned char c2 = (unsigned char)text[2];
        if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x0F) << 12) |
                         ((uint32_t)(c1 & 0x3F) << 6) |
                         (uint32_t)(c2 & 0x3F);
        *out_advance = 3;
        return true;
    }

    if (c0 == 0xED) {
        if (len < 3) return false;
        unsigned char c1 = (unsigned char)text[1];
        unsigned char c2 = (unsigned char)text[2];
        if (c1 < 0x80 || c1 > 0x9F || (c2 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x0F) << 12) |
                         ((uint32_t)(c1 & 0x3F) << 6) |
                         (uint32_t)(c2 & 0x3F);
        *out_advance = 3;
        return true;
    }

    if (c0 == 0xF0) {
        if (len < 4) return false;
        unsigned char c1 = (unsigned char)text[1];
        unsigned char c2 = (unsigned char)text[2];
        unsigned char c3 = (unsigned char)text[3];
        if (c1 < 0x90 || c1 > 0xBF ||
            (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x07) << 18) |
                         ((uint32_t)(c1 & 0x3F) << 12) |
                         ((uint32_t)(c2 & 0x3F) << 6) |
                         (uint32_t)(c3 & 0x3F);
        *out_advance = 4;
        return true;
    }

    if (c0 >= 0xF1 && c0 <= 0xF3) {
        if (len < 4) return false;
        unsigned char c1 = (unsigned char)text[1];
        unsigned char c2 = (unsigned char)text[2];
        unsigned char c3 = (unsigned char)text[3];
        if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x07) << 18) |
                         ((uint32_t)(c1 & 0x3F) << 12) |
                         ((uint32_t)(c2 & 0x3F) << 6) |
                         (uint32_t)(c3 & 0x3F);
        *out_advance = 4;
        return true;
    }

    if (c0 == 0xF4) {
        if (len < 4) return false;
        unsigned char c1 = (unsigned char)text[1];
        unsigned char c2 = (unsigned char)text[2];
        unsigned char c3 = (unsigned char)text[3];
        if (c1 < 0x80 || c1 > 0x8F ||
            (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
        *out_codepoint = ((uint32_t)(c0 & 0x07) << 18) |
                         ((uint32_t)(c1 & 0x3F) << 12) |
                         ((uint32_t)(c2 & 0x3F) << 6) |
                         (uint32_t)(c3 & 0x3F);
        *out_advance = 4;
        return true;
    }

    return false;
}

/* Length of the run of ASCII bytes at the start of text[0..len): eight at a
 * time, then one at a time. Each such byte is one code point, which is what
 * decodeUtf8Codepoint says of it, so the callers below skip the run without
 * decoding it. Text is mostly ASCII, and a character index or a length used
 * to decode every byte before it, one call per byte. */
static inline size_t utf8AsciiRunLength(const char *text, size_t len) {
    size_t i = 0;
    while (i + sizeof(uint64_t) <= len) {
        uint64_t word;
        memcpy(&word, text + i, sizeof(word));
        if (word & UINT64_C(0x8080808080808080)) break;
        i += sizeof(word);
    }
    while (i < len && (unsigned char)text[i] < 0x80) i++;
    return i;
}

bool utf8IsAscii(const char *text, size_t len) {
    return !text || utf8AsciiRunLength(text, len) == len;
}

size_t utf8CodepointCount(const char *text, size_t len) {
    if (!text || len == 0) {
        return 0;
    }

    size_t count = 0;
    size_t offset = 0;
    while (offset < len) {
        size_t run = utf8AsciiRunLength(text + offset, len - offset);
        offset += run;
        count += run;
        if (offset >= len) break;
        uint32_t codepoint = 0;
        size_t advance = 0;
        if (!decodeUtf8Codepoint(text + offset, len - offset, &codepoint, &advance)) {
            return len;
        }
        (void)codepoint;
        offset += advance;
        count++;
    }
    return count;
}

size_t utf8ByteOffsetForCodepointIndex(const char *text, size_t len, size_t index) {
    if (!text || len == 0 || index == 0) {
        return 0;
    }

    size_t offset = 0;
    size_t current = 0;
    while (offset < len && current < index) {
        size_t want = index - current;
        size_t left = len - offset;
        size_t run = utf8AsciiRunLength(text + offset, want < left ? want : left);
        offset += run;
        current += run;
        if (offset >= len || current >= index) break;
        uint32_t codepoint = 0;
        size_t advance = 0;
        if (!decodeUtf8Codepoint(text + offset, len - offset, &codepoint, &advance)) {
            return index < len ? index : len;
        }
        (void)codepoint;
        offset += advance;
        current++;
    }
    return offset;
}

bool isShellIdentifierStartCodepoint(uint32_t codepoint) {
    if (codepoint == '_') {
        return true;
    }
    if (codepoint <= 0x7F) {
        return isalpha((unsigned char)codepoint) != 0;
    }
    return codepoint <= 0x10FFFF;
}

bool isShellIdentifierContinueCodepoint(uint32_t codepoint, bool allow_hash) {
    if (codepoint == '_') {
        return true;
    }
    if (allow_hash && codepoint == '#') {
        return true;
    }
    if (codepoint <= 0x7F) {
        return isalnum((unsigned char)codepoint) != 0;
    }
    return codepoint <= 0x10FFFF;
}

bool consumeShellIdentifier(const char *text, size_t len, size_t *out_advance, bool allow_hash) {
    if (out_advance) {
        *out_advance = 0;
    }
    if (!text || len == 0) {
        return false;
    }

    uint32_t codepoint = 0;
    size_t advance = 0;
    if (!decodeUtf8Codepoint(text, len, &codepoint, &advance) ||
        !isShellIdentifierStartCodepoint(codepoint)) {
        return false;
    }

    size_t consumed = advance;
    while (consumed < len) {
        if (!decodeUtf8Codepoint(text + consumed, len - consumed, &codepoint, &advance) ||
            !isShellIdentifierContinueCodepoint(codepoint, allow_hash)) {
            break;
        }
        consumed += advance;
    }

    if (out_advance) {
        *out_advance = consumed;
    }
    return true;
}

/* Whether bytes 128..255 written by a Pascal program go out as they are.
 * Standard output and error on a terminal draw them through code page 437
 * (so a DOS-era program's box characters show, Chr(219) as a block); a file
 * the program opened, and standard output or error sent to a pipe or a
 * file, get the bytes it wrote, as Free Pascal writes them, so the text
 * reads back the same. Only asked about a byte past 127. */
bool pascalStreamTakesRawBytes(FILE *stream) {
    if (!stream || !frontendIsPascal()) return false;
    if (stream == stdout) return !pscalRuntimeStdoutIsInteractive();
    if (stream == stderr) return !pscalRuntimeStderrIsInteractive();
    return true;
}

void writePascalText(FILE *stream, const char *text, size_t len) {
    if (!stream || !text || len == 0) {
        return;
    }

    if (isValidUtf8Bytes(text, len) || pascalStreamTakesRawBytes(stream)) {
        fwrite(text, 1, len, stream);
        return;
    }

    for (size_t i = 0; i < len; i++) {
        unsigned char byte = (unsigned char)text[i];
        char utf8[5];
        size_t utf8_len = encodePascalCharUtf8((int)byte, utf8);
        fwrite(utf8, 1, utf8_len, stream);
    }
}


const char *varTypeToString(VarType type) {
    switch (type) {
        case TYPE_VOID:         return "VOID";
        case TYPE_INT32:        return "INTEGER";
        case TYPE_DOUBLE:       return "REAL";
        case TYPE_STRING:       return "STRING";
        case TYPE_UNICODE_STRING:return "UNICODESTRING";
        case TYPE_CHAR:         return "CHAR";
        case TYPE_WIDECHAR:     return "WIDECHAR";
        case TYPE_RECORD:       return "RECORD";
        case TYPE_FILE:         return "FILE";
        case TYPE_BYTE:         return "BYTE";
        case TYPE_WORD:         return "WORD";
        case TYPE_ENUM:         return "ENUM";
        case TYPE_ARRAY:        return "ARRAY";
        case TYPE_BOOLEAN:      return "BOOLEAN";
        case TYPE_MEMORYSTREAM: return "MEMORY_STREAM";
        case TYPE_SET:          return "SET";
        case TYPE_POINTER:      return "POINTER";
        case TYPE_INTERFACE:    return "INTERFACE";
        case TYPE_CLOSURE:      return "CLOSURE";
        case TYPE_INT8:         return "INT8";
        case TYPE_UINT8:        return "UINT8";
        case TYPE_INT16:        return "INT16";
        case TYPE_UINT16:       return "UINT16";
        case TYPE_UINT32:       return "UINT32";
        case TYPE_INT64:        return "INT64";
        case TYPE_UINT64:       return "UINT64";
        case TYPE_CURRENCY:     return "CURRENCY";
        case TYPE_FLOAT:        return "REAL";
        case TYPE_LONG_DOUBLE:  return "LONG_DOUBLE";
        case TYPE_NIL:          return "NIL";
        case TYPE_THREAD:       return "THREAD";
        case TYPE_TASK:         return "TASK";
        case TYPE_CHANNEL:      return "CHANNEL";
        case TYPE_MAP:          return "MAP";
        default:                return "UNKNOWN_VAR_TYPE";
    }
}

const char *builtinPascalTypeName(VarType type) {
    switch (type) {
        case TYPE_INT32:         return "integer";
        case TYPE_INT16:         return "smallint";
        case TYPE_INT8:          return "shortint";
        case TYPE_INT64:         return "int64";
        case TYPE_UINT32:        return "cardinal";
        case TYPE_UINT64:        return "uint64";
        case TYPE_CURRENCY:      return "currency";
        case TYPE_FLOAT:         return "single";
        case TYPE_DOUBLE:        return "double";
        case TYPE_LONG_DOUBLE:   return "extended";
        case TYPE_BOOLEAN:       return "boolean";
        case TYPE_STRING:        return "string";
        case TYPE_UNICODE_STRING:return "unicodestring";
        case TYPE_CHAR:          return "char";
        case TYPE_WIDECHAR:      return "widechar";
        case TYPE_BYTE:          return "byte";
        case TYPE_WORD:          return "word";
        default:                 return NULL;
    }
}

const char *tokenTypeToString(TokenType type) {
    static PSCAL_PER_THREAD char unknown_buf[32];
    switch (type) {
        case TOKEN_PROGRAM:       return "PROGRAM";
        case TOKEN_VAR:           return "VAR";
        case TOKEN_BEGIN:         return "BEGIN";
        case TOKEN_END:           return "END";
        case TOKEN_IF:            return "IF";
        case TOKEN_THEN:          return "THEN";
        case TOKEN_ELSE:          return "ELSE";
        case TOKEN_WHILE:         return "WHILE";
        case TOKEN_DO:            return "DO";
        case TOKEN_FOR:           return "FOR";
        case TOKEN_TO:            return "TO";
        case TOKEN_DOWNTO:        return "DOWNTO";
        case TOKEN_REPEAT:        return "REPEAT";
        case TOKEN_UNTIL:         return "UNTIL";
        case TOKEN_PROCEDURE:     return "PROCEDURE";
        case TOKEN_FUNCTION:      return "FUNCTION";
        case TOKEN_CONST:         return "CONST";
        case TOKEN_TYPE:          return "TYPE";
        case TOKEN_WRITE:         return "WRITE";
        case TOKEN_WRITELN:       return "WRITELN";
        case TOKEN_READ:          return "READ";
        case TOKEN_READLN:        return "READLN";
        case TOKEN_INT_DIV:       return "DIV";
        case TOKEN_MOD:           return "MOD";
        case TOKEN_RECORD:        return "RECORD";
        case TOKEN_IDENTIFIER:    return "IDENTIFIER";
        case TOKEN_INTEGER_CONST: return "INTEGER_CONST";
        case TOKEN_REAL_CONST:    return "REAL_CONST";
        case TOKEN_STRING_CONST:  return "STRING_CONST";
        case TOKEN_SEMICOLON:     return "SEMICOLON";
        case TOKEN_GREATER:       return "GREATER";
        case TOKEN_GREATER_EQUAL: return "GREATER_EQUAL";
        case TOKEN_EQUAL:         return "EQUAL";
        case TOKEN_NOT_EQUAL:     return "NOT_EQUAL";
        case TOKEN_LESS_EQUAL:    return "LESS_EQUAL";
        case TOKEN_LESS:          return "LESS";
        case TOKEN_COLON:         return "COLON";
        case TOKEN_QUESTION:      return "QUESTION";
        case TOKEN_COMMA:         return "COMMA";
        case TOKEN_PERIOD:        return "PERIOD";
        case TOKEN_ASSIGN:        return "ASSIGN";
        case TOKEN_PLUS_EQUAL:    return "PLUS_EQUAL";
        case TOKEN_MINUS_EQUAL:   return "MINUS_EQUAL";
        case TOKEN_MUL_EQUAL:     return "MUL_EQUAL";
        case TOKEN_SLASH_EQUAL:   return "SLASH_EQUAL";
        case TOKEN_PERCENT_EQUAL: return "PERCENT_EQUAL";
        case TOKEN_PLUS:          return "PLUS";
        case TOKEN_MINUS:         return "MINUS";
        case TOKEN_MUL:           return "MUL";
        case TOKEN_SLASH:         return "SLASH";
        case TOKEN_LPAREN:        return "LPAREN";
        case TOKEN_RPAREN:        return "RPAREN";
        case TOKEN_LBRACKET:      return "LBRACKET";
        case TOKEN_RBRACKET:      return "RBRACKET";
        case TOKEN_DOTDOT:        return "DOTDOT";
        case TOKEN_ARRAY:         return "ARRAY";
        case TOKEN_AS:            return "AS";
        case TOKEN_OF:            return "OF";
        case TOKEN_AND:           return "AND";
        case TOKEN_OR:            return "OR";
        case TOKEN_XOR:           return "XOR";
        case TOKEN_SHL:           return "SHL";
        case TOKEN_SHR:           return "SHR";
        case TOKEN_TRUE:          return "TRUE";
        case TOKEN_FALSE:         return "FALSE";
        case TOKEN_NOT:           return "NOT";
        case TOKEN_CASE:          return "CASE";
        case TOKEN_USES:          return "USES";
        case TOKEN_EOF:           return "EOF";
        case TOKEN_HEX_CONST:     return "HEX_CONST";
        case TOKEN_UNKNOWN:       return "UNKNOWN";
        case TOKEN_UNIT:          return "UNIT";
        case TOKEN_INTERFACE:     return "INTERFACE";
        case TOKEN_IMPLEMENTATION:return "IMPLEMENTATION";
        case TOKEN_ENUM:          return "ENUM";
        case TOKEN_INITIALIZATION:return "INITIALIZATION";
        case TOKEN_IN:            return "IN";
        case TOKEN_IS:            return "IS";
        case TOKEN_BREAK:         return "BREAK";
        case TOKEN_CONTINUE:      return "CONTINUE";
        case TOKEN_RETURN:        return "RETURN";
        case TOKEN_OUT:           return "OUT";
        case TOKEN_SET:           return "SET";
        case TOKEN_POINTER:       return "POINTER";
        case TOKEN_CARET:         return "CARET";
        case TOKEN_NIL:           return "NIL";
        case TOKEN_INLINE:       return "INLINE";
        case TOKEN_FORWARD:      return "FORWARD";
        case TOKEN_SPAWN:        return "SPAWN";
        case TOKEN_JOIN:         return "JOIN";
        case TOKEN_TRY:          return "TRY";
        case TOKEN_EXCEPT:       return "EXCEPT";
        case TOKEN_FINALLY:      return "FINALLY";
        case TOKEN_ON:           return "ON";
        case TOKEN_RAISE:        return "RAISE";
        case TOKEN_WITH:         return "WITH";
        case TOKEN_AT:           return "AT";
        case TOKEN_LABEL:        return "LABEL";
        case TOKEN_GOTO:         return "GOTO";
        default:
            // Create a small buffer to handle potentially large unknown enum values
            // Although, this function should ideally cover all defined TokenType values.
            // If an unknown value appears, it indicates a potential issue elsewhere.
            snprintf(unknown_buf, sizeof(unknown_buf), "INVALID_TOKEN (%d)", type);
            return unknown_buf;
    }
}

const char *astTypeToString(ASTNodeType type) {
    switch (type) {
        case AST_NOOP:           return "NOOP";
        case AST_PROGRAM:        return "PROGRAM";
        case AST_BLOCK:          return "BLOCK";
        case AST_CONST_DECL:     return "CONST_DECL";
        case AST_TYPE_DECL:      return "TYPE_DECL";
        case AST_VAR_DECL:       return "VAR_DECL";
        case AST_ASSIGN:         return "ASSIGN";
        case AST_BINARY_OP:      return "BINARY_OP";
        case AST_UNARY_OP:       return "UNARY_OP";
        case AST_TERNARY:        return "TERNARY";
        case AST_SEQUENCE:       return "SEQUENCE";
        case AST_NUMBER:         return "NUMBER";
        case AST_STRING:         return "STRING";
        case AST_VARIABLE:       return "VARIABLE";
        case AST_COMPOUND:       return "COMPOUND";
        case AST_IF:             return "IF";
        case AST_WHILE:          return "WHILE";
        case AST_REPEAT:         return "REPEAT";
        case AST_FOR_TO:         return "FOR_TO";
        case AST_FOR_DOWNTO:     return "FOR_DOWNTO";
        case AST_WRITELN:        return "WRITELN";
        case AST_WRITE:          return "WRITE";
        case AST_READLN:         return "READLN";
        case AST_READ:           return "READ";
        case AST_RETURN:         return "RETURN";
        case AST_EXPR_STMT:      return "EXPR_STMT";
        case AST_PROCEDURE_DECL: return "PROCEDURE_DECL";
        case AST_PROCEDURE_CALL: return "PROCEDURE_CALL";
        case AST_FUNCTION_DECL:  return "FUNCTION_DECL";
        case AST_CASE:           return "CASE";
        case AST_CASE_BRANCH:    return "CASE_BRANCH";
        case AST_RECORD_TYPE:    return "RECORD_TYPE";
        case AST_RECORD_LITERAL: return "RECORD_LITERAL";
        case AST_FIELD_ACCESS:   return "FIELD_ACCESS";
        case AST_ARRAY_TYPE:     return "ARRAY_TYPE";
        case AST_ARRAY_ACCESS:   return "ARRAY_ACCESS";
        case AST_BOOLEAN:        return "BOOLEAN";
        case AST_FORMATTED_EXPR: return "FORMATTED_EXPR";
        case AST_TYPE_REFERENCE: return "TYPE_REFERENCE";
        case AST_TYPE_IDENTIFIER:return "TYPE_IDENTIFIER";
        case AST_TYPE_ASSERT:    return "TYPE_ASSERT";
        case AST_SUBRANGE:       return "SUBRANGE";
        case AST_USES_CLAUSE:    return "USES_CLAUSE";
        case AST_IMPORT:         return "IMPORT";
        case AST_UNIT:           return "UNIT";
        case AST_MODULE:         return "MODULE";
        case AST_INTERFACE:      return "INTERFACE";
        case AST_IMPLEMENTATION: return "IMPLEMENTATION";
        case AST_INITIALIZATION: return "INITIALIZATION";
        case AST_LIST:           return "LIST";
        case AST_ENUM_TYPE:      return "TYPE_ENUM";
        case AST_ENUM_VALUE:     return "ENUM_VALUE";
        case AST_SET:            return "SET";
        case AST_ARRAY_LITERAL:  return "ARRAY_LITERAL";
        case AST_BREAK:          return "BREAK";
        case AST_CONTINUE:       return "CONTINUE";
        case AST_THREAD_SPAWN:   return "THREAD_SPAWN";
        case AST_THREAD_JOIN:    return "THREAD_JOIN";
        case AST_POINTER_TYPE:   return "POINTER_TYPE";
        case AST_PROC_PTR_TYPE:  return "PROC_PTR_TYPE";
        case AST_DEREFERENCE:    return "DEREFERENCE";
        case AST_ADDR_OF:        return "ADDR_OF";
        case AST_NIL:            return "NIL";
        case AST_NEW:            return "NEW";
        case AST_MATCH:          return "MATCH";
        case AST_MATCH_BRANCH:   return "MATCH_BRANCH";
        case AST_PATTERN_BINDING:return "PATTERN_BINDING";
        case AST_TRY:            return "TRY";
        case AST_CATCH:          return "CATCH";
        case AST_FINALLY:        return "FINALLY";
        case AST_THROW:          return "THROW";
        case AST_WITH:           return "WITH";
        case AST_LABEL_DECL:     return "LABEL_DECL";
        case AST_LABEL:          return "LABEL";
        case AST_GOTO:           return "GOTO";
        case AST_FOR_IN:         return "FOR_IN";
        default:                 return "UNKNOWN_AST_TYPE";
    }
}

// VM 2.0 Phase 4b (Docs/pscal_vm2_plan.md §5.10.4/§5.10.3): MStream already
// carried its own ad hoc refcount; this routes it through the generic
// ObjHeader mechanism instead, reusing the same struct nearly as-is.
static void mstreamDestroy(ObjHeader *header) {
    MStream *ms = (MStream *)header;
    if (ms->buffer) {
        free(ms->buffer);
        ms->buffer = NULL;
    }
    free(ms);
}

// Each boxed type registers its ObjHeader destructor on its first
// allocation. Calling pthread_once on every allocation showed up in VM
// profiles; once the registration has run, its flag makes this one load.
#define PSCAL_ENSURE_DESTRUCTOR(registered, once, fn) \
    do { \
        if (!atomic_load_explicit(&(registered), memory_order_acquire)) { \
            pthread_once(&(once), (fn)); \
        } \
    } while (0)

static pthread_once_t g_mstream_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_mstream_destructor_registered = false;
static void registerMStreamDestructor(void) {
    pscalObjRegisterDestructor(TYPE_MEMORYSTREAM, mstreamDestroy);
    atomic_store_explicit(&g_mstream_destructor_registered, true, memory_order_release);
}

MStream *createMStream(void) {
    PSCAL_ENSURE_DESTRUCTOR(g_mstream_destructor_registered, g_mstream_destructor_once, registerMStreamDestructor);
    MStream *ms = malloc(sizeof(MStream));
    if (!ms) {
        fprintf(stderr, "Memory allocation error in create_memory_stream\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&ms->header, TYPE_MEMORYSTREAM);
    ms->buffer = NULL;
    ms->size = 0;
    ms->capacity = 0;
    return ms;
}

void retainMStream(MStream* ms) {
    if (!ms) return;
    pscalObjRetain(&ms->header);
}

void releaseMStream(MStream* ms) {
    if (!ms) return;
    pscalObjRelease(&ms->header);
}

// VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1): TaskObj
// owns nothing heap-allocated beyond itself -- the pool slot it names
// (owner->threads[threadId]) is owned by the VM, not by the task handle
// (see TaskObj's comment in core/types.h for why dropping an unawaited
// task intentionally leaks the slot rather than force-joining/canceling
// from a destructor, which could block or race from an arbitrary call
// site).
static void taskObjDestroy(ObjHeader *header) {
    TaskObj *t = (TaskObj *)header;
    free(t);
}

static pthread_once_t g_task_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_task_destructor_registered = false;
static void registerTaskObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_TASK, taskObjDestroy);
    atomic_store_explicit(&g_task_destructor_registered, true, memory_order_release);
}

TaskObj *createTaskObj(int threadId, struct VM_s *owner, uint32_t generation) {
    PSCAL_ENSURE_DESTRUCTOR(g_task_destructor_registered, g_task_destructor_once, registerTaskObjDestructor);
    TaskObj *t = malloc(sizeof(TaskObj));
    if (!t) {
        fprintf(stderr, "Memory allocation error in createTaskObj\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&t->header, TYPE_TASK);
    t->threadId = threadId;
    t->owner = owner;
    t->generation = generation;
    return t;
}

Value makeTask(int threadId, struct VM_s *owner, uint32_t generation) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_TASK;
    pscalValueSetHeapPtrBits(&v, createTaskObj(threadId, owner, generation));
    return v;
}

// VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2):
// ChannelObj owns its ring buffer and every currently-buffered Value --
// unlike TaskObj (which owns nothing beyond itself), a channel that still
// has count>0 buffered items when its last reference drops must free each
// of them, or they leak silently (there is no other path back to them --
// nothing else holds a reference into the ring buffer once it's gone).
static void channelObjDestroy(ObjHeader *header) {
    ChannelObj *ch = (ChannelObj *)header;
    for (size_t i = 0; i < ch->count; i++) {
        size_t idx = (ch->head + i) % ch->capacity;
        freeValue(&ch->buf[idx]);
    }
    free(ch->buf);
    pthread_mutex_destroy(&ch->lock);
    pthread_cond_destroy(&ch->notEmpty);
    pthread_cond_destroy(&ch->notFull);
    free(ch);
}

static pthread_once_t g_channel_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_channel_destructor_registered = false;
static void registerChannelObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_CHANNEL, channelObjDestroy);
    atomic_store_explicit(&g_channel_destructor_registered, true, memory_order_release);
}

// Precondition: capacity >= 1, enforced by the ChannelCreate builtin (the
// actual system boundary where user input needs validating) -- this
// internal constructor trusts its caller rather than re-validating, per
// this codebase's usual boundary-only-validation convention. A capacity-0
// ring buffer would be a guaranteed modulo-by-zero/deadlock hazard, not
// something to silently clamp away from a lower layer.
ChannelObj *createChannelObj(size_t capacity) {
    PSCAL_ENSURE_DESTRUCTOR(g_channel_destructor_registered, g_channel_destructor_once, registerChannelObjDestructor);
    ChannelObj *ch = malloc(sizeof(ChannelObj));
    if (!ch) {
        fprintf(stderr, "Memory allocation error in createChannelObj\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&ch->header, TYPE_CHANNEL);
    pscalWaitLockInit(&ch->lock);
    pthread_cond_init(&ch->notEmpty, NULL);
    pthread_cond_init(&ch->notFull, NULL);
    // calloc checks capacity * sizeof(Value) for overflow; a capacity of
    // 2^60 used to wrap to a tiny malloc that the loop below then overran.
    ch->buf = (capacity <= SIZE_MAX / sizeof(Value)) ? calloc(capacity, sizeof(Value)) : NULL;
    if (!ch->buf) {
        fprintf(stderr, "Memory allocation error in createChannelObj\n");
        EXIT_FAILURE_HANDLER();
    }
    for (size_t i = 0; i < capacity; i++) {
        ch->buf[i] = makeNil();
    }
    ch->capacity = capacity;
    ch->count = 0;
    ch->head = 0;
    ch->closed = false;
    return ch;
}

Value makeChannel(size_t capacity) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_CHANNEL;
    pscalValueSetHeapPtrBits(&v, createChannelObj(capacity));
    return v;
}

// --------------------------------------------------------------------------
// Aether `Map[Text, T]` (decision D68): MapObj, an insertion-ordered map with
// Text keys and boxed values. See its comment in core/types.h.
// --------------------------------------------------------------------------

static void mapObjFreeContents(MapObj *m) {
    for (int i = 0; i < m->entry_count; i++) {
        MapEntry *e = &m->entries[i];
        free(e->key);
        if (e->value) {
            freeValue(e->value);
            free(e->value);
        }
    }
    free(m->entries);
    free(m->index);
    m->entries = NULL;
    m->index = NULL;
    m->entry_count = m->entry_cap = m->live_count = m->index_cap = 0;
}

static void mapObjDestroy(ObjHeader *header) {
    MapObj *m = (MapObj *)header;
    mapObjFreeContents(m);
    free(m);
}

static pthread_once_t g_map_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_map_destructor_registered = false;
static void registerMapObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_MAP, mapObjDestroy);
    atomic_store_explicit(&g_map_destructor_registered, true, memory_order_release);
}

MapObj *pscalMapObjCreate(VarType value_type) {
    PSCAL_ENSURE_DESTRUCTOR(g_map_destructor_registered, g_map_destructor_once, registerMapObjDestructor);
    MapObj *m = (MapObj *)calloc(1, sizeof(MapObj));
    if (!m) {
        fprintf(stderr, "Memory allocation error in pscalMapObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&m->header, TYPE_MAP);
    m->value_type = value_type;
    return m;
}

Value makeMap(VarType value_type) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_MAP;
    pscalValueSetHeapPtrBits(&v, pscalMapObjCreate(value_type));
    return v;
}

static uint64_t mapHashKey(const char *key, size_t len) {
    uint64_t h = 1469598103934665603ULL; /* FNV-1a */
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)key[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* Slot in m->index holding entry `pos`'s key, or the first free slot for it. */
static int mapIndexFind(const MapObj *m, const char *key, size_t len, uint64_t h, bool *found) {
    *found = false;
    if (m->index_cap == 0) return -1;
    size_t mask = (size_t)m->index_cap - 1;
    size_t slot = (size_t)h & mask;
    int firstDeleted = -1;
    for (int probes = 0; probes < m->index_cap; probes++) {
        int32_t pos = m->index[slot];
        if (pos == -1) {
            return firstDeleted >= 0 ? firstDeleted : (int)slot;
        }
        if (pos == -2) {
            if (firstDeleted < 0) firstDeleted = (int)slot;
        } else {
            const MapEntry *e = &m->entries[pos];
            if (e->hash == h && e->key_len == len && memcmp(e->key, key, len) == 0) {
                *found = true;
                return (int)slot;
            }
        }
        slot = (slot + 1) & mask;
    }
    return firstDeleted;
}

/* Rebuild entries (dropping dead ones) and the index at `cap` slots. */
static void mapRehash(MapObj *m, int cap) {
    int w = 0;
    for (int i = 0; i < m->entry_count; i++) {
        if (m->entries[i].live) {
            if (w != i) m->entries[w] = m->entries[i];
            w++;
        } else {
            free(m->entries[i].key);
            if (m->entries[i].value) {
                freeValue(m->entries[i].value);
                free(m->entries[i].value);
            }
        }
    }
    m->entry_count = w;
    int32_t *idx = (int32_t *)malloc(sizeof(int32_t) * (size_t)cap);
    if (!idx) {
        fprintf(stderr, "Memory allocation error in map rehash\n");
        EXIT_FAILURE_HANDLER();
    }
    for (int i = 0; i < cap; i++) idx[i] = -1;
    size_t mask = (size_t)cap - 1;
    for (int i = 0; i < m->entry_count; i++) {
        size_t slot = (size_t)m->entries[i].hash & mask;
        while (idx[slot] != -1) slot = (slot + 1) & mask;
        idx[slot] = i;
    }
    free(m->index);
    m->index = idx;
    m->index_cap = cap;
}

Value *pscalMapFind(const MapObj *m, const char *key, size_t len) {
    if (!m || !key) return NULL;
    bool found = false;
    int slot = mapIndexFind(m, key, len, mapHashKey(key, len), &found);
    if (!found) return NULL;
    return m->entries[m->index[slot]].value;
}

/* A stored value as Aether copies it: an array is a value, so a dynamic
 * array (shared by reference in the engine) is copied, rows included; a map
 * is shared copy-on-write; anything else copies as makeCopyOfValue does
 * (a record stays shared: records are pointer-backed in Aether). */
static Value mapNewDynamicArray(int n, VarType elemType, AST *elemDef) {
    Value v;
    if (n > 0) {
        int lo = 0, hi = n - 1;
        v = makeArrayND(1, &lo, &hi, elemType, elemDef);
    } else {
        v = makeEmptyArray(elemType, elemDef);
        ArrayObj *a = PSCAL_VALUE_PTR(v, ArrayObj);
        if (a) {
            a->dimensions = 1;
            a->lower_bounds = (int *)malloc(sizeof(int));
            a->upper_bounds = (int *)malloc(sizeof(int));
            if (a->lower_bounds) a->lower_bounds[0] = 0;
            if (a->upper_bounds) a->upper_bounds[0] = -1;
        }
    }
    ArrayObj *a = PSCAL_VALUE_PTR(v, ArrayObj);
    if (a) {
        a->is_dynamic = true;
        a->lower_bound = 0;
        a->upper_bound = n - 1;
    }
    return v;
}

Value pscalMapCopyValue(const Value *v) {
    if (!v) return makeNil();
    if (VALUE_TYPE(*v) == TYPE_MAP) {
        Value alias = *v;
        MapObj *m = PSCAL_VALUE_PTR(alias, MapObj);
        if (m) pscalObjRetain(&m->header);
        return alias;
    }
    if (VALUE_TYPE(*v) == TYPE_ARRAY) {
        ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
        if (a && a->is_dynamic && !a->is_packed && a->dimensions == 1 &&
            a->lower_bounds && a->upper_bounds) {
            int n = a->upper_bounds[0] - a->lower_bounds[0] + 1;
            if (n < 0) n = 0;
            Value out = mapNewDynamicArray(n, a->element_type, a->element_type_def);
            ArrayObj *o = PSCAL_VALUE_PTR(out, ArrayObj);
            for (int i = 0; o && o->elements && a->elements && i < n; i++) {
                freeValue(&o->elements[i]);
                o->elements[i] = pscalMapCopyValue(&a->elements[i]);
            }
            return out;
        }
    }
    return makeCopyOfValue(v);
}

/* A value read out of a map: shared, not copied (the caller's own copy
 * rules apply, as for an array element). */
Value pscalMapShareValue(const Value *v) {
    if (!v) return makeNil();
    switch (VALUE_TYPE(*v)) {
        case TYPE_MAP: {
            Value alias = *v;
            MapObj *m = PSCAL_VALUE_PTR(alias, MapObj);
            if (m) pscalObjRetain(&m->header);
            return alias;
        }
        case TYPE_ARRAY: {
            Value alias = *v;
            ArrayObj *a = PSCAL_VALUE_PTR(alias, ArrayObj);
            if (a) pscalObjRetain(&a->header);
            return alias;
        }
        default:
            return makeCopyOfValue(v);
    }
}

/* Coerce a value being stored to the map's declared value type: an Int into
 * a Real map becomes a Real, a one-character Text stays Text. */
static Value mapCoerceStored(const MapObj *m, Value v) {
    VarType want = m->value_type;
    VarType have = VALUE_TYPE(v);
    if (isRealType(want) && isIntlikeType(have) && have != TYPE_BOOLEAN && have != TYPE_CHAR) {
        Value r = makeReal(asLd(v));
        freeValue(&v);
        return r;
    }
    if (want == TYPE_INT64 && isIntlikeType(have) && have != TYPE_INT64 &&
        have != TYPE_BOOLEAN && have != TYPE_CHAR && have != TYPE_WIDECHAR) {
        Value r = makeInt64(asI64(v));
        freeValue(&v);
        return r;
    }
    if (isPascalStringType(want) && (have == TYPE_CHAR || have == TYPE_WIDECHAR)) {
        char buf[5];
        size_t n = (have == TYPE_CHAR) ? encodePascalCharUtf8(AS_CHAR(v), buf)
                                       : encodeUtf8Codepoint((uint32_t)AS_CHAR(v), buf);
        Value r = makeUnicodeStringLen(buf, n);
        freeValue(&v);
        return r;
    }
    return v;
}

void pscalMapSet(MapObj *m, const char *key, size_t len, Value value) {
    if (!m || !key) {
        freeValue(&value);
        return;
    }
    value = mapCoerceStored(m, value);
    uint64_t h = mapHashKey(key, len);
    bool found = false;
    int slot = mapIndexFind(m, key, len, h, &found);
    if (found) {
        MapEntry *e = &m->entries[m->index[slot]];
        freeValue(e->value);
        *e->value = value;
        return;
    }
    /* Grow the index at 50% load (live + dead entries share it). */
    if (m->index_cap == 0 || (m->entry_count + 1) * 2 > m->index_cap) {
        /* The rehash drops dead entries, so size for the live ones. */
        int cap = 8;
        while ((m->live_count + 1) * 2 > cap) cap *= 2;
        mapRehash(m, cap);
        slot = mapIndexFind(m, key, len, h, &found);
    }
    if (m->entry_count == m->entry_cap) {
        int ncap = m->entry_cap ? m->entry_cap * 2 : 8;
        MapEntry *grown = (MapEntry *)realloc(m->entries, sizeof(MapEntry) * (size_t)ncap);
        if (!grown) {
            fprintf(stderr, "Memory allocation error in map insert\n");
            EXIT_FAILURE_HANDLER();
        }
        m->entries = grown;
        m->entry_cap = ncap;
    }
    MapEntry *e = &m->entries[m->entry_count];
    e->key = (char *)malloc(len + 1);
    e->value = (Value *)malloc(sizeof(Value));
    if (!e->key || !e->value) {
        fprintf(stderr, "Memory allocation error in map insert\n");
        EXIT_FAILURE_HANDLER();
    }
    memcpy(e->key, key, len);
    e->key[len] = '\0';
    e->key_len = len;
    e->hash = h;
    *e->value = value;
    e->live = true;
    m->index[slot] = m->entry_count;
    m->entry_count++;
    m->live_count++;
}

bool pscalMapRemove(MapObj *m, const char *key, size_t len) {
    if (!m || !key) return false;
    bool found = false;
    int slot = mapIndexFind(m, key, len, mapHashKey(key, len), &found);
    if (!found) return false;
    MapEntry *e = &m->entries[m->index[slot]];
    e->live = false;
    freeValue(e->value);
    *e->value = makeNil();
    m->index[slot] = -2;
    m->live_count--;
    if (m->entry_count > 16 && m->entry_count - m->live_count > m->live_count) {
        int cap = 8;
        while ((m->live_count + 1) * 2 > cap) cap *= 2;
        mapRehash(m, cap);
    }
    return true;
}

MapObj *pscalMapClone(const MapObj *src) {
    MapObj *m = pscalMapObjCreate(src ? src->value_type : TYPE_UNKNOWN);
    if (!src) return m;
    for (int i = 0; i < src->entry_count; i++) {
        const MapEntry *e = &src->entries[i];
        if (!e->live) continue;
        pscalMapSet(m, e->key, e->key_len, pscalMapCopyValue(e->value));
    }
    return m;
}

/* Rounds the significant digits `dig` (count *nd, value 0.dig x 10^*point)
 * half up to `keep` digits; a carry out of the first digit moves the point. */
static void fpcRoundDigits(char *dig, int *nd, int *point, int keep) {
    if (keep >= *nd) return;
    if (keep < 0) {
        *nd = 0;
        return;
    }
    bool up = dig[keep] >= '5';
    *nd = keep;
    if (!up) return;
    int i = keep - 1;
    while (i >= 0 && dig[i] == '9') {
        dig[i] = '0';
        i--;
    }
    if (i >= 0) {
        dig[i]++;
    } else {
        /* 999 -> 1000: one more digit before the point. */
        memmove(dig + 1, dig, (size_t)keep);
        dig[0] = '1';
        (*nd)++;
        (*point)++;
    }
}

/* A double's significant digits as Free Pascal writes them: 17 (a single's
 * 10), value 0.dig x 10^point. */
static void fpcRealDigits(double d, bool is_single, char *dig, int *nd, int *point) {
    *nd = 0;
    *point = 1;
    if (d == 0.0 || !isfinite(d)) return;
    int full = is_single ? 10 : 17;
    char sci[64];
    snprintf(sci, sizeof(sci), "%.*e", full - 1, fabs(d));
    const char *p = sci;
    for (; *p && *p != 'e'; p++) {
        if (*p >= '0' && *p <= '9' && *nd < 46) dig[(*nd)++] = *p;
    }
    *point = ((*p == 'e') ? atoi(p + 1) : 0) + 1;
}

/* Rounds them half up to `keep` significant digits, as Free Pascal does:
 * when it keeps at most 15 (a single, 9), the digits are first rounded to
 * 15 (9), so 2.675, the double 2.67499999999999982..., keeps 3 as 2.68. */
static void fpcRoundSignificant(char *dig, int *nd, int *point, bool is_single, int keep) {
    int stage = is_single ? 9 : 15;
    if (keep <= stage) fpcRoundDigits(dig, nd, point, stage);
    fpcRoundDigits(dig, nd, point, keep);
}

/* Free Pascal's text for a real written without decimals: Write(x),
 * Write(x:w), Str(x, s). A sign column (' ' or '-'), one digit, the point,
 * then 16 digits for a double (9 for a single), 'E', the exponent's sign
 * and 3 exponent digits (2 for a single): ' 1.2100000000000000E+003'.
 * A width keeps as many digits as fit in it, 1 at least and the full
 * count at most, right-justified. Extended is a double here, as in Free
 * Pascal on arm64. Width < 0 means none. Returns malloc'd text. */
char *pscalFormatFpcRealScientific(long double x, bool is_single, int width) {
    int exp_digits = is_single ? 2 : 3;
    int max_digits = is_single ? 9 : 16;
    int digits = max_digits;
    if (width >= 0) {
        digits = width - (5 + exp_digits);
        if (digits < 1) digits = 1;
        if (digits > max_digits) digits = max_digits;
    }
    char body[96];
    double dv = is_single ? (double)(float)x : (double)x;
    if (isnan(dv) || isinf(dv)) {
        /* Right-justified in the width the number would take with none
         * given (24 for a double, 16 for a single), as Free Pascal writes. */
        if (width < 0) width = 5 + max_digits + exp_digits;
        snprintf(body, sizeof(body), "%s", isnan(dv) ? "Nan" : (dv < 0 ? "-Inf" : "+Inf"));
    } else {
        /* digits+1 significant digits, rounded as fpc rounds them. */
        char dig[48];
        int nd = 0, point = 1;
        fpcRealDigits(dv, is_single, dig, &nd, &point);
        fpcRoundSignificant(dig, &nd, &point, is_single, digits + 1);
        char tmp[64];
        int t = 0;
        tmp[t++] = nd > 0 ? dig[0] : '0';
        tmp[t++] = '.';
        for (int k = 1; k <= digits; k++) tmp[t++] = k < nd ? dig[k] : '0';
        tmp[t] = '\0';
        int ex = (dv == 0.0) ? 0 : point - 1;
        /* -0.0 keeps its sign, as Free Pascal writes it. */
        snprintf(body, sizeof(body), "%c%sE%c%0*d", signbit(dv) ? '-' : ' ',
                 tmp, ex < 0 ? '-' : '+', exp_digits, ex < 0 ? -ex : ex);
    }
    size_t len = strlen(body);
    size_t total = (width > 0 && (size_t)width > len) ? (size_t)width : len;
    char *out = (char *)malloc(total + 1);
    if (!out) return NULL;
    memset(out, ' ', total - len);
    memcpy(out + (total - len), body, len + 1);
    return out;
}

/* Free Pascal's Write(x:w:d): fixed notation with d decimals, right-justified
 * in w. An exact half rounds away from zero, as Free Pascal rounds it
 * (2.5:0:0 is 3, where printf's round-half-even gives 2). */
/* Free Pascal's x:width:decimals. FPC writes a Double as 17 significant
 * digits (a Single as 10) and rounds those half up to the digits the field
 * asks for; when it asks for at most 15 (a Single, 9), the digits are first
 * rounded to 15 (9). So 9.995, the double 9.99499999999999992..., prints
 * :0:2 as 10.00 and :0:15 as 9.994999999999999, and every other digit past
 * the significant ones is a zero. */
char *pscalFormatFpcRealFixedTyped(long double x, bool is_single, int width, int decimals) {
    if (decimals < 0) decimals = 0;
    /* FPC writes at most 216 decimals (1.5:4:260 has 216). */
    if (decimals > 216) decimals = 216;
    double d = (double)x;
    if (isnan(d) || isinf(d)) {
        /* x:w:d of an infinity or a NaN: Free Pascal's +Inf, -Inf or Nan,
         * right-justified in the width. */
        const char *text = isnan(d) ? "Nan" : (d < 0 ? "-Inf" : "+Inf");
        int need = snprintf(NULL, 0, "%*s", width, text);
        if (need < 0) return NULL;
        char *out = (char *)malloc((size_t)need + 1);
        if (!out) return NULL;
        snprintf(out, (size_t)need + 1, "%*s", width, text);
        return out;
    }
    if (decimals > 4000) {
        int need = snprintf(NULL, 0, "%*.*Lf", width, decimals, x);
        if (need < 0) return NULL;
        char *out = (char *)malloc((size_t)need + 1);
        if (!out) return NULL;
        snprintf(out, (size_t)need + 1, "%*.*Lf", width, decimals, x);
        return out;
    }
    bool neg = signbit(d) != 0;
    int stage = is_single ? 9 : 15;
    char dig[48];
    int nd = 0;
    int point = 1;
    if (d != 0.0) {
        fpcRealDigits(d, is_single, dig, &nd, &point);
        int wanted = point + decimals;
        if (wanted <= stage) {
            fpcRoundDigits(dig, &nd, &point, stage);
            wanted = point + decimals;
        }
        fpcRoundDigits(dig, &nd, &point, wanted);
    }
    /* Digit k of the significant digits sits at decimal position point-1-k. */
    int int_len = point > 0 ? point : 1;
    int body = int_len + (decimals > 0 ? 1 + decimals : 0) + (neg ? 1 : 0);
    if (int_len >= 39 && body > 255) {
        /* A value of 39 or more integer digits whose fixed form
         * passes 255 characters, sign included, is written as x:width, as FPC does:
         * 2^1000:1:2 is " 1.1E+301", while 1.5:4:260 stays fixed. */
        return pscalFormatFpcRealScientific(x, is_single, width);
    }
    int pad = width > body ? width - body : 0;
    char *out = (char *)malloc((size_t)(pad + body) + 1);
    if (!out) return NULL;
    int w = 0;
    for (int i = 0; i < pad; i++) out[w++] = ' ';
    if (neg) out[w++] = '-';
    for (int i = 0; i < int_len; i++) {
        int k = i - (int_len - point);
        out[w++] = (k >= 0 && k < nd) ? dig[k] : '0';
    }
    if (decimals > 0) {
        out[w++] = '.';
        for (int i = 0; i < decimals; i++) {
            int k = point + i;
            out[w++] = (k >= 0 && k < nd) ? dig[k] : '0';
        }
    }
    out[w] = '\0';
    return out;
}

char *pscalFormatFpcRealFixed(long double x, int width, int decimals) {
    return pscalFormatFpcRealFixedTyped(x, false, width, decimals);
}

/* True when text from `from` on holds only zeros and the characters a
 * formatted zero can have, so a leading '-' is dropped (-0.00 is 0.00). */
static bool fpcAllZero(const char *text) {
    for (; *text; text++) {
        if (!strchr("0.E+,", *text)) return false;
    }
    return true;
}

/* Free Pascal's DefaultFormatSettings as the number formatters see them:
 * Pascal's SysUtils hands its current values to __pas_fmt_settings before a
 * Format, FormatFloat or FloatToStrF call. Per thread; the defaults are
 * fpc's ('.', ',', '$' after the amount, '-1$' for a negative). */
typedef struct {
    char dec, thou;
    char cur[64];
    int curfmt, negfmt, curdec;
} PscalFpcFmt;
static _Thread_local PscalFpcFmt g_fpc_fmt = { '.', ',', "$", 1, 5, 2 };

void pscalFpcSetFormatSettings(char dec, char thou, const char *cur, int curfmt, int negfmt, int curdec) {
    g_fpc_fmt.dec = dec ? dec : '.';
    g_fpc_fmt.thou = thou;
    snprintf(g_fpc_fmt.cur, sizeof(g_fpc_fmt.cur), "%s", cur ? cur : "");
    g_fpc_fmt.curfmt = curfmt & 3;
    g_fpc_fmt.negfmt = (negfmt >= 0 && negfmt <= 15) ? negfmt : 5;
    g_fpc_fmt.curdec = curdec;
}

int pscalFpcCurrencyDecimals(void) {
    return g_fpc_fmt.curdec;
}

/* The C text's '.' as the decimal separator. */
static void fpcLocalizePoint(char *text) {
    if (!text || g_fpc_fmt.dec == '.') return;
    char *dot = strchr(text, '.');
    if (dot) *dot = g_fpc_fmt.dec;
}

/* Inserts the thousands separator every three digits before the decimal
 * point, which becomes the decimal separator. */
static char *fpcGroupThousands(const char *text) {
    size_t len = strlen(text);
    const char *dot = strchr(text, '.');
    size_t int_end = dot ? (size_t)(dot - text) : len;
    size_t start = (text[0] == '-') ? 1 : 0;
    size_t digits = int_end - start;
    char *out = (char *)malloc(len + digits / 3 + 2);
    if (!out) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < start; i++) out[w++] = text[i];
    for (size_t i = start; i < int_end; i++) {
        if (i > start && (int_end - i) % 3 == 0 && g_fpc_fmt.thou) out[w++] = g_fpc_fmt.thou;
        out[w++] = text[i];
    }
    memcpy(out + w, text + int_end, len - int_end + 1);
    if (dot) out[w] = g_fpc_fmt.dec;
    return out;
}

/* Free Pascal's FormatFloat(pattern, x), written from its documented and
 * observed behaviour (fpc 3.2.2, Extended = Double):
 *  - up to three ';'-separated sections, for positive, negative and zero
 *    values; a missing or empty one means the first (an empty section that
 *    is chosen gives FloatToStrF(x, ffGeneral, 15, 0));
 *  - '0' a digit or 0, '#' a digit or nothing, the first '.' the decimal
 *    point, any ',' thousands separators, E+ / E- / e+ / e- followed by
 *    zeros an exponent of at least that many digits, '...' and "..." text;
 *    other characters stand for themselves;
 *  - the value's 18 significant digits are rounded on the single digit
 *    after the last kept one, as fpc's FloatToDecimal does. */
typedef struct {
    char digits[20];   /* '\0' terminated */
    int exponent;      /* digits before the decimal point */
    bool negative;
} FpcFloatRec;

static void fpcFloatToDecimal(FpcFloatRec *rec, double x, int precision, int decimals) {
    enum { L = 19 };
    char dig[48];
    int nd = 0, point = 1;
    fpcRealDigits(x, false, dig, &nd, &point);
    memset(rec->digits, '0', sizeof(rec->digits));
    for (int i = 0; i < nd && i < L; i++) rec->digits[i] = dig[i];
    rec->digits[L] = '\0';
    rec->negative = signbit(x) != 0;
    bool nonzero = x != 0.0;
    rec->exponent = nonzero ? point : 1;
    int n = (decimals + rec->exponent < precision) ? decimals + rec->exponent : precision;
    if (n >= L) n = L - 1;
    if (n == 0) {
        if (rec->digits[0] >= '5') {
            rec->digits[0] = '1';
            rec->digits[1] = '\0';
            rec->exponent++;
        } else {
            rec->digits[0] = '\0';
        }
    } else if (n > 0) {
        if (rec->digits[n] >= '5') {
            do {
                rec->digits[n] = '\0';
                n--;
                rec->digits[n]++;
            } while (n > 0 && rec->digits[n] > '9');
            if (rec->digits[0] > '9') {
                rec->digits[0] = '1';
                rec->exponent++;
            }
        } else {
            rec->digits[n] = '0';
            while (n > -1 && rec->digits[n] == '0') {
                rec->digits[n] = '\0';
                n--;
            }
        }
    } else {
        rec->digits[0] = '\0';
    }
    if (rec->digits[0] == '\0' && !nonzero) {
        rec->exponent = 0;
        rec->negative = false;
    }
}

typedef struct {
    char *buf;
    size_t len, cap;
    bool ok;
} FpcOut;

static void fpcOutChar(FpcOut *o, char c) {
    if (!o->ok) return;
    if (o->len + 2 > o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 64;
        char *nb = (char *)realloc(o->buf, cap);
        if (!nb) { o->ok = false; return; }
        o->buf = nb;
        o->cap = cap;
    }
    o->buf[o->len++] = c;
    o->buf[o->len] = '\0';
}

typedef struct {
    FpcFloatRec fv;
    bool thousands;
    int first_digit, last_digit;
    int available, current, pad_zeroes, dist;
    FpcOut *out;
} FpcPicture;

static void fpcPicWriteDigit(FpcPicture *p, char d) {
    if (d == '\0') return;
    p->dist--;
    if (p->dist == -1) {
        fpcOutChar(p->out, g_fpc_fmt.dec);
        fpcOutChar(p->out, d);
    } else {
        fpcOutChar(p->out, d);
        if (p->thousands && p->dist % 3 == 0 && p->dist > 1 && g_fpc_fmt.thou) fpcOutChar(p->out, g_fpc_fmt.thou);
    }
}

static char fpcPicNextDigit(FpcPicture *p) {
    if (p->current <= p->available) return p->fv.digits[p->current++];
    if (p->dist <= p->last_digit) {
        p->dist--;
        return '\0';
    }
    return '0';
}

static void fpcPicPlaceholder(FpcPicture *p) {
    if (p->pad_zeroes == 0) {
        fpcPicWriteDigit(p, fpcPicNextDigit(p));
    } else if (p->pad_zeroes < 0) {
        p->pad_zeroes++;
        if (p->dist <= p->first_digit) fpcPicWriteDigit(p, '0');
        else p->dist--;
    } else {
        while (p->pad_zeroes > 0) {
            fpcPicWriteDigit(p, fpcPicNextDigit(p));
            p->pad_zeroes--;
        }
        fpcPicWriteDigit(p, fpcPicNextDigit(p));
    }
}

char *pscalFpcFormatFloat(const char *format, double x, char **error) {
    if (error) *error = NULL;
    if (!format) format = "";
    size_t flen = strlen(format);
    /* Section boundaries: starts[k] is where section k+1 begins. */
    size_t starts[4] = { 0, 0, 0, 0 };
    size_t ends[4] = { flen, flen, flen, flen };
    int sections = 1;
    bool in_quote = false;
    char q = 0;
    for (size_t i = 0; i < flen; i++) {
        char c = format[i];
        if (c == ';' && !in_quote) {
            /* fpc refuses a fourth ';'; text after a third one is unused. */
            if (sections >= 4) {
                if (error) *error = strdup("Invalid float format");
                return NULL;
            }
            ends[sections - 1] = i;
            starts[sections] = i + 1;
            sections++;
        } else if (c == '"' || c == '\'') {
            if (in_quote) in_quote = (c != q);
            else { in_quote = true; q = c; }
        }
    }
    int s = (x > 0) ? 1 : (x < 0) ? 2 : 3;
    if (sections < s) s = 1;
    const char *section = format + starts[s - 1];
    int slen = (int)(ends[s - 1] - starts[s - 1]);

    /* Analyse the section. */
    bool thousands = false, scientific = false;
    int decimal_pos = 0, first_digit = INT_MAX, last_digit = 0, requested = 0, exp_size = 0;
    in_quote = false;
    q = 0;
    for (int i = 0; i < slen; i++) {
        char c = section[i];
        if (c == '"' || c == '\'') {
            if (in_quote) in_quote = (c != q);
            else { in_quote = true; q = c; }
            continue;
        }
        if (in_quote) continue;
        switch (c) {
            case '.':
                if (decimal_pos == 0) decimal_pos = requested + 1;
                break;
            case ',':
                thousands = true;
                break;
            case 'e': case 'E':
                i++;
                if (i < slen - 1) {
                    scientific = section[i] == '-' || section[i] == '+';
                    if (scientific) {
                        while (i < slen - 1 && section[i + 1] == '0') {
                            exp_size++;
                            i++;
                        }
                    }
                    if (exp_size > 4) exp_size = 4;
                }
                break;
            case '#':
                requested++;
                break;
            case '0':
                if (requested < first_digit) first_digit = requested + 1;
                requested++;
                last_digit = requested + 1;
                break;
            default:
                break;
        }
    }
    if (decimal_pos == 0) decimal_pos = requested + 1;
    last_digit = decimal_pos - last_digit;
    if (last_digit > 0) last_digit = 0;
    first_digit = (first_digit == INT_MAX) ? 0 : decimal_pos - first_digit;
    if (first_digit < 0) first_digit = 0;

    FpcPicture p;
    memset(&p, 0, sizeof(p));
    if (scientific) fpcFloatToDecimal(&p.fv, x, requested, 9999);
    else fpcFloatToDecimal(&p.fv, x, 18, requested - decimal_pos + 1);
    p.dist = decimal_pos - 1;
    if (scientific) {
        p.pad_zeroes = 0;
    } else {
        p.pad_zeroes = p.fv.exponent - (decimal_pos - 1);
        if (p.pad_zeroes >= 0) p.dist = p.fv.exponent;
    }
    p.available = (int)strlen(p.fv.digits) - 1;
    p.thousands = thousands;
    p.first_digit = first_digit;
    p.last_digit = last_digit;

    if (slen == 0 || isnan(x) || isinf(x) || (p.fv.exponent >= 18 && !scientific)) {
        return pscalFpcFloatToStrF(x, 0, 15, 0);
    }

    FpcOut out = { NULL, 0, 0, true };
    p.out = &out;
    fpcOutChar(&out, '\0');
    out.len = 0;
    if (p.fv.negative && s == 1) fpcOutChar(&out, '-');
    bool literal = false;
    q = ' ';
    for (int i = 0; i < slen; i++) {
        char c = section[i];
        if (c == '"' || c == '\'') {
            if (literal) literal = (c != q);
            else { literal = true; q = c; }
        } else if (literal) {
            fpcOutChar(&out, c);
        } else if (c == '0' || c == '#') {
            fpcPicPlaceholder(&p);
        } else if (c == '.' || c == ',') {
            /* placed by the digits */
        } else if (c == 'e' || c == 'E') {
            fpcOutChar(&out, c);
            if (scientific) {
                i++;
                if (i < slen) {
                    char sign = section[i];
                    if (sign == '+' || sign == '-') {
                        int e = (x == 0.0) ? 0 : p.fv.exponent - decimal_pos + 1;
                        char num[16];
                        snprintf(num, sizeof(num), "%d", e < 0 ? -e : e);
                        if (e < 0) fpcOutChar(&out, '-');
                        else if (sign == '+') fpcOutChar(&out, '+');
                        for (int k = (int)strlen(num); k < exp_size; k++) fpcOutChar(&out, '0');
                        for (char *d = num; *d; d++) fpcOutChar(&out, *d);
                        while (i < slen - 1 && section[i + 1] == '0') i++;
                    }
                }
            } else if (i < slen - 1) {
                i++;
                fpcOutChar(&out, section[i]);
            }
        } else {
            fpcOutChar(&out, c);
        }
    }
    if (!out.ok) {
        free(out.buf);
        return NULL;
    }
    return out.buf;
}

/* Free Pascal's FloatToStrF(x, format, precision, digits) for a Double
 * (Extended is a Double here, as fpc on arm64), with fpc's default format
 * settings ('.', ',', '$' after the amount). format is TFloatFormat's
 * ordinal: 0 ffGeneral, 1 ffExponent, 2 ffFixed, 3 ffNumber, 4 ffCurrency.
 * Digits are rounded as Write rounds them. Returns malloc'd text. */
char *pscalFpcFloatToStrF(double x, int format, int precision, int digits) {
    if (isnan(x)) return strdup("Nan");
    if (isinf(x)) return strdup(x < 0 ? "-Inf" : "+Inf");
    char *out = NULL;
    if (format == 0 || format == 1) {
        int p = (precision < 0 || precision > 15) ? 15 : precision;
        int decimals = p - 1 < 1 ? 1 : p - 1;   /* mantissa decimals, as Str(x:p+7) */
        char dig[48];
        int nd = 0, point = 1;
        fpcRealDigits(x, false, dig, &nd, &point);
        fpcRoundSignificant(dig, &nd, &point, false, decimals + 1);
        int e = (x == 0.0 || nd == 0) ? 0 : point - 1;
        bool neg = signbit(x) != 0;
        char buf[128];
        int w = 0;
        if (neg) buf[w++] = '-';
        if (format == 0 && e <= decimals && e > -6) {
            /* Fixed: the significant digits around the point, no trailing zeros. */
            int int_digits = e >= 0 ? e + 1 : 1;
            for (int i = 0; i < int_digits; i++) {
                int k = (e >= 0) ? i : -1;
                buf[w++] = (k >= 0 && k < nd) ? dig[k] : '0';
            }
            int frac_start = w;
            buf[w++] = '.';
            int frac_len = decimals - e + 6;
            for (int i = 0; i < frac_len && w < (int)sizeof(buf) - 2; i++) {
                int k = (e >= 0) ? e + 1 + i : i - (-e - 1);
                buf[w++] = (k >= 0 && k < nd) ? dig[k] : '0';
            }
            while (w > frac_start + 1 && buf[w - 1] == '0') w--;
            if (w == frac_start + 1) w = frac_start;
            buf[w] = '\0';
            const char *body = buf + (neg ? 1 : 0);
            if (strcmp(body, "0") == 0 || fpcAllZero(body)) {
                out = strdup("0");
            } else {
                out = strdup(buf);
                fpcLocalizePoint(out);
            }
            return out;
        }
        buf[w++] = nd > 0 ? dig[0] : '0';
        int frac_start = w;
        buf[w++] = '.';
        for (int k = 1; k <= decimals; k++) buf[w++] = k < nd ? dig[k] : '0';
        if (format == 0) {
            while (w > frac_start + 1 && buf[w - 1] == '0') w--;
            if (w == frac_start + 1) w = frac_start;
            w += snprintf(buf + w, sizeof(buf) - (size_t)w, "E%s%d", e < 0 ? "-" : "", e < 0 ? -e : e);
        } else {
            /* ffExponent: E, the sign, and at least `digits` exponent digits (at most 4). */
            int d = digits > 4 ? 4 : digits;
            int mag = e < 0 ? -e : e;
            char ex[8];
            snprintf(ex, sizeof(ex), "%03d", mag);
            int len = (int)strlen(ex);
            int drop = len - d;
            int at = 0;
            while (drop > 0 && ex[at] == '0') { at++; drop--; }
            if (at == len) {
                /* Every exponent digit dropped (0 with digits 0): no exponent. */
            } else {
                char padded[8];
                int pad = d - (len - at);
                int q = 0;
                for (int i = 0; i < pad; i++) padded[q++] = '0';
                for (int i = at; i < len; i++) padded[q++] = ex[i];
                padded[q] = '\0';
                w += snprintf(buf + w, sizeof(buf) - (size_t)w, "E%c%s", e < 0 ? '-' : '+', padded);
            }
        }
        buf[w] = '\0';
        out = strdup(buf);
        fpcLocalizePoint(out);
    } else {
        int d = digits;
        if (d == -1) d = 2;
        else if (format == 3 && d > 15) d = 15;
        else if (d > 18) d = 18;
        if (d < 0) d = 0;
        char *fixed = pscalFormatFpcRealFixedTyped((long double)x, false, 0, d);
        if (!fixed) return NULL;
        char *body = fixed;
        while (*body == ' ') body++;
        bool neg = body[0] == '-';
        if (neg && fpcAllZero(body + 1)) {
            neg = false;
            body++;
        }
        if (format == 2) {
            out = strdup(body);
            fpcLocalizePoint(out);
        } else if (format == 3) {
            out = fpcGroupThousands(body);
        } else {
            char *grouped = fpcGroupThousands(neg ? body + 1 : body);
            if (grouped) {
                /* CurrencyFormat for a positive amount, NegCurrFormat for a
                 * negative one, as Free Pascal numbers them. */
                static const char *const pos_forms[4] = { "$1", "1$", "$ 1", "1 $" };
                static const char *const neg_forms[16] = {
                    "($1)", "-$1", "$-1", "$1-", "(1$)", "-1$", "1-$", "1$-",
                    "-1 $", "-$ 1", "1 $-", "$ 1-", "$ -1", "1- $", "($ 1)", "(1 $)" };
                const char *form = neg ? neg_forms[g_fpc_fmt.negfmt] : pos_forms[g_fpc_fmt.curfmt];
                size_t n = strlen(grouped) + strlen(g_fpc_fmt.cur) + 8;
                out = (char *)malloc(n);
                if (out) {
                    size_t w = 0;
                    for (const char *f = form; *f; f++) {
                        const char *piece = (*f == '$') ? g_fpc_fmt.cur : (*f == '1') ? grouped : NULL;
                        if (piece) {
                            size_t pl = strlen(piece);
                            memcpy(out + w, piece, pl);
                            w += pl;
                        } else {
                            out[w++] = *f;
                        }
                    }
                    out[w] = '\0';
                }
                free(grouped);
            }
        }
        free(fixed);
    }
    if (out && format < 2 && out[0] == '-' && out[1] && fpcAllZero(out + 1)) {
        memmove(out, out + 1, strlen(out));
    }
    return out;
}

/* Free Pascal's text for a Currency, written from its exact count of
 * ten-thousandths. decimals < 0 is Write(c) / Write(c:w) / Str(c, s): like a
 * double's, but with 18 digits after the point and 2 exponent digits
 * (' 1.234600000000000000E+00'); a width keeps width-7 of those digits, 1 at
 * least. Otherwise c:w:d, fixed with d decimals. Digits dropped round half
 * away from zero. Returns malloc'd text. */
char *pscalFormatFpcCurrency(int64_t raw, int width, int decimals) {
    bool neg = raw < 0;
    uint64_t mag = neg ? (uint64_t)0 - (uint64_t)raw : (uint64_t)raw;
    char dig[48];
    int nd = 0;
    int point = 0;
    if (mag != 0) {
        nd = snprintf(dig, sizeof(dig), "%llu", (unsigned long long)mag);
        point = nd - 4;   /* value = 0.dig x 10^point */
    }
    char body[320];
    if (decimals < 0) {
        int digits = 18;
        if (width >= 0) {
            digits = width - 7;
            if (digits < 1) digits = 1;
            if (digits > 18) digits = 18;
        }
        int ex = 0;
        if (nd > 0) {
            fpcRoundDigits(dig, &nd, &point, digits + 1);
            ex = point - 1;
        }
        int w = 0;
        body[w++] = neg ? '-' : ' ';
        body[w++] = nd > 0 ? dig[0] : '0';
        body[w++] = '.';
        for (int i = 1; i <= digits; i++) body[w++] = (i < nd) ? dig[i] : '0';
        w += snprintf(body + w, sizeof(body) - (size_t)w, "E%c%02d", ex < 0 ? '-' : '+', ex < 0 ? -ex : ex);
        body[w] = '\0';
    } else {
        if (decimals > 216) decimals = 216;
        if (nd > 0) fpcRoundDigits(dig, &nd, &point, point + decimals);
        int int_len = point > 0 ? point : 1;
        int w = 0;
        if (neg) body[w++] = '-';
        for (int i = 0; i < int_len; i++) {
            int k = i - (int_len - point);
            body[w++] = (k >= 0 && k < nd) ? dig[k] : '0';
        }
        if (decimals > 0) {
            body[w++] = '.';
            for (int i = 0; i < decimals; i++) {
                int k = point + i;
                body[w++] = (k >= 0 && k < nd) ? dig[k] : '0';
            }
        }
        body[w] = '\0';
    }
    size_t len = strlen(body);
    size_t total = (width > 0 && (size_t)width > len) ? (size_t)width : len;
    char *out = (char *)malloc(total + 1);
    if (!out) return NULL;
    memset(out, ' ', total - len);
    memcpy(out + (total - len), body, len + 1);
    return out;
}

bool pscalCurrencyFromDecimalText(const char *text, bool negative, int64_t *out_raw) {
    if (!text || !out_raw) return false;
    __int128 raw = 0;
    int decimals = -1;          /* digits after the point so far, -1 before it */
    int first_dropped = -1;     /* the fifth decimal, -1 if none */
    bool rest_nonzero = false;  /* any digit after the fifth decimal */
    bool any_digit = false;
    for (const char *p = text; *p; p++) {
        if (*p == '_') continue;
        if (*p == '.') {
            if (decimals >= 0) return false;
            decimals = 0;
            continue;
        }
        if (*p < '0' || *p > '9') return false;
        any_digit = true;
        int d = *p - '0';
        if (decimals >= 4) {
            if (first_dropped < 0) first_dropped = d;
            else if (d) rest_nonzero = true;
            continue;
        }
        raw = raw * 10 + d;
        if (raw > (__int128)INT64_MAX * 10) return false;
        if (decimals >= 0) decimals++;
    }
    if (!any_digit) return false;
    for (int k = decimals < 0 ? 0 : decimals; k < 4; k++) raw *= 10;
    if (first_dropped > 5 || (first_dropped == 5 && (rest_nonzero || (raw & 1)))) raw++;
    if (negative) raw = -raw;
    if (raw > INT64_MAX || raw < INT64_MIN) return false;
    *out_raw = (int64_t)raw;
    return true;
}

/* Python's repr for a float: the shortest digits that read back to the same
 * double, fixed notation for exponents -4..15, otherwise d.ddde+XX; a whole
 * number keeps ".0" (decision D74). */
void pscalFormatRealRepr(double x, char *out, size_t n) {
    if (!out || n == 0) return;
    if (isnan(x)) { snprintf(out, n, "nan"); return; }
    if (isinf(x)) { snprintf(out, n, x < 0 ? "-inf" : "inf"); return; }
    if (x == 0.0) { snprintf(out, n, signbit(x) ? "-0.0" : "0.0"); return; }
    char sci[64];
    int prec = 0;
    for (prec = 0; prec < 17; prec++) {
        snprintf(sci, sizeof(sci), "%.*e", prec, x);
        if (strtod(sci, NULL) == x) break;
    }
    if (prec == 17) snprintf(sci, sizeof(sci), "%.16e", x);
    /* sci is [-]d[.ddd]e[+-]XX */
    bool neg = sci[0] == '-';
    const char *p = sci + (neg ? 1 : 0);
    char digits[40];
    size_t nd = 0;
    for (; *p && *p != 'e'; p++) {
        if (*p >= '0' && *p <= '9' && nd < sizeof(digits) - 1) digits[nd++] = *p;
    }
    digits[nd] = '\0';
    while (nd > 1 && digits[nd - 1] == '0') digits[--nd] = '\0';
    int exp10 = (*p == 'e') ? atoi(p + 1) : 0;
    char buf[96];
    size_t w = 0;
    if (neg) buf[w++] = '-';
    if (exp10 >= -4 && exp10 < 16) {
        if (exp10 < 0) {
            buf[w++] = '0';
            buf[w++] = '.';
            for (int z = 0; z < -exp10 - 1; z++) buf[w++] = '0';
            for (size_t i = 0; i < nd; i++) buf[w++] = digits[i];
        } else {
            size_t intDigits = (size_t)exp10 + 1;
            for (size_t i = 0; i < intDigits; i++) buf[w++] = i < nd ? digits[i] : '0';
            buf[w++] = '.';
            if (nd > intDigits) {
                for (size_t i = intDigits; i < nd; i++) buf[w++] = digits[i];
            } else {
                buf[w++] = '0';
            }
        }
        buf[w] = '\0';
    } else {
        buf[w++] = digits[0];
        if (nd > 1) {
            buf[w++] = '.';
            for (size_t i = 1; i < nd; i++) buf[w++] = digits[i];
        }
        buf[w] = '\0';
        char tail[16];
        snprintf(tail, sizeof(tail), "e%c%02d", exp10 < 0 ? '-' : '+', exp10 < 0 ? -exp10 : exp10);
        strncat(buf, tail, sizeof(buf) - strlen(buf) - 1);
    }
    snprintf(out, n, "%s", buf);
}

static void mapPrintText(FILE *stream, const char *s, size_t len) {
    fputc('"', stream);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"': fputs("\\\"", stream); break;
            case '\\': fputs("\\\\", stream); break;
            case '\n': fputs("\\n", stream); break;
            case '\t': fputs("\\t", stream); break;
            case '\r': fputs("\\r", stream); break;
            default: fputc(c, stream); break;
        }
    }
    fputc('"', stream);
}

/* A value inside a printed map: Text quoted, Real in repr form, arrays and
 * nested maps recursively. */
static void mapPrintValue(FILE *stream, const Value *v) {
    VarType t = VALUE_TYPE(*v);
    if (isPascalStringType(t)) {
        const char *s = AS_STRING(*v) ? AS_STRING(*v) : "";
        mapPrintText(stream, s, strlen(s));
    } else if (t == TYPE_CHAR || t == TYPE_WIDECHAR) {
        char buf[5];
        size_t n = (t == TYPE_CHAR) ? encodePascalCharUtf8(AS_CHAR(*v), buf)
                                    : encodeUtf8Codepoint((uint32_t)AS_CHAR(*v), buf);
        mapPrintText(stream, buf, n);
    } else if (isRealType(t)) {
        char buf[64];
        pscalFormatRealRepr((double)asLd(*v), buf, sizeof(buf));
        fputs(buf, stream);
    } else if (t == TYPE_BOOLEAN) {
        fputs(VAL_INT(*v) ? "true" : "false", stream);
    } else if (t == TYPE_MAP) {
        pscalMapPrint(stream, PSCAL_VALUE_PTR(*v, MapObj));
    } else if (t == TYPE_ARRAY) {
        ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
        fputc('[', stream);
        if (a && !a->is_packed && a->dimensions == 1 && a->lower_bounds && a->upper_bounds &&
            a->elements) {
            int n = a->upper_bounds[0] - a->lower_bounds[0] + 1;
            for (int i = 0; i < n; i++) {
                if (i) fputs(", ", stream);
                mapPrintValue(stream, &a->elements[i]);
            }
        }
        fputc(']', stream);
    } else if (t == TYPE_NIL) {
        fputs("nil", stream);
    } else {
        printValueToStream(*v, stream);
    }
}

void pscalMapPrint(FILE *stream, const MapObj *m) {
    if (!stream) stream = stdout;
    fputc('{', stream);
    bool first = true;
    for (int i = 0; m && i < m->entry_count; i++) {
        const MapEntry *e = &m->entries[i];
        if (!e->live) continue;
        if (!first) fputs(", ", stream);
        first = false;
        mapPrintText(stream, e->key, e->key_len);
        fputs(": ", stream);
        mapPrintValue(stream, e->value);
    }
    fputc('}', stream);
}

// VM 2.0 Phase 4c (Docs/pscal_vm2_plan.md §5.10.4/§5.10.3): SetObj replaces
// the old embedded `Value.set_val{set_size,set_values}` struct. Straight
// deep-copy-by-value semantics preserved exactly (no sharing/aliasing --
// TYPE_SET never had reference semantics, unlike dynamic arrays).
static void setObjDestroy(ObjHeader *header) {
    SetObj *s = (SetObj *)header;
    if (s->set_values && !s->values_inline) {
        free(s->set_values);
    }
    if (s->lazy_a) pscalObjRelease(&s->lazy_a->header);
    if (s->lazy_b) pscalObjRelease(&s->lazy_b->header);
    free(s);
}

static pthread_once_t g_set_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_set_obj_destructor_registered = false;
static void registerSetObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_SET, setObjDestroy);
    atomic_store_explicit(&g_set_obj_destructor_registered, true, memory_order_release);
}

// The list of a set known by its bits alone (SetObj in types.h), built from
// its two operands' lists. One thread builds it; another that needs it waits.
void pscalSetMaterialize(SetObj *s) {
    for (;;) {
        unsigned char st = atomic_load_explicit(&s->bits_state, memory_order_acquire);
        if (st < 3) return;
        unsigned char want = 3;
        if (st == 3 && atomic_compare_exchange_strong_explicit(&s->bits_state, &want, 4, memory_order_acq_rel, memory_order_acquire)) break;
        sched_yield();
    }
    SetObj *a = s->lazy_a, *b = s->lazy_b;
    uint64_t A[4], R[4];
    int count = 0;
    for (int i = 0; i < 4; i++) {
        A[i] = atomic_load_explicit(&a->bits[i], memory_order_relaxed);
        R[i] = atomic_load_explicit(&s->bits[i], memory_order_relaxed);
        count += __builtin_popcountll(R[i]);
    }
    long long *v = malloc(sizeof(long long) * (size_t)(count > 0 ? count : 1));
    if (!v) {
        fprintf(stderr, "Malloc failed for set result\n");
        EXIT_FAILURE_HANDLER();
    }
    int n = 0;
    int an = a->set_values ? a->set_size : 0, bn = b->set_values ? b->set_size : 0;
    if (s->lazy_op == '+') {
        if (an > 0) memcpy(v, a->set_values, sizeof(long long) * (size_t)an);
        n = an;
        for (int i = 0; i < bn; i++) {
            long long o = b->set_values[i];
            if (!((A[o >> 6] >> (o & 63)) & 1u)) v[n++] = o;
        }
    } else {
        for (int i = 0; i < an; i++) {
            long long o = a->set_values[i];
            if ((R[o >> 6] >> (o & 63)) & 1u) v[n++] = o;
        }
    }
    s->set_values = v;
    s->set_size = n;
    s->capacity = count > 0 ? count : 1;
    s->values_inline = 0;
    s->lazy_a = s->lazy_b = NULL;
    atomic_store_explicit(&s->bits_for, v, memory_order_relaxed);
    atomic_store_explicit(&s->bits_n, n, memory_order_relaxed);
    atomic_store_explicit(&s->bits_state, 1, memory_order_release);
    pscalObjRelease(&a->header);
    pscalObjRelease(&b->header);
}

bool pscalSetReserve(SetObj *s, int capacity) {
    if (capacity <= s->capacity) return true;
    long long *grown;
    if (s->values_inline) {
        grown = malloc(sizeof(long long) * (size_t)capacity);
        if (grown && s->set_size > 0) memcpy(grown, s->set_values, sizeof(long long) * (size_t)s->set_size);
    } else {
        grown = realloc(s->set_values, sizeof(long long) * (size_t)capacity);
    }
    if (!grown) return false;
    s->set_values = grown;
    s->capacity = capacity;
    s->values_inline = 0;
    return true;
}

SetObj *pscalSetObjCreate(void) {
    return pscalSetObjCreateSized(0);
}

SetObj *pscalSetObjCreateSized(int capacity) {
    PSCAL_ENSURE_DESTRUCTOR(g_set_obj_destructor_registered, g_set_obj_destructor_once, registerSetObjDestructor);
    if (capacity < 0) capacity = 0;
    SetObj *s = malloc(sizeof(SetObj) + sizeof(long long) * (size_t)capacity);
    if (!s) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalSetObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&s->header, TYPE_SET);
    s->set_size = 0;
    s->capacity = capacity;
    s->set_values = capacity > 0 ? (long long *)(s + 1) : NULL;
    s->values_inline = capacity > 0;
    for (int i = 0; i < 4; i++) atomic_init(&s->bits[i], 0);
    atomic_init(&s->bits_for, NULL);
    atomic_init(&s->bits_n, -1);
    atomic_init(&s->bits_state, 0);
    s->lazy_a = s->lazy_b = NULL;
    s->lazy_op = 0;
    return s;
}

// VM 2.0 Phase 4c: StringObj replaces the pre-4c pair of independent
// Value-level fields (s_val char*, max_length int). See core/types.h's
// StringObj comment for why buffer is a plain pointer, not a flexible
// array member.
static void stringObjDestroy(ObjHeader *header) {
    StringObj *s = (StringObj *)header;
    if (s->buffer) {
        free(s->buffer);
    }
    free(s->short_tail);
    free(s);
}

static pthread_once_t g_string_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_string_obj_destructor_registered = false;
static void registerStringObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_STRING, stringObjDestroy);
    pscalObjRegisterDestructor(TYPE_UNICODE_STRING, stringObjDestroy);
    atomic_store_explicit(&g_string_obj_destructor_registered, true, memory_order_release);
}

StringObj *pscalStringObjCreate(int max_length, VarType owner_type) {
    PSCAL_ENSURE_DESTRUCTOR(g_string_obj_destructor_registered, g_string_obj_destructor_once, registerStringObjDestructor);
    StringObj *s = malloc(sizeof(StringObj));
    if (!s) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalStringObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&s->header, owner_type);
    s->max_length = max_length;
    s->buffer = NULL;
    s->short_tail = NULL;
    s->short_tail_len = 0;
    atomic_init(&s->pins, 0u);
    return s;
}

void pscalStringEnsureObj(Value *v) {
    if (!v || PSCAL_VALUE_PTR(*v, StringObj)) {
        return;
    }
    VarType owner_type = (v->type == TYPE_UNICODE_STRING) ? TYPE_UNICODE_STRING : TYPE_STRING;
    StringObj *s = pscalStringObjCreate(-1, owner_type);
    pscalValueSetHeapPtrBits(v, s);
}

// Field and enum type names are interned: one process-lifetime copy per
// distinct spelling, shared by every record and enum value that carries it,
// so copying a value shares the pointer instead of strdup'ing the name, and
// freeing a value never frees it. The table only grows. A slot is written
// once (under g_intern_lock) and never changes, and a grown table replaces
// the old one without freeing it (each keeps its predecessor reachable), so
// a reader may probe whichever table it loaded without a lock: a miss there
// just falls through to the locked path.
typedef struct InternTable {
    size_t mask;   // capacity - 1; capacity is a power of two
    size_t count;  // written under g_intern_lock only
    _Atomic(const char *) *slots;
    struct InternTable *previous;
} InternTable;

static _Atomic(InternTable *) g_intern_table = NULL;
static pthread_mutex_t g_intern_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t internHash(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static const char *internProbe(InternTable *t, const char *name, uint64_t h) {
    for (size_t i = (size_t)h & t->mask;; i = (i + 1) & t->mask) {
        const char *entry = atomic_load_explicit(&t->slots[i], memory_order_acquire);
        if (!entry) return NULL;
        if (strcmp(entry, name) == 0) return entry;
    }
}

static void internPlace(InternTable *t, const char *entry, uint64_t h) {
    size_t i = (size_t)h & t->mask;
    while (atomic_load_explicit(&t->slots[i], memory_order_relaxed)) {
        i = (i + 1) & t->mask;
    }
    atomic_store_explicit(&t->slots[i], entry, memory_order_release);
    t->count++;
}

const char *pscalPlainName(const char *name) {
    if (!name || !strchr(name, '$')) return name;
    char plain[MAX_SYMBOL_LENGTH * 2 + 2];
    size_t length = 0;
    bool cut = false;
    for (const char *p = name; *p && length + 1 < sizeof(plain); p++) {
        /* A name that starts with it is no such name. */
        if (*p == '$' && p != name && p[-1] != '.') cut = true;
        else if (*p == '.') cut = false;
        if (!cut) plain[length++] = *p;
    }
    plain[length] = '\0';
    return pscalInternName(plain);
}

#define LINE_BITS 22
#define LINE_MASK ((1 << LINE_BITS) - 1)
#define MAX_LINE_FILES 510
static PSCAL_THREAD_LOCAL const char **gLineFiles = NULL;
static PSCAL_THREAD_LOCAL int gLineFileCount = 0;

void pscalForgetLineFiles(void) {
    free(gLineFiles);
    gLineFiles = NULL;
    gLineFileCount = 0;
}

int pscalLineIn(const char *path, int line) {
    if (line > LINE_MASK) line = LINE_MASK;
    if (!path) return line;
    path = pscalInternName(path);
    int file = 0;
    while (file < gLineFileCount && gLineFiles[file] != path) file++;
    if (file == gLineFileCount) {
        if (file == MAX_LINE_FILES) return line;
        if (file % 16 == 0) {
            const char **grown = realloc(gLineFiles, sizeof(*grown) * (size_t)(file + 16));
            if (!grown) return line;
            gLineFiles = grown;
        }
        gLineFiles[gLineFileCount++] = path;
    }
    return (file + 1) << LINE_BITS | line;
}

int pscalNextLine(int line) { return (line & LINE_MASK) == LINE_MASK ? line : line + 1; }

bool pscalLinesNameFiles(void) { return gLineFileCount > 0; }

const char *pscalFileOfLine(int line) {
    int file = line >> LINE_BITS;
    return file > 0 && file <= gLineFileCount ? gLineFiles[file - 1] : NULL;
}

int pscalPlainLine(int line) { return pscalFileOfLine(line) ? line & LINE_MASK : line; }

bool pscalIsLineBelow(int line, int other) { return line > other && pscalFileOfLine(line) == pscalFileOfLine(other); }

static const char *lastComponent(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

const char *pscalLineName(int line) {
    char name[PATH_MAX + 16];
    const char *file = pscalFileOfLine(line);
    if (file) snprintf(name, sizeof(name), "%s:%d", lastComponent(file), pscalPlainLine(line));
    else snprintf(name, sizeof(name), "L%d", line);
    return pscalInternName(name);
}

const char *pscalPlaceName(int line, int column) {
    char name[PATH_MAX + 48], where[24] = "";
    const char *file = pscalFileOfLine(line);
    if (column > 0) snprintf(where, sizeof(where), ", column %d", column);
    snprintf(name, sizeof(name), "line %d%s%s%s", pscalPlainLine(line), where, file ? " of " : "", file ? lastComponent(file) : "");
    return pscalInternName(name);
}

void pscalPlaceMark(char mark[PSCAL_PLACE_MARK_SIZE], int line, int column) {
    snprintf(mark, PSCAL_PLACE_MARK_SIZE, "%c%d:%d%c", PSCAL_PLACE_MARK, line, column, PSCAL_PLACE_MARK);
}

/* Behind the number at `text`, or NULL when there is none that an int holds. */
static const char *readCount(const char *text, int *number) {
    long long value = 0;
    const char *end = text;
    while (isdigit((unsigned char)*end) && value <= INT_MAX) value = value * 10 + (*end++ - '0');
    if (end == text || value > INT_MAX) return NULL;
    *number = (int)value;
    return end;
}

size_t pscalReadPlaceMark(const char *text, int *line, int *column) {
    int marked_line, marked_column;
    const char *end = *text == PSCAL_PLACE_MARK ? readCount(text + 1, &marked_line) : NULL;
    if (end) end = *end == ':' ? readCount(end + 1, &marked_column) : NULL;
    if (!end || *end != PSCAL_PLACE_MARK) return 0;
    *line = marked_line;
    *column = marked_column;
    return (size_t)(end + 1 - text);
}

void pscalDropPlaceMarks(char *text) {
    char *to = text;
    int line, column;
    for (const char *from = text; *from;) {
        size_t mark = pscalReadPlaceMark(from, &line, &column);
        if (mark) from += mark;
        else *to++ = *from++;
    }
    *to = '\0';
}

const char *pscalInternName(const char *name) {
    if (!name) return NULL;
    uint64_t h = internHash(name);
    InternTable *t = atomic_load_explicit(&g_intern_table, memory_order_acquire);
    if (t) {
        const char *found = internProbe(t, name, h);
        if (found) return found;
    }

    pthread_mutex_lock(&g_intern_lock);
    t = atomic_load_explicit(&g_intern_table, memory_order_acquire);
    const char *found = t ? internProbe(t, name, h) : NULL;
    if (!found) {
        // Keep the load factor at or below one half, so probes stay short and
        // a probe always reaches an empty slot.
        if (!t || (t->count + 1) * 2 > t->mask + 1) {
            size_t capacity = t ? (t->mask + 1) * 2 : 256;
            InternTable *grown = calloc(1, sizeof(InternTable));
            _Atomic(const char *) *slots = calloc(capacity, sizeof(*slots));
            if (!grown || !slots) {
                fprintf(stderr, "FATAL: Memory allocation failed in pscalInternName\n");
                EXIT_FAILURE_HANDLER();
            }
            grown->mask = capacity - 1;
            grown->slots = slots;
            grown->previous = t;
            if (t) {
                for (size_t i = 0; i <= t->mask; i++) {
                    const char *entry = atomic_load_explicit(&t->slots[i], memory_order_relaxed);
                    if (entry) internPlace(grown, entry, internHash(entry));
                }
            }
            atomic_store_explicit(&g_intern_table, grown, memory_order_release);
            t = grown;
        }
        char *copy = strdup(name);
        if (!copy) {
            fprintf(stderr, "FATAL: Memory allocation failed in pscalInternName\n");
            EXIT_FAILURE_HANDLER();
        }
        internPlace(t, copy, h);
        found = copy;
    }
    pthread_mutex_unlock(&g_intern_lock);
    return found;
}

// See pscalNoteTypeTablesChanged (utils.h). Starts at 1 so a zeroed layout
// never matches.
static _Atomic uint64_t g_type_tables_generation = 1;

void pscalNoteTypeTablesChanged(void) {
    atomic_fetch_add_explicit(&g_type_tables_generation, 1u, memory_order_relaxed);
}

uint64_t pscalTypeTablesGeneration(void) {
    return atomic_load_explicit(&g_type_tables_generation, memory_order_acquire);
}

// Records of up to RECORD_OBJ_CACHE_FIELDS fields (a list or tree node from
// New, a small record copied by value) come and go in pairs, so each thread
// keeps up to RECORD_OBJ_CACHE_MAX released ones per field count to hand out
// again instead of calloc and free; the same scheme as the PointerObj cache
// below (a pthread key, on Linux also a _Thread_local), and likewise not
// under AddressSanitizer or ThreadSanitizer. PSCAL_NO_RECORD_CACHE turns it
// off. A cached record is linked through `fields`.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PSCAL_RECORD_OBJ_CACHE 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define PSCAL_RECORD_OBJ_CACHE 0
#endif
#endif
#ifndef PSCAL_RECORD_OBJ_CACHE
#define PSCAL_RECORD_OBJ_CACHE 1
#endif
#if PSCAL_RECORD_OBJ_CACHE
#define RECORD_OBJ_CACHE_FIELDS 8u
#define RECORD_OBJ_CACHE_MAX 32u
typedef struct RecordObjCache {
    RecordObj *head[RECORD_OBJ_CACHE_FIELDS + 1];
    unsigned count[RECORD_OBJ_CACHE_FIELDS + 1];
} RecordObjCache;
static pthread_key_t g_record_obj_cache_key;
static pthread_once_t g_record_obj_cache_key_once = PTHREAD_ONCE_INIT;
static _Atomic int g_record_obj_cache_state = 0; // 0 unknown, 1 on, -1 off
#if defined(__linux__)
static _Thread_local RecordObjCache *tl_record_obj_cache = NULL;
#endif
static void recordObjCacheThreadExit(void *arg) {
    RecordObjCache *cache = (RecordObjCache *)arg;
#if defined(__linux__)
    if (tl_record_obj_cache == cache) tl_record_obj_cache = NULL;
#endif
    for (unsigned n = 0; n <= RECORD_OBJ_CACHE_FIELDS; n++) {
        while (cache->head[n]) {
            RecordObj *r = cache->head[n];
            cache->head[n] = (RecordObj *)r->fields;
            free(r);
        }
    }
    free(cache);
}
static void recordObjCacheKeyInit(void) {
    int state = -1;
    if (!getenv("PSCAL_NO_RECORD_CACHE") && pthread_key_create(&g_record_obj_cache_key, recordObjCacheThreadExit) == 0) state = 1;
    atomic_store_explicit(&g_record_obj_cache_state, state, memory_order_release);
}
static RecordObjCache *recordObjCacheForThread(void) {
#if defined(__linux__)
    if (__builtin_expect(tl_record_obj_cache != NULL, 1)) return tl_record_obj_cache;
#endif
    int state = atomic_load_explicit(&g_record_obj_cache_state, memory_order_acquire);
    if (state == 0) {
        pthread_once(&g_record_obj_cache_key_once, recordObjCacheKeyInit);
        state = atomic_load_explicit(&g_record_obj_cache_state, memory_order_acquire);
    }
    if (state != 1) return NULL;
    RecordObjCache *cache = (RecordObjCache *)pthread_getspecific(g_record_obj_cache_key);
    if (!cache) {
        cache = calloc(1, sizeof(RecordObjCache));
        if (cache && pthread_setspecific(g_record_obj_cache_key, cache) != 0) {
            free(cache);
            cache = NULL;
        }
    }
#if defined(__linux__)
    tl_record_obj_cache = cache;
#endif
    return cache;
}
#endif

static void recordObjDestroy(ObjHeader *header) {
    RecordObj *r = (RecordObj *)header;
    for (uint32_t i = 0; i < r->field_count; i++) {
        FieldValue *f = &r->field_block[i];
        if (f->owns_storage) {
            freeValue(f->storage ? f->storage : &f->value);
        }
    }
#if PSCAL_RECORD_OBJ_CACHE
    // Only a record with no overlay block after its fields: its size is
    // known from its field count.
    if (!r->has_overlay && r->field_count <= RECORD_OBJ_CACHE_FIELDS) {
        RecordObjCache *cache = recordObjCacheForThread();
        if (cache && cache->count[r->field_count] < RECORD_OBJ_CACHE_MAX) {
            r->fields = (FieldValue *)cache->head[r->field_count];
            cache->head[r->field_count] = r;
            cache->count[r->field_count]++;
            return;
        }
    }
#endif
    free(r);
}

static pthread_once_t g_record_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_record_obj_destructor_registered = false;
static void registerRecordObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_RECORD, recordObjDestroy);
    atomic_store_explicit(&g_record_obj_destructor_registered, true, memory_order_release);
}

// A record with `count` zeroed fields, each next-linked to the one after it.
// `extra` bytes follow the field block (a RecordOverlay).
static RecordObj *recordObjAllocateExtra(uint32_t count, size_t extra) {
    PSCAL_ENSURE_DESTRUCTOR(g_record_obj_destructor_registered, g_record_obj_destructor_once, registerRecordObjDestructor);
    if ((size_t)count > (SIZE_MAX - sizeof(RecordObj) - extra) / sizeof(FieldValue)) {
        fprintf(stderr, "FATAL: Record of %u fields is too large\n", (unsigned)count);
        EXIT_FAILURE_HANDLER();
    }
    RecordObj *r = NULL;
#if PSCAL_RECORD_OBJ_CACHE
    if (extra == 0 && count <= RECORD_OBJ_CACHE_FIELDS) {
        RecordObjCache *cache = recordObjCacheForThread();
        if (cache && cache->head[count]) {
            r = cache->head[count];
            cache->head[count] = (RecordObj *)r->fields;
            cache->count[count]--;
            memset(r, 0, sizeof(RecordObj) + (size_t)count * sizeof(FieldValue));
        }
    }
#endif
    if (!r) r = calloc(1, sizeof(RecordObj) + (size_t)count * sizeof(FieldValue) + extra);
    if (!r) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalRecordObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&r->header, TYPE_RECORD);
    r->field_count = count;
    r->fields = count ? r->field_block : NULL;
    for (uint32_t i = 0; i + 1 < count; i++) {
        r->field_block[i].next = &r->field_block[i + 1];
    }
    return r;
}

static RecordObj *recordObjAllocate(uint32_t count) {
    return recordObjAllocateExtra(count, 0);
}

RecordObj *pscalRecordObjAllocateRaw(uint32_t count, size_t extra) {
    return recordObjAllocateExtra(count, extra);
}

RecordObj *pscalRecordObjCreate(FieldValue *fields) {
    uint32_t count = 0;
    for (FieldValue *f = fields; f; f = f->next) count++;
    RecordObj *r = recordObjAllocate(count);

    FieldValue *src = fields;
    for (uint32_t i = 0; i < count; i++, src = src->next) {
        FieldValue *dst = &r->field_block[i];
        dst->name = src->name;
        dst->type_def = src->type_def;
        dst->declared_type = src->declared_type;
        dst->slot_index = src->slot_index;
        dst->variant_shared = src->variant_shared;
        dst->variant_section = src->variant_section;
        dst->variant_arm = src->variant_arm;

        Value *storage = src->storage ? src->storage : &src->value;
        if (storage == &src->value) {
            dst->value = src->value;
            dst->storage = &dst->value;
            dst->owns_storage = src->owns_storage;
            continue;
        }
        // Storage shared with an earlier field of the list.
        uint32_t j = 0;
        FieldValue *owner = fields;
        while (owner != src && &owner->value != storage) {
            owner = owner->next;
            j++;
        }
        if (owner != src) {
            dst->value = src->value;
            dst->storage = &r->field_block[j].value;
            dst->owns_storage = false;
        } else {
            // Storage outside the list: the record gets its own copy.
            dst->value = makeCopyOfValue(storage);
            dst->storage = &dst->value;
            dst->owns_storage = true;
        }
    }

    // The values moved into the block; only the nodes are left to free.
    while (fields) {
        FieldValue *next = fields->next;
        free(fields);
        fields = next;
    }
    return r;
}

RecordObj *pscalRecordObjCreateAnonymous(uint32_t field_count) {
    RecordObj *r = recordObjAllocate(field_count);
    for (uint32_t i = 0; i < field_count; i++) {
        FieldValue *f = &r->field_block[i];
        f->value = makeNil();
        f->storage = &f->value;
        f->slot_index = (int)i;
        f->owns_storage = true;
        f->declared_type = TYPE_VOID;
    }
    return r;
}

RecordObj *pscalRecordObjCopy(const RecordObj *src) {
    uint32_t count = src ? src->field_count : 0;
    RecordOverlay *sov = recordOverlayOf((RecordObj *)src);
    size_t extra = sov ? recordOverlayAllocSize(sov->nfields, sov->nbytes) : 0;
    RecordObj *r = recordObjAllocateExtra(count, extra);
    r->pack_align = src ? src->pack_align : 0;
    if (sov) {
        // The copy's values are the source's, so the same field is newer
        // than the same bytes.
        memcpy(&r->field_block[count], sov, extra);
        r->has_overlay = 1;
    }
    for (uint32_t i = 0; i < count; i++) {
        const FieldValue *s = &src->field_block[i];
        FieldValue *d = &r->field_block[i];
        d->name = s->name;
        d->type_def = s->type_def;
        d->declared_type = s->declared_type;
        d->slot_index = s->slot_index;
        d->variant_shared = s->variant_shared;
        d->variant_section = s->variant_section;
        d->variant_arm = s->variant_arm;
        d->overlay_index = sov ? s->overlay_index : 0;

        // A field sharing an earlier field's storage (a variant or a
        // redeclared slot) shares the copy of it.
        const Value *storage = fieldValueStorageConst(s);
        if (!s->owns_storage && storage) {
            uintptr_t base = (uintptr_t)src->field_block;
            uintptr_t at = (uintptr_t)storage;
            if (at >= base && at < (uintptr_t)&src->field_block[i] &&
                (at - base) % sizeof(FieldValue) == offsetof(FieldValue, value)) {
                size_t j = (at - base) / sizeof(FieldValue);
                if (r->field_block[j].owns_storage) {
                    d->value.type = TYPE_VOID;
                    d->storage = &r->field_block[j].value;
                    d->owns_storage = false;
                    continue;
                }
            }
        }
        d->value = makeCopyOfValue(storage);
        d->storage = &d->value;
        d->owns_storage = true;
    }
    return r;
}

// VM 2.0 Phase 4e/4f: ArrayObj replaces the pre-4e/f Value-level array
// metadata fields plus the separately-malloc'd `array_refcount`. Mirrors
// freeValue's pre-4e/f TYPE_ARRAY case exactly (element-by-element free
// for non-packed storage, raw-buffer free for packed, then bounds arrays)
// -- this only runs when the refcount reaches zero, which pscalObjRelease
// already handles identically for both the "last dynamic-array reference"
// and "static array being destroyed" cases (see core/types.h's ArrayObj
// comment for why the mutex-protected critical sections around this are
// unchanged, only the counter mechanism moved to ObjHeader).
static void arrayObjDestroy(ObjHeader *header) {
    ArrayObj *a = (ArrayObj *)header;
    if (a->view_of) {
        // A view owns none of its raw/elements/lower_bounds/upper_bounds
        // pointers (they alias view_of's own buffers) -- releasing
        // view_of is what actually tears storage down, once every alias
        // of it (view or otherwise) has let go.
        if (a->view_pins) pscalStorageUnpin(&a->view_of->header);
        else pscalObjRelease(&a->view_of->header);
        free(a);
        return;
    }
    if (a->is_packed) {
        if (a->raw) {
            free(a->raw);
        }
    } else if (a->elements) {
        int total = 1;
        if (a->dimensions > 0 && a->lower_bounds && a->upper_bounds) {
            for (int i = 0; i < a->dimensions; i++) {
                total *= (a->upper_bounds[i] - a->lower_bounds[i] + 1);
            }
        } else {
            total = 0;
        }
        // `capacity` may over-allocate beyond the logical bounds (amortized
        // SetLength growth, see types.h's ArrayObj comment) -- every slot up
        // to capacity was eagerly given a valid Value via makeValueForType
        // when the buffer was grown, so every one of them must be freed here
        // too, not just the logically-visible `total`.
        int free_count = (a->capacity > total) ? a->capacity : total;
        for (int i = 0; i < free_count; i++) {
            freeValue(&a->elements[i]);
        }
        free(a->elements);
    }
    if (a->cut_off) pscalObjRelease(&a->cut_off->header);
    free(a->lower_bounds);
    free(a->upper_bounds);
    free(a);
}

static pthread_once_t g_array_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_array_obj_destructor_registered = false;
static void registerArrayObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_ARRAY, arrayObjDestroy);
    atomic_store_explicit(&g_array_obj_destructor_registered, true, memory_order_release);
}

ArrayObj *pscalArrayObjCreate(void) {
    PSCAL_ENSURE_DESTRUCTOR(g_array_obj_destructor_registered, g_array_obj_destructor_once, registerArrayObjDestructor);
    ArrayObj *a = calloc(1, sizeof(ArrayObj));
    if (!a) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalArrayObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&a->header, TYPE_ARRAY);
    return a;
}

void pscalArrayEnsureObj(Value *v) {
    if (!v || PSCAL_VALUE_PTR(*v, ArrayObj)) {
        return;
    }
    ArrayObj *a = pscalArrayObjCreate();
    pscalValueSetHeapPtrBits(v, a);
}

// VM 2.0 Phase 4g: EnumObj owns nothing but itself: enum_name is interned
// and enum_meta is a non-owned, shared/interned pointer (see core/types.h's
// EnumObj comment); neither may be freed here.
static void enumObjDestroy(ObjHeader *header) {
    free(header);
}

static pthread_once_t g_enum_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_enum_obj_destructor_registered = false;
static void registerEnumObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_ENUM, enumObjDestroy);
    atomic_store_explicit(&g_enum_obj_destructor_registered, true, memory_order_release);
}

EnumObj *pscalEnumObjCreate(void) {
    PSCAL_ENSURE_DESTRUCTOR(g_enum_obj_destructor_registered, g_enum_obj_destructor_once, registerEnumObjDestructor);
    EnumObj *e = calloc(1, sizeof(EnumObj));
    if (!e) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalEnumObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&e->header, TYPE_ENUM);
    return e;
}

void pscalEnumEnsureObj(Value *v) {
    if (!v || PSCAL_VALUE_PTR(*v, EnumObj)) {
        return;
    }
    EnumObj *e = pscalEnumObjCreate();
    pscalValueSetHeapPtrBits(v, e);
}

// VM 2.0 Phase 4g: mirrors freeValue's pre-4g TYPE_FILE case exactly
// (pscalRuntimeVmIsSharedFileStream distinguishes a runtime-owned stdio
// wrapper -- never fclose()'d, only flushed -- from a real owned handle).
// Also fixes a pre-existing leak found by 4g's research pass: `filename`
// was never freed here before.
static void fileObjDestroy(ObjHeader *header) {
    FileObj *fo = (FileObj *)header;
    if (fo->f) {
        if (!pscalRuntimeVmIsSharedFileStream(fo->f)) {
            fclose(fo->f);
        } else {
            fflush(fo->f);
        }
    }
    free(fo->filename);
    free(fo);
}

static pthread_once_t g_file_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_file_obj_destructor_registered = false;
static void registerFileObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_FILE, fileObjDestroy);
    atomic_store_explicit(&g_file_obj_destructor_registered, true, memory_order_release);
}

FileObj *pscalFileObjCreate(void) {
    PSCAL_ENSURE_DESTRUCTOR(g_file_obj_destructor_registered, g_file_obj_destructor_once, registerFileObjDestructor);
    FileObj *fo = calloc(1, sizeof(FileObj));
    if (!fo) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalFileObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&fo->header, TYPE_FILE);
    return fo;
}

void pscalFileEnsureObj(Value *v) {
    if (!v || PSCAL_VALUE_PTR(*v, FileObj)) {
        return;
    }
    FileObj *fo = pscalFileObjCreate();
    pscalValueSetHeapPtrBits(v, fo);
}

// VM 2.0 Phase 4g: PointerObj only ever holds `.address` (base_type_node
// stays an unboxed top-level Value field -- see PointerObj's comment for
// why). The sentinel-dependent decision to free what `.address` points to
// (OWNED_POINTER_SENTINEL/SERIALIZED_CHAR_PTR_SENTINEL) needs the
// enclosing Value's own base_type_node copy, which this generic
// ObjHeader-dispatched destructor structurally cannot see (multiple
// Values can share one PointerObj by the time the last reference lets
// go, with no single "owning Value" to consult) -- so freeValue's own
// TYPE_POINTER case does that check itself, exactly as it always has,
// before ever calling pscalObjRelease. This destructor only ever tears
// down the wrapper struct itself.
//
// Element and field addresses (GET_ELEMENT_ADDRESS, GET_FIELD_ADDRESS, ...)
// are PointerObjs that mostly live for an instruction or two, so each thread
// keeps up to POINTER_OBJ_CACHE_MAX released ones to hand out again instead
// of going through malloc and free. Not under AddressSanitizer or
// ThreadSanitizer, where reusing one would hide a use-after-free.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define PSCAL_POINTER_OBJ_CACHE 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define PSCAL_POINTER_OBJ_CACHE 0
#endif
#endif
#ifndef PSCAL_POINTER_OBJ_CACHE
#define PSCAL_POINTER_OBJ_CACHE 1
#endif

#if PSCAL_POINTER_OBJ_CACHE
// A thread's cache lives behind a pthread key, whose destructor frees it at
// thread exit. (Not a _Thread_local: those are torn down by their own key
// destructor, in no particular order relative to this one.) POSIX clears the
// key before calling the destructor, so a PointerObj released later during
// that thread's teardown just starts a new cache, which the next destructor
// pass frees.
#define POINTER_OBJ_CACHE_MAX 64u

typedef struct PointerObjCache {
    PointerObj *head; // linked through each entry's `address`
    unsigned count;
} PointerObjCache;

static pthread_key_t g_pointer_obj_cache_key;
static pthread_once_t g_pointer_obj_cache_key_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_pointer_obj_cache_ready = false;

#if defined(__linux__)
// glibc runs the key destructors before it frees the thread's TLS, so the
// cache's address can be kept in a _Thread_local beside the key and the
// lookup skip pthread_getspecific; the destructor clears it.
static _Thread_local PointerObjCache *tl_pointer_obj_cache = NULL;
#endif

static void pointerObjCacheThreadExit(void *arg) {
    PointerObjCache *cache = (PointerObjCache *)arg;
#if defined(__linux__)
    if (tl_pointer_obj_cache == cache) tl_pointer_obj_cache = NULL;
#endif
    while (cache->head) {
        PointerObj *po = cache->head;
        cache->head = (PointerObj *)po->address;
        free(po);
    }
    free(cache);
}

static void pointerObjCacheKeyInit(void) {
    if (pthread_key_create(&g_pointer_obj_cache_key, pointerObjCacheThreadExit) == 0) {
        atomic_store_explicit(&g_pointer_obj_cache_ready, true, memory_order_release);
    }
}

// This thread's cache, or NULL when it cannot have one.
static PointerObjCache *pointerObjCacheForThread(void) {
#if defined(__linux__)
    if (__builtin_expect(tl_pointer_obj_cache != NULL, 1)) return tl_pointer_obj_cache;
#endif
    if (!atomic_load_explicit(&g_pointer_obj_cache_ready, memory_order_acquire)) {
        pthread_once(&g_pointer_obj_cache_key_once, pointerObjCacheKeyInit);
        if (!atomic_load_explicit(&g_pointer_obj_cache_ready, memory_order_acquire)) {
            return NULL;
        }
    }
    PointerObjCache *cache = (PointerObjCache *)pthread_getspecific(g_pointer_obj_cache_key);
    if (!cache) {
        cache = calloc(1, sizeof(PointerObjCache));
        if (cache && pthread_setspecific(g_pointer_obj_cache_key, cache) != 0) {
            free(cache);
            cache = NULL;
        }
    }
#if defined(__linux__)
    tl_pointer_obj_cache = cache;
#endif
    return cache;
}
#endif

static void pointerObjDestroy(ObjHeader *header) {
    PointerObj *po = (PointerObj *)header;
#if PSCAL_POINTER_OBJ_CACHE
    PointerObjCache *cache = pointerObjCacheForThread();
    if (cache && cache->count < POINTER_OBJ_CACHE_MAX) {
        po->address = (Value *)cache->head;
        cache->head = po;
        cache->count++;
        return;
    }
#endif
    free(po);
}

static pthread_once_t g_pointer_obj_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_pointer_obj_destructor_registered = false;
static void registerPointerObjDestructor(void) {
    pscalObjRegisterDestructor(TYPE_POINTER, pointerObjDestroy);
    atomic_store_explicit(&g_pointer_obj_destructor_registered, true, memory_order_release);
}

PointerObj *pscalPointerObjCreate(void) {
    PSCAL_ENSURE_DESTRUCTOR(g_pointer_obj_destructor_registered, g_pointer_obj_destructor_once, registerPointerObjDestructor);
#if PSCAL_POINTER_OBJ_CACHE
    PointerObjCache *cache = pointerObjCacheForThread();
    if (cache && cache->head) {
        PointerObj *reused = cache->head;
        cache->head = (PointerObj *)reused->address;
        cache->count--;
        memset(reused, 0, sizeof(PointerObj));
        pscalObjHeaderInit(&reused->header, TYPE_POINTER);
        return reused;
    }
#endif
    PointerObj *po = calloc(1, sizeof(PointerObj));
    if (!po) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalPointerObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&po->header, TYPE_POINTER);
    return po;
}

void pscalPointerEnsureObj(Value *v) {
    if (!v || PSCAL_VALUE_PTR(*v, PointerObj)) {
        return;
    }
    PointerObj *po = pscalPointerObjCreate();
    pscalValueSetHeapPtrBits(v, po);
}

// VM 2.0 Phase 4i checkpoint 3a: NOT ObjHeader-based -- see ClosureObj's
// comment in core/types.h for why (TYPE_CLOSURE/TYPE_INTERFACE are
// already claimed as ClosureEnvPayload's own header.type tag). Plain
// singly-owned allocations instead: freeValue calls
// releaseClosureEnv/free directly rather than going through
// pscalObjRelease's generic dispatch.
ClosureObj *pscalClosureObjCreate(void) {
    ClosureObj *co = calloc(1, sizeof(ClosureObj));
    if (!co) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalClosureObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    return co;
}

InterfaceObj *pscalInterfaceObjCreate(void) {
    InterfaceObj *io = calloc(1, sizeof(InterfaceObj));
    if (!io) {
        fprintf(stderr, "FATAL: Memory allocation failed in pscalInterfaceObjCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    return io;
}

static AST* resolveTypeAliasForRecord(AST* typeNode) {
    AST* last = NULL;
    while (typeNode && typeNode != last) {
        last = typeNode;
        if ((typeNode->type == AST_TYPE_REFERENCE || typeNode->type == AST_VARIABLE) &&
            typeNode->token && typeNode->token->value) {
            AST* looked = lookupTypeCached(typeNode->token->value);
            if (!looked || looked == typeNode) {
                break;
            }
            typeNode = looked;
            continue;
        }
        if (typeNode->type == AST_TYPE_DECL && typeNode->left) {
            typeNode = typeNode->left;
            continue;
        }
        break;
    }
    return typeNode;
}

/* A Pascal record type's alignment limit (RecordObj.pack_align): the
 * parser spells a packed record's token "packed record" and a record under
 * {$packrecords N} "record/N". */
int pascalRecordTypePack(AST *recordType) {
    AST *t = resolveTypeAliasForRecord(recordType);
    if (!t || t->type != AST_RECORD_TYPE || !t->token || !t->token->value) return 0;
    const char *v = t->token->value;
    if (strncasecmp(v, "bitpacked", 9) == 0) return PSCAL_PACK_BITS;
    if (strncasecmp(v, "packed", 6) == 0) return 1;
    const char *slash = strchr(v, '/');
    if (slash) {
        int n = atoi(slash + 1);
        return n > 0 && n <= 64 ? n : 0;
    }
    return 0;
}

/* The parser spells a bitpacked array type's token "bitpacked array". */
bool pascalArrayTypeIsBitpacked(AST *arrayType) {
    AST *t = arrayType;
    for (int i = 0; t && i < 16; i++) {
        if (t->type == AST_TYPE_DECL && t->left) { t = t->left; continue; }
        if (t->type == AST_TYPE_REFERENCE && t->token && t->token->value) {
            AST *looked = lookupType(t->token->value);
            if (!looked || looked == t) return false;
            t = looked;
            continue;
        }
        break;
    }
    return t && t->type == AST_ARRAY_TYPE && t->token && t->token->value &&
           strncasecmp(t->token->value, "bitpacked", 9) == 0;
}

static const char* astTokenText(const AST* n) {
    return n && n->token && n->token->value ? n->token->value : "";
}

/* Two record type nodes with the same members: field groups with the same
 * names and declared types, routines with the same names. */
static bool recordAstSameMembers(const AST* a, const AST* b) {
    if (!a || !b || a->type != AST_RECORD_TYPE || b->type != AST_RECORD_TYPE ||
        a->child_count != b->child_count || a->i_val != b->i_val) {
        return false;
    }
    for (int i = 0; i < a->child_count; i++) {
        const AST* x = a->children[i];
        const AST* y = b->children[i];
        if (!x || !y) {
            if (x != y) return false;
            continue;
        }
        if (x->type != y->type || x->var_type != y->var_type || x->child_count != y->child_count ||
            strcmp(astTokenText(x), astTokenText(y)) != 0) {
            return false;
        }
        if (x->type == AST_VAR_DECL) {
            for (int j = 0; j < x->child_count; j++) {
                if (strcmp(astTokenText(x->children[j]), astTokenText(y->children[j])) != 0) return false;
            }
        }
    }
    return true;
}

static const char* getTypeNameForRecord(AST* typeAst) {
    const TypeEntry* own = typeEntryOf(typeAst);
    if (own) return own->name;
    /* A copy of a registered record (a cached chunk's pointer type holds its
     * target by value, not the type table's node): the entry with the same
     * members. Without it a cached run's record lost its vtable slot and each
     * field read the next one's declared type. */
    if (typeAst && typeAst->type == AST_RECORD_TYPE) {
        for (TypeEntry* entry = type_table; entry; entry = entry->next) {
            if (entry->typeAST != typeAst && recordAstSameMembers(entry->typeAST, typeAst)) {
                return entry->name;
            }
        }
    }
    return NULL;
}

static int getLocalRecordSlotCount(AST* recordType) {
    recordType = resolveTypeAliasForRecord(recordType);
    if (!recordType || recordType->type != AST_RECORD_TYPE) {
        return 0;
    }

    if (recordType->i_val > 0) {
        return recordType->i_val;
    }

    int count = 0;
    for (int i = 0; i < recordType->child_count; i++) {
        AST* member = recordType->children[i];
        if (!member) continue;
        if (member->type == AST_VAR_DECL) {
            count += member->child_count;
        }
    }
    return count;
}

static int getRecordSlotCount(AST* recordType) {
    recordType = resolveTypeAliasForRecord(recordType);
    if (!recordType || recordType->type != AST_RECORD_TYPE) {
        return 0;
    }

    int count = getLocalRecordSlotCount(recordType);
    AST* parent = resolveTypeAliasForRecord(recordType->extra);
    if (parent && parent != recordType) {
        count += getRecordSlotCount(parent);
    }
    return count;
}

// A slot before the first field for the table of the type's methods. A class of Rea
// declares that field itself (`__vtable`, in the class that extends no other one), so
// it needs none; the compiler counts the same way (slotsBeforeFields in compiler.c).
static bool recordTypeNeedsVTableSlot(AST* recordType) {
    if (frontendIsRea() || frontendIsClike()) return false; // CLike's records have no methods
    recordType = resolveTypeAliasForRecord(recordType);
    if (!recordType || astNoRoomFor(recordType) || recordType->type != AST_RECORD_TYPE) {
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

    if (recordType->extra && recordType->extra->token && recordType->extra->token->value) {
        AST* parent = lookupType(recordType->extra->token->value);
        if (parent && parent != recordType && recordTypeNeedsVTableSlot(parent)) {
            return true;
        }
    }

    const char* name = getTypeNameForRecord(recordType);
    if (!name || !procedure_table) {
        return false;
    }

    size_t len = strlen(name);
    for (int bucket = 0; bucket < HASHTABLE_SIZE; bucket++) {
        for (Symbol* sym = procedure_table->buckets[bucket]; sym; sym = sym->next) {
            Symbol* base = sym->is_alias ? sym->real_symbol : sym;
            if (!base || !base->name || !base->type_def || !base->type_def->is_virtual) {
                continue;
            }
            if (strncasecmp(base->name, name, len) != 0 || base->name[len] != '.') {
                continue;
            }

            AST* func = base->type_def;
            if (func->child_count <= 0) {
                continue;
            }

            AST* firstParam = func->children[0];
            AST* paramType = resolveTypeAliasForRecord(firstParam ? firstParam->right : NULL);
            if (!paramType || paramType->type != AST_POINTER_TYPE) {
                continue;
            }

            AST* target = resolveTypeAliasForRecord(paramType->right);
            const char* targetName = getTypeNameForRecord(target);
            if (targetName && strcasecmp(targetName, name) == 0) {
                return true;
            }
        }
    }

    return false;
}

VarType lookupBuiltinPascalTypeName(const char *name) {
    if (!name) {
        return TYPE_VOID;
    }

    if (strcasecmp(name, "integer") == 0) return TYPE_INT32;
    if (strcasecmp(name, "longint") == 0) return TYPE_INT32; /* Free Pascal: 32-bit */
    if (strcasecmp(name, "cardinal") == 0) return TYPE_UINT32;
    // FPC's other spellings of the fixed-width integers.
    if (strcasecmp(name, "longword") == 0) return TYPE_UINT32;
    if (strcasecmp(name, "uint32") == 0) return TYPE_UINT32;
    if (strcasecmp(name, "int32") == 0) return TYPE_INT32;
    if (strcasecmp(name, "int16") == 0) return TYPE_INT16;
    if (strcasecmp(name, "uint16") == 0) return TYPE_WORD;
    if (strcasecmp(name, "int8") == 0) return TYPE_INT8;
    if (strcasecmp(name, "uint8") == 0) return TYPE_BYTE;
    if (strcasecmp(name, "shortint") == 0) return TYPE_INT8;
    if (strcasecmp(name, "smallint") == 0) return TYPE_INT16;
    if (strcasecmp(name, "int64") == 0) return TYPE_INT64;
    if (strcasecmp(name, "uint64") == 0) return TYPE_UINT64;
    if (strcasecmp(name, "qword") == 0) return TYPE_UINT64;
    if (strcasecmp(name, "single") == 0) return TYPE_FLOAT;
    if (strcasecmp(name, "double") == 0) return TYPE_DOUBLE;
    if (strcasecmp(name, "extended") == 0) return TYPE_LONG_DOUBLE;
    if (strcasecmp(name, "real") == 0) return TYPE_DOUBLE;
    if (strcasecmp(name, "currency") == 0) return TYPE_CURRENCY;
    if (strcasecmp(name, "char") == 0) return TYPE_CHAR;
    if (strcasecmp(name, "widechar") == 0) return TYPE_WIDECHAR;
    if (strcasecmp(name, "byte") == 0) return TYPE_BYTE;
    if (strcasecmp(name, "word") == 0) return TYPE_WORD;
    if (strcasecmp(name, "boolean") == 0) return TYPE_BOOLEAN;
    if (strcasecmp(name, "unicodestring") == 0) return TYPE_UNICODE_STRING;
    if (strcasecmp(name, "file") == 0 ||
        strcasecmp(name, "text") == 0 ||
        strcasecmp(name, "textfile") == 0) return TYPE_FILE;
    if (strcasecmp(name, "thread") == 0) return TYPE_THREAD;
    if (strcasecmp(name, "task") == 0) return TYPE_TASK;
    if (strcasecmp(name, "channel") == 0) return TYPE_CHANNEL;
    if (strcasecmp(name, "mstream") == 0) return TYPE_MEMORYSTREAM;

    return TYPE_VOID;
}

/* True when Name(x) is Free Pascal's cast to a string: `string` always (a
 * reserved word), the other string type names unless the program declares
 * a type of that name. */
bool pascalIsStringCastName(const char *name) {
    if (!name) return false;
    if (strcasecmp(name, "string") == 0) return true;
    static const char *const names[] = { "ansistring", "shortstring", "rawbytestring",
                                         "utf8string", "unicodestring", "widestring" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcasecmp(name, names[i]) == 0) return !lookupType(name);
    }
    return false;
}

/* The type a Pascal value typecast `Name(x)` converts to, when Name is a
 * standard ordinal or real type and the program has no type of that name;
 * TYPE_VOID otherwise. */
VarType pascalCastTargetType(const char *name) {
    if (!name || lookupType(name)) {
        return TYPE_VOID;
    }
    /* The pointer-sized integers, and the names for a thread's id. */
    if (strcasecmp(name, "ptrint") == 0 || strcasecmp(name, "nativeint") == 0 || strcasecmp(name, "sizeint") == 0) {
        return TYPE_INT64;
    }
    if (strcasecmp(name, "ptruint") == 0 || strcasecmp(name, "nativeuint") == 0 ||
        strcasecmp(name, "sizeuint") == 0 || strcasecmp(name, "tthreadid") == 0) {
        return TYPE_UINT64;
    }
    if (strcasecmp(name, "dword") == 0) return TYPE_UINT32;
    if (strcasecmp(name, "ansichar") == 0) return TYPE_CHAR;
    VarType vt = lookupBuiltinPascalTypeName(name);
    if (isIntegerFamilyType(vt) || isRealType(vt) || vt == TYPE_BOOLEAN ||
        vt == TYPE_CHAR || vt == TYPE_WIDECHAR) {
        return vt;
    }
    return TYPE_VOID;
}

static VarType resolveValueTypeNode(AST **typeNodeRef) {
    if (!typeNodeRef) {
        return TYPE_VOID;
    }

    AST *node = *typeNodeRef;
    if (node) {
        AST *resolved = resolveTypeAliasForRecord(node);
        if (resolved) {
            node = resolved;
        }
    }

    VarType vt = TYPE_VOID;
    if (node) {
        if (node->var_type != TYPE_VOID && node->var_type != TYPE_UNKNOWN) {
            vt = node->var_type;
        } else if (node->type == AST_VARIABLE && node->token && node->token->value) {
            vt = lookupBuiltinPascalTypeName(node->token->value);
            if (vt == TYPE_VOID) {
                AST *looked = lookupTypeCached(node->token->value);
                if (looked && looked != node) {
                    node = resolveTypeAliasForRecord(looked);
                    if (node) {
                        if (node->var_type != TYPE_VOID && node->var_type != TYPE_UNKNOWN) {
                            vt = node->var_type;
                        } else if (node->type == AST_VARIABLE && node->token && node->token->value) {
                            vt = lookupBuiltinPascalTypeName(node->token->value);
                        } else if (node->type == AST_RECORD_TYPE) {
                            vt = TYPE_RECORD;
                        } else if (node->type == AST_ARRAY_TYPE) {
                            vt = TYPE_ARRAY;
                        } else if (node->type == AST_ENUM_TYPE) {
                            vt = TYPE_ENUM;
                        }
                    }
                }
            }
        } else if (node->type == AST_RECORD_TYPE) {
            vt = TYPE_RECORD;
        } else if (node->type == AST_ARRAY_TYPE) {
            vt = TYPE_ARRAY;
        } else if (node->type == AST_ENUM_TYPE) {
            vt = TYPE_ENUM;
        }
    }

    *typeNodeRef = node;
    return vt;
}

static bool pascalVarTypeSize(VarType type, long long *out_bytes) {
    if (!out_bytes) {
        return false;
    }

    if (type == TYPE_INTEGER) {
        type = TYPE_INT32;
    }

    switch (type) {
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
            *out_bytes = 1;
            return true;
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_WORD:
            *out_bytes = 2;
            return true;
        case TYPE_WIDECHAR:
            *out_bytes = 2;
            return true;
        case TYPE_INT32:
        case TYPE_UINT32:
            *out_bytes = 4;
            return true;
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY:
            *out_bytes = 8;
            return true;
        case TYPE_FLOAT:
            *out_bytes = (long long)sizeof(float);
            return true;
        case TYPE_DOUBLE:
            *out_bytes = (long long)sizeof(double);
            return true;
        case TYPE_LONG_DOUBLE:
            *out_bytes = (long long)sizeof(long double);
            return true;
        case TYPE_ENUM:
            *out_bytes = 4;
            return true;
        default:
            return false;
    }
}

// What createEmptyRecord works out from a record type's AST (and the
// procedure/type tables, for inherited and virtual-method slots): each
// field's name, declared type and slot, and which field's storage it uses.
// Computing it scans the whole procedure table (recordTypeNeedsVTableSlot),
// which every `new`, SetLength of a record array and record-field access on
// an ALLOC_OBJECT object used to repeat. It is cached on the type's node and
// reused while the generation and the procedure and type tables in effect
// (per thread on iOS, PSCAL_THREAD_LOCAL) match what it was built from:
// tables only change while code is being compiled, and every insert (and
// each compile's start and end) moves the generation on. A thread with no
// type table never caches, building fresh as before, so its records keep the
// shape they always had there.
typedef struct RecordLayoutField {
    const char *name;   // interned
    AST *type_def;
    VarType declared_type;
    int slot_index;
    int owner;          // field whose storage this one uses (itself when it owns it)
    bool is_vtable;     // the hidden __vtable field, which starts as nil
    bool shared;        // its storage is shared with another field (a variant)
    bool overlay;       // a variant field of a fixed-size type: its own Value, kept with the part's bytes
    uint16_t variant_section; // FieldValue's: the variant part and arm it is in
    uint16_t variant_arm;
    // The field's starting value as makeValueForType gave it the first time
    // a record was filled from this layout, where every later one is the
    // same: RECORD_DEFAULT_INLINE, a value with nothing on the heap
    // (default_value); RECORD_DEFAULT_NIL_POINTER, a nil pointer of base
    // type default_pointer_base. Written once per kind, the kind last.
    _Atomic uint8_t default_kind;
    Value default_value;
    AST *default_pointer_base;
} RecordLayoutField;

enum { RECORD_DEFAULT_UNSEEN = 0, RECORD_DEFAULT_MAKE, RECORD_DEFAULT_INLINE, RECORD_DEFAULT_NIL_POINTER };

static bool recordDefaultIsInline(VarType t) {
    switch (t) {
        case TYPE_INT32: case TYPE_DOUBLE: case TYPE_BOOLEAN: case TYPE_CHAR: case TYPE_BYTE: case TYPE_WORD:
        case TYPE_INT8: case TYPE_UINT8: case TYPE_INT16: case TYPE_UINT16: case TYPE_UINT32: case TYPE_INT64:
        case TYPE_UINT64: case TYPE_FLOAT:
            return true;
        default:
            return false;
    }
}

// Looks at the value makeValueForType just made for a field of a cached
// layout and notes it where the next record can take it without the call.
static void recordLayoutNoteDefault(RecordLayoutField *lf, const Value *made) {
    uint8_t kind = RECORD_DEFAULT_MAKE;
    if (recordDefaultIsInline(lf->declared_type) && made->type == lf->declared_type) {
        lf->default_value = *made;
        kind = RECORD_DEFAULT_INLINE;
    } else if (lf->declared_type == TYPE_POINTER && made->type == TYPE_POINTER) {
        PointerObj *po = PSCAL_VALUE_PTR(*made, PointerObj);
        PointerObj blank;
        memset(&blank, 0, sizeof(blank));
        // A nil pointer with nothing but its base type set.
        if (po && memcmp((const char *)po + sizeof(ObjHeader), (const char *)&blank + sizeof(ObjHeader),
                         offsetof(PointerObj, base_type_node) - sizeof(ObjHeader)) == 0 &&
            memcmp((const char *)po + offsetof(PointerObj, base_type_node) + sizeof(po->base_type_node),
                   (const char *)&blank + offsetof(PointerObj, base_type_node) + sizeof(po->base_type_node),
                   sizeof(PointerObj) - offsetof(PointerObj, base_type_node) - sizeof(po->base_type_node)) == 0) {
            lf->default_pointer_base = po->base_type_node;
            kind = RECORD_DEFAULT_NIL_POINTER;
        }
    }
    atomic_store_explicit(&lf->default_kind, kind, memory_order_release);
}

typedef struct RecordTypeLayout {
    _Atomic uint32_t refcount;
    bool cacheable;     // built without printing a diagnostic
    bool has_overlay_fields;
    uint8_t pack_align; // pascalRecordTypePack of the type, for RecordObj.pack_align
    // Free Pascal's offsets and sizes of the fields (2 * field_count, NULL
    // until measured) and the record's size, for a RecordOverlay; set once,
    // under g_record_layout_lock.
    int32_t *overlay_layout;
    uint32_t overlay_nbytes;
    uint64_t generation;
    const void *procedure_table;
    const void *type_table;
    int field_count;
    RecordLayoutField fields[];
} RecordTypeLayout;

typedef struct RecordLayoutBuilder {
    RecordLayoutField *fields;
    int count;
    int capacity;
    bool diagnosed;
} RecordLayoutBuilder;

static pthread_mutex_t g_record_layout_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int t_record_embed_depth = 0; // per thread on every target, unlike PSCAL_THREAD_LOCAL

static void recordLayoutBuilderPush(RecordLayoutBuilder *b, RecordLayoutField field) {
    if (b->count == b->capacity) {
        int capacity = b->capacity ? b->capacity * 2 : 8;
        RecordLayoutField *grown = realloc(b->fields, sizeof(RecordLayoutField) * (size_t)capacity);
        if (!grown) {
            fprintf(stderr, "FATAL: Memory allocation failed in createEmptyRecord.\n");
            EXIT_FAILURE_HANDLER();
        }
        b->fields = grown;
        b->capacity = capacity;
    }
    b->fields[b->count++] = field;
}

static bool ensureFieldSlotCapacity(int **slotOwners, int *capacity, int requiredSlots) {
    if (requiredSlots <= *capacity) {
        return true;
    }
    // Field slot operands are at most 16 bits wide. A larger slot index can
    // only come from a malformed type (one read from a .bc file), and
    // doubling toward it overflowed the int capacity.
    if (requiredSlots > 0x10000) {
        return false;
    }

    int newCapacity = (*capacity > 0) ? *capacity : 4;
    while (newCapacity < requiredSlots) {
        newCapacity *= 2;
    }

    int *resized = realloc(*slotOwners, sizeof(int) * (size_t)newCapacity);
    if (!resized) {
        return false;
    }
    for (int i = *capacity; i < newCapacity; i++) {
        resized[i] = -1;
    }
    *slotOwners = resized;
    *capacity = newCapacity;
    return true;
}

// Appends recordType's fields (its hidden __vtable, its parent's fields,
// then its own) to `b`. Returns false, adding nothing, when recordType is
// not a record type.
static bool buildRecordLayoutFields(RecordLayoutBuilder *b, AST *recordType, int depth) {
    recordType = resolveTypeAliasForRecord(recordType);

    // Check if we have a valid RECORD_TYPE node
    if (!recordType || recordType->type != AST_RECORD_TYPE) {
        fprintf(stderr, "Error in createEmptyRecord: Invalid or NULL recordType node provided (Type: %s).\n",
                recordType ? astTypeToString(recordType->type) : "NULL");
        b->diagnosed = true;
        return false;
    }

    /* Recursion guard (defense in depth): a record type whose embedded fields
     * cycle back to itself would recurse forever through makeValueForType and
     * die as a bare segfault. Frontends are expected to make class-typed
     * fields references (rea) or reject incomplete embedded types (pascal),
     * so tripping this means a frontend let a cycle through -- fail loudly.
     * depth counts the types below this one: a class may have that many ancestors. */
    if (depth > PSCAL_MAX_RECORD_EMBED_DEPTH) {
        const char *typeName = (recordType->token && recordType->token->value)
                                   ? recordType->token->value : "<anonymous>";
        fprintf(stderr, "Error in createEmptyRecord: record type nesting exceeded %d levels "
                        "while building '%s'; embedded record definitions likely form a cycle.\n",
                PSCAL_MAX_RECORD_EMBED_DEPTH, pscalPlainName(typeName));
        b->diagnosed = true;
        return false;
    }

    AST* parentRecord = resolveTypeAliasForRecord(recordType->extra);
    bool hasParent = parentRecord && parentRecord != recordType;
    bool parentNeedsVTableSlot = hasParent && recordTypeNeedsVTableSlot(parentRecord);
    bool needsVTableSlot = recordTypeNeedsVTableSlot(recordType) && !parentNeedsVTableSlot;
    int slotBias = needsVTableSlot ? 1 : 0;
    int inheritedSlotCount = hasParent ? getRecordSlotCount(parentRecord) : 0;
    int totalSlotCount = getRecordSlotCount(recordType);
    // The field owning each slot's storage, or -1.
    int slotOwnerCapacity = 0;
    int *slotOwners = NULL;
    if (!ensureFieldSlotCapacity(&slotOwners, &slotOwnerCapacity, totalSlotCount + slotBias)) {
        fprintf(stderr, "FATAL: calloc failed for record slot owner table in createEmptyRecord.\n");
        EXIT_FAILURE_HANDLER();
    }

    if (needsVTableSlot) {
        RecordLayoutField vtableField = {
            .name = pscalInternName("__vtable"),
            .type_def = NULL,
            .declared_type = TYPE_POINTER,
            .slot_index = 0,
            .owner = b->count,
            .is_vtable = true,
        };
        recordLayoutBuilderPush(b, vtableField);
    }

    // Where this record's own fields start: after every slot the inherited
    // layout uses. That includes a hidden __vtable slot the base brings
    // (getRecordSlotCount counts only declared fields), which otherwise put
    // this record's first field in the base's first field's slot, sharing
    // its storage (`inherit` of a record with virtual methods lost writes).
    int ownSlotBase = slotBias + inheritedSlotCount;
    if (hasParent) {
        int first = b->count;
        buildRecordLayoutFields(b, parentRecord, depth + 1);
        for (int k = first; k < b->count; k++) {
            RecordLayoutField *field = &b->fields[k];
            if (field->slot_index >= ownSlotBase) {
                ownSlotBase = field->slot_index + 1;
            }
            if (field->slot_index >= 0) {
                if (!ensureFieldSlotCapacity(&slotOwners, &slotOwnerCapacity, field->slot_index + 1)) {
                    fprintf(stderr, "FATAL: realloc failed for inherited record slot owner table in createEmptyRecord.\n");
                    free(slotOwners);
                    EXIT_FAILURE_HANDLER();
                }
                if (field->owner == k) {
                    slotOwners[field->slot_index] = k;
                }
            }
        }
    }

    int sequentialSlot = ownSlotBase;

    // Iterate through the children of the RECORD_TYPE node (these should be VAR_DECLs for fields)
    for (int i = 0; i < recordType->child_count; i++) {
        AST *fieldDecl = recordType->children[i]; // Should be VAR_DECL for the field group

        // --- Robustness Check: Ensure fieldDecl is a valid VAR_DECL node ---
        if (!fieldDecl) {
             fprintf(stderr, "Warning: NULL field declaration node at index %d in createEmptyRecord.\n", i);
             b->diagnosed = true;
             continue; // Skip this invalid entry
        }
        if (fieldDecl->type != AST_VAR_DECL) {
            /* A class's methods and constants are not fields. */
            if (fieldDecl->type != AST_PROCEDURE_DECL && fieldDecl->type != AST_FUNCTION_DECL &&
                fieldDecl->type != AST_CONST_DECL) {
                fprintf(stderr,
                        "Warning: Expected VAR_DECL for field group at index %d in createEmptyRecord, found %s.\n",
                        i, astTypeToString(fieldDecl->type));
                b->diagnosed = true;
            }
            continue; // Skip invalid entry
        }
        // ---

        VarType fieldType = fieldDecl->var_type; // Get the type enum for the field(s)
        AST *fieldTypeDef = fieldDecl->right; // Get the AST node defining the field's type

        // Iterate through the children of the VAR_DECL (these are the VARIABLE nodes for field names)
        for (int j = 0; j < fieldDecl->child_count; j++) {
            AST *varNode = fieldDecl->children[j]; // Should be VARIABLE node for the field name

            // --- Robustness Check: Ensure varNode and its token are valid ---
            if (!varNode || varNode->type != AST_VARIABLE || !varNode->token || !varNode->token->value) {
                 fprintf(stderr, "Warning: Invalid field variable node or token at index %d,%d in createEmptyRecord.\n", i, j);
                 b->diagnosed = true;
                 continue; // Skip this invalid field name
            }
            // ---

            bool usesExplicitSlots = (recordType->i_val > 0);
            int slotIndex = usesExplicitSlots
                                ? (ownSlotBase + varNode->i_val)
                                : sequentialSlot++;
            if (slotIndex >= 0 &&
                !ensureFieldSlotCapacity(&slotOwners, &slotOwnerCapacity, slotIndex + 1)) {
                fprintf(stderr, "FATAL: realloc failed for record slot owner table in createEmptyRecord.\n");
                free(slotOwners);
                EXIT_FAILURE_HANDLER();
            }

            RecordLayoutField field = {
                .name = pscalInternName(varNode->token->value),
                .type_def = fieldTypeDef,
                .declared_type = fieldType,
                .slot_index = slotIndex,
                .owner = b->count,
                .is_vtable = false,
                /* the parser's (section << 16 | arm) on the field group */
                .variant_section = (uint16_t)((unsigned)fieldDecl->i_val >> 16),
                .variant_arm = (uint16_t)((unsigned)fieldDecl->i_val & 0xFFFFu),
            };
            if (field.variant_section != 0 && slotIndex >= 0) {
                // A variant field of a fixed-size type keeps its own Value,
                // and the record keeps the variant part's bytes with it
                // (RecordOverlay); other arms (pointers, ...) share a slot's
                // storage, as they always did.
                Value probe = makeValueForType(fieldType, fieldTypeDef, NULL);
                field.overlay = pscalOverlayEncodable(&probe, fieldTypeDef, 0);
                freeValue(&probe);
            }
            if (field.overlay) {
                recordLayoutBuilderPush(b, field);
                continue;
            }
            if (slotIndex >= 0 && slotOwners[slotIndex] >= 0) {
                // A variant or redeclared slot: share the storage of the
                // field that claimed it first.
                field.owner = slotOwners[slotIndex];
                field.shared = true;
                b->fields[field.owner].shared = true;
            } else if (slotIndex >= 0) {
                slotOwners[slotIndex] = b->count;
            }
            recordLayoutBuilderPush(b, field);
        }
    }
    free(slotOwners);
    return true;
}

static void recordTypeLayoutRelease(RecordTypeLayout *layout) {
    if (layout && atomic_fetch_sub_explicit(&layout->refcount, 1u, memory_order_acq_rel) == 1u) {
        free(layout->overlay_layout);
        free(layout);
    }
}

static RecordTypeLayout *recordTypeLayoutBuild(AST *recordType) {
    RecordLayoutBuilder b = {0};
    if (!buildRecordLayoutFields(&b, recordType, t_record_embed_depth)) {
        free(b.fields);
        return NULL;
    }
    RecordTypeLayout *layout = malloc(sizeof(RecordTypeLayout) + sizeof(RecordLayoutField) * (size_t)b.count);
    if (!layout) {
        fprintf(stderr, "FATAL: Memory allocation failed in createEmptyRecord.\n");
        EXIT_FAILURE_HANDLER();
    }
    atomic_init(&layout->refcount, 1u);
    layout->cacheable = !b.diagnosed;
    layout->generation = 0;
    layout->procedure_table = NULL;
    layout->type_table = NULL;
    layout->field_count = b.count;
    layout->has_overlay_fields = false;
    layout->overlay_layout = NULL;
    layout->overlay_nbytes = 0;
    layout->pack_align = (uint8_t)pascalRecordTypePack(recordType);
    for (int i = 0; i < b.count; i++) {
        if (b.fields[i].overlay) layout->has_overlay_fields = true;
    }
    if (b.count > 0xFFF0) layout->has_overlay_fields = false; // overlay_index is 16 bits
    if (b.count > 0) {
        memcpy(layout->fields, b.fields, sizeof(RecordLayoutField) * (size_t)b.count);
    }
    free(b.fields);
    return layout;
}

// recordType's layout, retained (recordTypeLayoutRelease it), or NULL after
// a diagnostic when recordType is not a record type.
static RecordTypeLayout *recordTypeLayoutAcquire(AST *recordType) {
    AST *resolved = resolveTypeAliasForRecord(recordType);
    if (!resolved || resolved->type != AST_RECORD_TYPE) {
        return recordTypeLayoutBuild(recordType); // reports the error, returns NULL
    }

    uint64_t generation = atomic_load_explicit(&g_type_tables_generation, memory_order_acquire);
    const void *procedures = procedure_table;
    const void *types = type_table;
    bool cacheable = types != NULL;
    if (cacheable) {
        pthread_mutex_lock(&g_record_layout_lock);
        RecordTypeLayout *cached = resolved->record_layout;
        if (cached && cached->generation == generation &&
            cached->procedure_table == procedures && cached->type_table == types) {
            atomic_fetch_add_explicit(&cached->refcount, 1u, memory_order_relaxed);
            pthread_mutex_unlock(&g_record_layout_lock);
            return cached;
        }
        pthread_mutex_unlock(&g_record_layout_lock);
    }

    RecordTypeLayout *built = recordTypeLayoutBuild(resolved);
    if (built && cacheable && built->cacheable) {
        built->generation = generation;
        built->procedure_table = procedures;
        built->type_table = types;
        atomic_fetch_add_explicit(&built->refcount, 1u, memory_order_relaxed); // the cache's reference
        pthread_mutex_lock(&g_record_layout_lock);
        RecordTypeLayout *old = resolved->record_layout;
        resolved->record_layout = built;
        pthread_mutex_unlock(&g_record_layout_lock);
        recordTypeLayoutRelease(old);
    }
    return built;
}

void pscalRecordTypeLayoutDiscard(AST *recordType) {
    if (!recordType || !recordType->record_layout) {
        return;
    }
    pthread_mutex_lock(&g_record_layout_lock);
    RecordTypeLayout *old = recordType->record_layout;
    recordType->record_layout = NULL;
    pthread_mutex_unlock(&g_record_layout_lock);
    recordTypeLayoutRelease(old);
}

/* Variant arms share one value. Free Pascal overlays their bytes; here a
 * value has a type, so when an arm is used while the shared value is another
 * arm's kind (a Boolean where New wants a pointer, say), the value becomes
 * this arm's type, starting as that type's zero value, as a fresh field
 * would. A value of the same kind (two integer widths) is left as it is. */
static int variantArmKind(VarType t) {
    if (isIntegerFamilyType(t)) return 1;
    if (isRealType(t)) return 2;
    if (isPascalStringType(t)) return 3;
    switch (t) {
        case TYPE_BOOLEAN: return 4;
        case TYPE_CHAR: case TYPE_WIDECHAR: return 5;
        case TYPE_ENUM: return 6;
        case TYPE_POINTER: case TYPE_NIL: return 7;
        case TYPE_RECORD: return 8;
        case TYPE_ARRAY: return 9;
        case TYPE_SET: return 10;
        default: return 0;
    }
}

static inline RecordObj *overlayFieldRecord(FieldValue *field) {
    FieldValue *first = field - (field->overlay_index - 1);
    return (RecordObj *)(void *)((char *)first - offsetof(RecordObj, field_block));
}

RecordOverlay *pscalRecordOverlayFlush(RecordObj *r) {
    RecordOverlay *ov = recordOverlayOf(r);
    if (!ov) return NULL;
    int32_t a = ov->active;
    if (a >= 0 && (uint32_t)a < r->field_count && (uint32_t)a < ov->nfields) {
        FieldValue *f = &r->field_block[a];
        int32_t off = recordOverlayOffsets(ov)[a], size = recordOverlaySizes(ov)[a];
        pscalOverlayEncodeField(r, &f->value, f->type_def, recordOverlayBytes(ov), ov->nbytes, off, size);
    }
    ov->active = -1;
    return ov;
}

static void overlayReadField(RecordObj *r, RecordOverlay *ov, FieldValue *f, int32_t index) {
    if ((uint32_t)index >= ov->nfields) return;
    int32_t off = recordOverlayOffsets(ov)[index], size = recordOverlaySizes(ov)[index];
    pscalOverlayDecodeField(r, &f->value, f->type_def, recordOverlayBytes(ov), ov->nbytes, off, size);
}

void pscalRecordOverlaySync(RecordObj *r) {
    RecordOverlay *ov = pscalRecordOverlayFlush(r);
    if (!ov) return;
    for (uint32_t i = 0; i < r->field_count; i++) {
        if (r->field_block[i].overlay_index) overlayReadField(r, ov, &r->field_block[i], (int32_t)i);
    }
}

void pscalVariantArmClaim(FieldValue *field) {
    if (field->overlay_index) {
        // This field's Value is about to be read or written: the bytes get
        // the field used last, and this one reads them.
        RecordObj *r = overlayFieldRecord(field);
        RecordOverlay *ov = recordOverlayOf(r);
        int32_t index = (int32_t)field->overlay_index - 1;
        if (!ov || ov->active == index) return;
        pscalRecordOverlayFlush(r);
        overlayReadField(r, ov, field, index);
        ov->active = index;
        return;
    }
    Value *st = field->storage ? field->storage : &field->value;
    VarType want = field->declared_type;
    VarType have = VALUE_TYPE(*st);
    if (want == have) return;
    int wk = variantArmKind(want), hk = variantArmKind(have);
    if (wk == 0 || hk == 0 || wk == hk) return;
    Value fresh = makeValueForType(want, field->type_def, NULL);
    if (VALUE_TYPE(fresh) == TYPE_VOID) {
        freeValue(&fresh);
        return;
    }
    freeValue(st);
    *st = fresh;
}

static void recordFillFieldsFromLayout(RecordObj *r, const RecordTypeLayout *layout, bool overlay) {
    for (int i = 0; i < layout->field_count; i++) {
        const RecordLayoutField *lf = &layout->fields[i];
        FieldValue *f = &r->field_block[i];
        f->name = lf->name;
        f->type_def = lf->type_def;
        f->declared_type = lf->declared_type;
        f->slot_index = lf->slot_index;
        f->variant_shared = lf->shared;
        f->variant_section = lf->variant_section;
        f->variant_arm = lf->variant_arm;
        f->overlay_index = (overlay && lf->overlay) ? (uint16_t)(i + 1) : 0;
        if (lf->owner == i) {
            // Recursively create the default value for this field's type
            uint8_t kind = lf->is_vtable ? RECORD_DEFAULT_MAKE : atomic_load_explicit(&lf->default_kind, memory_order_acquire);
            if (kind == RECORD_DEFAULT_INLINE) {
                f->value = lf->default_value;
            } else if (kind == RECORD_DEFAULT_NIL_POINTER) {
                Value v;
                memset(&v, 0, sizeof(Value));
                v.type = TYPE_POINTER;
                PointerObj *po = pscalPointerObjCreate();
                pscalValueSetHeapPtrBits(&v, po);
                po->base_type_node = lf->default_pointer_base;
                f->value = v;
            } else {
                f->value = lf->is_vtable ? makeNil() : makeValueForType(lf->declared_type, lf->type_def, NULL);
                if (kind == RECORD_DEFAULT_UNSEEN && layout->cacheable) recordLayoutNoteDefault((RecordLayoutField *)lf, &f->value);
            }
            f->storage = &f->value;
            f->owns_storage = true;
        } else {
            f->value.type = TYPE_VOID;
            f->storage = &r->field_block[lf->owner].value;
            f->owns_storage = false;
        }
    }
}

/* Free Pascal's offsets and sizes of a record type's fields (2 * count
 * entries) and its size, measured on a record of the type; NULL when it
 * cannot be measured. Cached on a cached layout. */
static int32_t *recordTypeOverlayLayout(AST *recordType, RecordTypeLayout *layout, uint32_t *out_nbytes) {
    pthread_mutex_lock(&g_record_layout_lock);
    int32_t *known = layout->overlay_layout;
    uint32_t known_bytes = layout->overlay_nbytes;
    pthread_mutex_unlock(&g_record_layout_lock);
    if (known) {
        *out_nbytes = known_bytes;
        return known;
    }
    int n = layout->field_count;
    int32_t *measured = malloc(sizeof(int32_t) * 2 * (size_t)(n > 0 ? n : 1));
    if (!measured) return NULL;
    RecordObj *probe = recordObjAllocate((uint32_t)n);
    probe->pack_align = (uint8_t)pascalRecordTypePack(recordType);
    recordFillFieldsFromLayout(probe, layout, false);
    long long total = 0;
    bool ok = pscalOverlayMeasure(probe, measured, measured + n, &total) &&
              total > 0 && total < (1LL << 24);
    recordObjDestroy(&probe->header);
    if (!ok) {
        free(measured);
        return NULL;
    }
    pthread_mutex_lock(&g_record_layout_lock);
    if (!layout->overlay_layout) {
        layout->overlay_layout = measured;
        layout->overlay_nbytes = (uint32_t)total;
        measured = NULL;
    }
    int32_t *result = layout->overlay_layout;
    *out_nbytes = layout->overlay_nbytes;
    pthread_mutex_unlock(&g_record_layout_lock);
    free(measured);
    return result;
}

RecordObj *pscalRecordObjCreateForType(AST *recordType) {
    RecordTypeLayout *layout = recordTypeLayoutAcquire(recordType);
    if (!layout) {
        return NULL;
    }
    if (t_record_embed_depth >= PSCAL_MAX_RECORD_EMBED_DEPTH) {
        AST *resolved = resolveTypeAliasForRecord(recordType);
        const char *typeName = (resolved && resolved->token && resolved->token->value)
                                   ? resolved->token->value : "<anonymous>";
        fprintf(stderr, "Error in createEmptyRecord: record type nesting exceeded %d levels "
                        "while building '%s'; embedded record definitions likely form a cycle.\n",
                PSCAL_MAX_RECORD_EMBED_DEPTH, pscalPlainName(typeName));
        recordTypeLayoutRelease(layout);
        return NULL;
    }

    t_record_embed_depth++;
    int32_t *overlay_layout = NULL;
    uint32_t overlay_bytes = 0;
    if (layout->has_overlay_fields) {
        overlay_layout = recordTypeOverlayLayout(recordType, layout, &overlay_bytes);
    }
    uint32_t n = (uint32_t)layout->field_count;
    size_t extra = overlay_layout ? recordOverlayAllocSize(n, overlay_bytes) : 0;
    RecordObj *r = recordObjAllocateExtra(n, extra);
    r->pack_align = layout->pack_align;
    if (overlay_layout) {
        r->has_overlay = 1;
        RecordOverlay *ov = recordOverlayOf(r);
        ov->active = -1;
        ov->nbytes = overlay_bytes;
        ov->nfields = n;
        memcpy(recordOverlayOffsets(ov), overlay_layout, sizeof(int32_t) * 2 * (size_t)n);
        // The bytes start as zeros, which every field's zero value is.
    }
    recordFillFieldsFromLayout(r, layout, overlay_layout != NULL);
    t_record_embed_depth--;
    recordTypeLayoutRelease(layout);
    return r;
}

bool pscalRecordTypeFieldInfo(AST *recordType, uint16_t field_index,
                              const char **out_name, AST **out_type_def,
                              VarType *out_declared_type) {
    RecordTypeLayout *layout = recordTypeLayoutAcquire(recordType);
    if (!layout) {
        return false;
    }
    // GET_FIELD_OFFSET's lookup (vm.c findRecordFieldBySlot): the first field
    // with that slot, or by position while no field has an explicit slot.
    const RecordLayoutField *found = NULL;
    bool sawExplicitSlots = false;
    for (int i = 0; i < layout->field_count && !found; i++) {
        const RecordLayoutField *lf = &layout->fields[i];
        if (lf->slot_index >= 0) {
            sawExplicitSlots = true;
            if ((uint16_t)lf->slot_index == field_index) found = lf;
        } else if (!sawExplicitSlots && (uint16_t)i == field_index) {
            found = lf;
        }
    }
    if (found) {
        if (out_name) *out_name = found->name;
        if (out_type_def) *out_type_def = found->type_def;
        if (out_declared_type) *out_declared_type = found->declared_type;
    }
    recordTypeLayoutRelease(layout);
    return found != NULL;
}

void freeFieldValue(FieldValue *fv) {
    FieldValue *current = fv;
    while (current) {
        FieldValue *next = current->next; // Store next pointer before freeing current node's contents
        if (current->owns_storage) {
            // Recursively free the value stored in the field.
            freeValue(current->storage ? current->storage : &current->value);
        }
        // Free the FieldValue struct itself (its name is interned)
        free(current);
        current = next; // Move to the next node
    }
}

// Value constructors
static PSCAL_PER_THREAD bool s_aetherLastIoOk = false;

void pscalAetherSetLastIoOk(bool ok) {
    s_aetherLastIoOk = ok;
}

bool pscalAetherLastIoOk(void) {
    return s_aetherLastIoOk;
}

Value makeReal(long double val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_DOUBLE;
    SET_REAL_VALUE(&v, val);
    return v;
}

Value makeFloat(float val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_FLOAT;
    SET_REAL_VALUE(&v, val);
    return v;
}

Value makeDouble(double val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_DOUBLE;
    SET_REAL_VALUE(&v, val);
    return v;
}

Value makeLongDouble(long double val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_LONG_DOUBLE;
    SET_REAL_VALUE(&v, val);
    return v;
}

Value makeInt8(int8_t val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_INT8;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeUInt8(uint8_t val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_UINT8;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeInt16(int16_t val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_INT16;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeUInt16(uint16_t val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_UINT16;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeUInt32(uint32_t val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_UINT32;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeInt64(long long val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_INT64;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeUInt64(unsigned long long val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_UINT64;
    SET_INT_VALUE(&v, val);
    return v;
}

Value makeWord(unsigned int val) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_WORD;
    // Use i_val, ensuring it handles potential size differences if long long > unsigned int
    SET_INT_VALUE(&v, val);
    return v;
}

void pscalCharArgToString(Value *v) {
    if (v && VALUE_TYPE(*v) == TYPE_CHAR) {
        char text[2] = { (char)AS_CHAR(*v), 0 };
        *v = makeString(text);
    }
}

Value makeString(const char *val) {
    Value v;
    memset(&v, 0, sizeof(Value)); // Initialize all fields
    v.type = TYPE_STRING;
    // -1 = dynamic string (no fixed limit relevant here)
    StringObj *s = pscalStringObjCreate(-1, TYPE_STRING);
    pscalValueSetHeapPtrBits(&v, s);

    // strdup("") for a NULL input -> an empty string, same as before.
    s->buffer = strdup(val != NULL ? val : "");
    if (!s->buffer) {
        fprintf(stderr, "FATAL: Memory allocation failed in makeString (strdup)\n");
        EXIT_FAILURE_HANDLER();
    }
    return v;
}

Value makeStringLen(const char *val, size_t len) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_STRING;
    // -1 = dynamic string; `len` here is only how many bytes to copy from
    // `val` (the buffer may not be null-terminated), not a fixed capacity --
    // passing it as max_length previously baked in a legacy Pascal
    // fixed-length string sized to the literal's own initial length, which
    // broke any later write of a different-length/typed string into the
    // same slot (pscal-core#3).
    StringObj *s = pscalStringObjCreate(-1, TYPE_STRING);
    pscalValueSetHeapPtrBits(&v, s);
    if (val && len > 0) {
        s->buffer = (char*)malloc(len + 1);
        if (!s->buffer) {
            fprintf(stderr, "FATAL: Memory allocation failed in makeStringLen\n");
            EXIT_FAILURE_HANDLER();
        }
        memcpy(s->buffer, val, len);
        s->buffer[len] = '\0';
    } else {
        s->buffer = strdup("");
        if (!s->buffer) {
            fprintf(stderr, "FATAL: Memory allocation failed in makeStringLen (empty)\n");
            EXIT_FAILURE_HANDLER();
        }
    }
    return v;
}

Value makeUnicodeString(const char *val) {
    Value v = makeString(val);
    v.type = TYPE_UNICODE_STRING;
    PSCAL_VALUE_PTR(v, StringObj)->header.type = TYPE_UNICODE_STRING; // keep ObjHeader.type accurate
    return v;
}

Value makeUnicodeStringLen(const char *val, size_t len) {
    Value v = makeStringLen(val, len);
    v.type = TYPE_UNICODE_STRING;
    PSCAL_VALUE_PTR(v, StringObj)->header.type = TYPE_UNICODE_STRING; // keep ObjHeader.type accurate
    return v;
}

const char *valueText(const Value *v, char letter[5]) {
    if (isPascalStringType(VALUE_TYPE(*v))) return AS_STRING(*v) ? AS_STRING(*v) : "";
    if (!isPascalCharType(VALUE_TYPE(*v))) return NULL;
    memset(letter, 0, 5);
    if (VALUE_TYPE(*v) == TYPE_CHAR) letter[0] = (char)AS_CHAR(*v);
    else encodeUtf8Codepoint((uint32_t)AS_CHAR(*v), letter);
    return letter;
}

bool valueLetter(const Value *v, int *letter) {
    if (isPascalCharType(VALUE_TYPE(*v))) {
        *letter = AS_CHAR(*v);
        return true;
    }
    const char *text = isPascalStringType(VALUE_TYPE(*v)) ? AS_STRING(*v) : NULL;
    size_t bytes = text ? strlen(text) : 0, taken = 0;
    uint32_t codepoint = 0;
    if (bytes == 0) return false;
    if (bytes == 1) codepoint = (unsigned char)text[0];
    else if (!decodeUtf8Codepoint(text, bytes, &codepoint, &taken) || taken != bytes) return false;
    *letter = (int)codepoint;
    return true;
}

bool vmArgIsText(Value *arg) {
    if (isPascalStringType(VALUE_TYPE(*arg))) return true;
    char letter[5];
    const char *text = valueText(arg, letter);
    if (!text) return false;
    *arg = VALUE_TYPE(*arg) == TYPE_CHAR ? makeString(text) : makeUnicodeString(text);
    return true;
}

Value makeChar(int c) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_CHAR;
    SET_INT_VALUE(&v, c);
    return v;
}

Value makeWideChar(int c) {
    Value v = makeChar(c);
    v.type = TYPE_WIDECHAR;
    // makeChar's SET_INT_VALUE call above tagged .bits with CHAR kind
    // (the only type it knew about at the time) -- re-tag now that the
    // type has changed, or pscalValueBitsConsistent would flag a stale
    // CHAR-kind tag on a WIDECHAR value.
    v.bits = pscalTagWideChar((uint32_t)c);
    return v;
}

Value makeFile(FILE *f) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_FILE;
    FileObj *fo = pscalFileObjCreate();
    pscalValueSetHeapPtrBits(&v, fo);
    fo->f = f;
    // Filename is associated via assign()
    return v;
}

Value makeRecord(FieldValue *rec) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_RECORD;
    RecordObj *r = pscalRecordObjCreate(rec); // Takes ownership of the FieldValue list
    pscalValueSetHeapPtrBits(&v, r);
    return v;
}

/* How many elements and fields a value of `type` has in all, counted without
 * making one. The count stops once it is past `most`. */
static size_t cellsOfType(AST *type, size_t most) {
    if (most == 0) return 1;
    if (pscalStackLow()) return most + 1;
    type = resolveTypeAliasForRecord(type);
    if (type && type->type == AST_ARRAY_TYPE && type->child_count > 0) {
        size_t cells = 1;
        for (int i = 0; i < type->child_count; i++) {
            AST *range = type->children[i];
            if (!range || range->type != AST_SUBRANGE) return 1;
            Value low = evaluateCompileTimeValue(range->left);
            Value high = evaluateCompileTimeValue(range->right);
            long long from = 0, to = 0;
            bool known = tryValueToOrdinal(&low, &from) && tryValueToOrdinal(&high, &to) && from <= to;
            freeValue(&low);
            freeValue(&high);
            if (!known) return 1; // makeValueForType says what is wrong with it
            size_t span = (size_t)to - (size_t)from;
            if (span >= most || span + 1 > most / cells) return most + 1;
            cells *= span + 1;
        }
        size_t each = cellsOfType(type->right, most / cells);
        return each > most / cells ? most + 1 : cells * each;
    }
    if (type && type->type == AST_RECORD_TYPE) {
        RecordTypeLayout *layout = recordTypeLayoutAcquire(type);
        size_t cells = 0;
        for (int i = 0; layout && i < layout->field_count && cells <= most; i++) {
            VarType kind = layout->fields[i].declared_type;
            bool holds = kind == TYPE_ARRAY || kind == TYPE_RECORD;
            cells += holds ? cellsOfType(layout->fields[i].type_def, most - cells) : 1;
        }
        if (layout) recordTypeLayoutRelease(layout);
        return cells ? cells : 1;
    }
    return 1;
}

/* Arrays inside one another may have this many elements in all: 2 GB of Values. */
#define MAX_NESTED_ARRAY_CELLS ((size_t)1 << 27)

Value makeArrayND(int dimensions, int *lower_bounds, int *upper_bounds, VarType element_type, AST *type_def) {
    static PSCAL_PER_THREAD int inside = 0; // making the elements of an array already counted
    Value v = makeEmptyArray(element_type, type_def);
    ArrayObj *arr = PSCAL_VALUE_PTR(v, ArrayObj);
    arr->dimensions = dimensions;
    bool use_packed = isPackedByteElementType(element_type);
    arr->is_packed = use_packed;
    arr->is_dynamic = false;
    // No separate array_refcount to free anymore -- the refcount lives in
    // ObjHeader (already 1, set by pscalArrayObjCreate via makeEmptyArray).

    if (dimensions <= 0) {
         fprintf(stderr, "Warning: makeArrayND called with zero or negative dimensions.\n");
         return v; // Return initialized empty array struct
    }

    // Allocate bounds arrays
    arr->lower_bounds = malloc(sizeof(int) * dimensions);
    arr->upper_bounds = malloc(sizeof(int) * dimensions);
    if (!arr->lower_bounds || !arr->upper_bounds) {
        fprintf(stderr, "Memory allocation error for bounds in makeArrayND.\n");
        EXIT_FAILURE_HANDLER();
        goto fail; // frees the bounds
    }

    // Calculate total size and copy bounds
    // The one cap is on the element storage's size: 256 MB holds 16M Values
    // or 256M packed bytes. (A separate 2M-element cap used to reject
    // arrays well under it, e.g. array[1..3000000] of integer at 48 MB.)
    size_t total_size = 1;
    const size_t MAX_ARRAY_BYTES = 256 * 1024 * 1024;  // 256 MB ceiling
    size_t element_bytes = use_packed ? sizeof(uint8_t) : sizeof(Value);
    size_t absolute_cap = MAX_ARRAY_BYTES / element_bytes;

    for (int i = 0; i < dimensions; i++) {
        arr->lower_bounds[i] = lower_bounds[i];
        arr->upper_bounds[i] = upper_bounds[i];
        // In 64 bits: bounds like -2^31..2^31-1 overflow an int span.
        long long size_i = (long long)upper_bounds[i] - (long long)lower_bounds[i] + 1;
        if (size_i <= 0) {
            fprintf(stderr, "Error: Invalid array dimension size (%d..%d) in makeArrayND.\n", lower_bounds[i], upper_bounds[i]);
            EXIT_FAILURE_HANDLER();
            goto fail;
        }
        size_t dim_size = (size_t)size_i;
        // Check for potential integer overflow when calculating total_size
        if (__builtin_mul_overflow(total_size, dim_size, &total_size)) {
            fprintf(stderr, "Error: an array with this many elements is too large; at most %zu fit.\n", absolute_cap);
            EXIT_FAILURE_HANDLER();
            goto fail;
        }
        if (total_size > absolute_cap) {
            fprintf(stderr, "Error: an array with %zu elements is too large; at most %zu fit.\n",
                    total_size, absolute_cap);
            EXIT_FAILURE_HANDLER();
            goto fail;
        }
    }
    if ((element_type == TYPE_ARRAY || element_type == TYPE_RECORD) && inside == 0 && total_size > 0 &&
        cellsOfType(type_def, MAX_NESTED_ARRAY_CELLS / total_size) > MAX_NESTED_ARRAY_CELLS / total_size) {
        fprintf(stderr, "Error: an array with more than %zu elements inside its elements is too large.\n",
                MAX_NESTED_ARRAY_CELLS);
        EXIT_FAILURE_HANDLER();
        goto fail;
    }

    if (use_packed) {
        arr->raw = calloc(total_size, sizeof(uint8_t));
        if (!arr->raw) {
            fprintf(stderr, "Memory allocation error for packed array data in makeArrayND.\n");
            EXIT_FAILURE_HANDLER();
            goto fail;
        }
    } else {
        // Allocate array for Value elements
        arr->elements = malloc(sizeof(Value) * total_size);
        if (!arr->elements) {
            fprintf(stderr, "Memory allocation error for array data in makeArrayND.\n");
            EXIT_FAILURE_HANDLER();
            goto fail;
        }

        // Initialize each element with its default value.
        //
        // "Simple" here means a zeroed Value.bits is itself a valid default
        // for that type -- true for the tagged-immediate/NaN-boxed types
        // (INT8..UINT32, DOUBLE via pscalBoxDouble(0.0) == 0 bits, etc.)
        // and for INT64/UINT64, whose bits are the value itself.
        // It is NOT true for LONG_DOUBLE: that is heap-boxed
        // (LongDoubleBox), and bits=0 with that type set is a documented
        // nil-pointer *placeholder*, not a usable value (core/types.h's
        // pscalValueSetRealBits comments) -- reading it dereferences a null
        // LongDoubleBox pointer. Route it through makeValueForType below
        // instead, which calls SET_REAL_VALUE and actually allocates the box.
        // Previously dormant because every existing caller either filled
        // every slot immediately (compile-time array-literal population) or
        // never constructed a primitive-typed array through the "elements
        // must be evaluated at runtime" path -- pscal-core#4's fix started
        // doing the latter and exposed this.
        bool isSimple = (element_type == TYPE_INT32 || element_type == TYPE_DOUBLE ||
                         element_type == TYPE_BOOLEAN || element_type == TYPE_CHAR ||
                         element_type == TYPE_BYTE || element_type == TYPE_INT8 ||
                         element_type == TYPE_UINT8 || element_type == TYPE_INT16 ||
                         element_type == TYPE_UINT16 || element_type == TYPE_UINT32 ||
                         element_type == TYPE_INT64 || element_type == TYPE_UINT64 ||
                         element_type == TYPE_FLOAT);
        if (isSimple && total_size > 0) {
            memset(arr->elements, 0, sizeof(Value) * total_size);
            for (size_t i = 0; i < total_size; i++) {
                arr->elements[i].type = element_type;
            }
        } else {
            inside++;
            for (size_t i = 0; i < total_size; i++) {
                // Pass the element type definition node for complex types like records
                arr->elements[i] = makeValueForType(element_type, type_def, NULL);
            }
            inside--;
        }
    }

    return v;
fail:
    // Discarding this ArrayObj entirely in favor of a fresh empty one --
    // free everything it owns, including the struct itself (not just its
    // buffers), then let makeEmptyArray allocate an unrelated replacement.
    if (arr->elements) {
        free(arr->elements);
    }
    if (arr->raw) {
        free(arr->raw);
    }
    free(arr->lower_bounds);
    free(arr->upper_bounds);
    free(arr);
    return makeEmptyArray(element_type, type_def);
}

Value makeEmptyArray(VarType element_type, AST *type_def) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_ARRAY;
    ArrayObj *a = pscalArrayObjCreate(); // refcount=1 already, via ObjHeader
    pscalValueSetHeapPtrBits(&v, a);
    a->element_type = element_type;
    a->element_type_def = type_def;
    a->dimensions = 0;
    a->is_packed = isPackedByteElementType(element_type);
    a->is_dynamic = true;
    a->lower_bound = 0;
    a->upper_bound = -1;
    return v;
}

// Value constructor for the 'nil' literal.
// Creates a Value of type TYPE_NIL with a NULL pointer value.
Value makeValueForType(VarType type, AST *type_def_param, Symbol* context_symbol) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = type;
    if (pscalStackLow()) {
        fprintf(stderr, "Error: a type is nested too deeply to make a value of it.\n");
        return makeNil();
    }

    // --- MODIFICATION: Use context_symbol to find type definition if not passed directly ---
    AST* node_to_inspect = type_def_param;
    if (!node_to_inspect && context_symbol) {
        node_to_inspect = context_symbol->type_def;
    }
    node_to_inspect = resolveTypeAliasForRecord(node_to_inspect);
    // --- END MODIFICATION ---

    AST* actual_type_def = node_to_inspect;

    if ((type == TYPE_UNKNOWN || type == TYPE_VOID) && node_to_inspect) {
        AST* inferred_node = node_to_inspect;
        VarType inferred_type = resolveValueTypeNode(&inferred_node);
        if (inferred_type != TYPE_UNKNOWN && inferred_type != TYPE_VOID) {
            type = inferred_type;
            v.type = inferred_type;
            if (inferred_node) {
                node_to_inspect = inferred_node;
                actual_type_def = inferred_node;
            }
        }
    }

    // If the resolved type definition is an enum, ensure the value type reflects that,
    // unless it is what a pointer points to (a global `p: ^TColor` comes with TColor).
    // The enum's own definition node is stamped onto v.enum_val->enum_type_def
    // down in the switch's TYPE_ENUM case (using this same actual_type_def),
    // once the wrapper exists -- setting it here would be a chicken-and-egg
    // write into a wrapper that isn't allocated yet.
    if (actual_type_def && actual_type_def->type == AST_ENUM_TYPE && type != TYPE_POINTER) {
        type = TYPE_ENUM;
        v.type = TYPE_ENUM;
    }

    // VM 2.0 Phase 4i: base_type_node now lives inside PointerObj, which
    // doesn't exist until the switch below creates it (case TYPE_POINTER).
    // Compute the resolved node into this local first (avoiding the same
    // chicken-and-egg problem the TYPE_STRING case below solves with its
    // own locals), then stamp it onto v.ptr_val->base_type_node once the
    // wrapper is allocated.
    AST* resolved_pointer_base_type_node = NULL;
    if (type == TYPE_POINTER) {
        #ifdef DEBUG
        fprintf(stderr, "[DEBUG makeValueForType] Setting base type for POINTER. Processing structure starting at %p (Type: %s)\n",
                (void*)node_to_inspect, node_to_inspect ? astTypeToString(node_to_inspect->type) : "NULL");
        fflush(stderr);
        #endif

        AST* pointer_type_node = node_to_inspect;

        if (pointer_type_node && pointer_type_node->type == AST_TYPE_REFERENCE) {
            #ifdef DEBUG
            fprintf(stderr, "[DEBUG makeValueForType] Passed node is TYPE_REFERENCE ('%s'), following its right pointer (%p)\n",
                    pointer_type_node->token ? pointer_type_node->token->value : "?", (void*)pointer_type_node->right);
            fflush(stderr);
            #endif
            pointer_type_node = pointer_type_node->right;
        }

        if (pointer_type_node && pointer_type_node->type == AST_POINTER_TYPE) {
            resolved_pointer_base_type_node = pointer_type_node->right;
             #ifdef DEBUG
             fprintf(stderr, "[DEBUG makeValueForType] -> Base type node set to %p (Type: %s, Token: '%s') from node %p\n",
                     (void*)resolved_pointer_base_type_node,
                     resolved_pointer_base_type_node ? astTypeToString(resolved_pointer_base_type_node->type) : "NULL",
                     (resolved_pointer_base_type_node && resolved_pointer_base_type_node->token) ? resolved_pointer_base_type_node->token->value : "N/A",
                     (void*)pointer_type_node);
             fflush(stderr);
             #endif
        } else if (pointer_type_node && pointer_type_node->type == AST_PROC_PTR_TYPE) {
             // Procedure pointer types: treat as generic pointer with unknown base; no warning.
             resolved_pointer_base_type_node = NULL;
        } else if (pointer_type_node) {
             // If a non-pointer AST node is provided (e.g., a simple type identifier),
             // treat it as the base type directly.
             resolved_pointer_base_type_node = pointer_type_node;
        } else {
             // Unknown pointer type shape; log only in debug builds to avoid noisy stderr in tests
             #ifdef DEBUG
             fprintf(stderr, "Warning: Failed to find POINTER_TYPE definition node when initializing pointer Value. Structure trace started from VAR_DECL->right at %p. Final node checked was %p (Type: %s).\n",
                     (void*)type_def_param,
                     (void*)pointer_type_node,
                     pointer_type_node ? astTypeToString(pointer_type_node->type) : "NULL");
             #endif
             resolved_pointer_base_type_node = NULL;
        }
    }

    switch(type) {
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_BYTE:
        case TYPE_WORD:
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_INT32:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
            SET_INT_VALUE(&v, 0);
            break;
        case TYPE_CURRENCY:
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            SET_REAL_VALUE(&v, 0.0L);
            break;
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            // Decide the fixed-vs-dynamic length using plain locals first,
            // then construct the StringObj exactly once at the end --
            // avoids the chicken-and-egg problem of writing into
            // v.s_val->max_length / v.s_val->buffer before v.s_val exists.
            int computed_max_length = -1;
            long long parsed_len = -1;

            if (actual_type_def && actual_type_def->type == AST_VARIABLE && actual_type_def->token &&
                strcasecmp(actual_type_def->token->value, "string") == 0 && actual_type_def->right)
            {
                 AST* lenNode = actual_type_def->right;

                 if (lenNode->type == AST_NUMBER && lenNode->token && lenNode->token->type == TOKEN_INTEGER_CONST) {
                     parsed_len = atoll(lenNode->token->value);
                 }
                 else if (lenNode->type == AST_VARIABLE && lenNode->token && lenNode->token->value) {
                     const char *const_name = lenNode->token->value;
                     #ifdef DEBUG
                     fprintf(stderr, "[DEBUG makeValueForType] String length specified by identifier '%s'. Looking up constant...\n", const_name);
                     #endif
                     Symbol *constSym = lookupSymbolOptional(const_name);

                    if (constSym && constSym->is_const && constSym->value && constSym->value->type == TYPE_INT32) {
                          parsed_len = VAL_INT(*constSym->value);
                          #ifdef DEBUG
                          fprintf(stderr, "[DEBUG makeValueForType] Found constant '%s' with value %lld.\n", const_name, parsed_len);
                          #endif
                     } else {
                          fprintf(stderr, "Warning: Identifier '%s' used for string length is not a defined integer constant. Using dynamic.\n", pscalPlainName(const_name));
                     }
                 }
                 else {
                     fprintf(stderr, "Warning: Fixed string length not constant integer or identifier. Using dynamic.\n");
                 }

                 if (parsed_len != -1) {
                      if (parsed_len > 0 && parsed_len <= 255) {
                          computed_max_length = (int)parsed_len;
                          #ifdef DEBUG
                          fprintf(stderr, "[DEBUG makeValueForType] Allocated fixed string (max_length=%d).\n", computed_max_length);
                          #endif
                      } else {
                          fprintf(stderr, "Warning: Fixed string length %lld invalid or too large. Using dynamic.\n", parsed_len);
                          computed_max_length = -1;
                      }
                 }
            }

            StringObj *s = pscalStringObjCreate(computed_max_length, type);
            pscalValueSetHeapPtrBits(&v, s);
            if (computed_max_length > 0) {
                s->buffer = calloc(computed_max_length + 1, 1);
                if (!s->buffer) { fprintf(stderr, "FATAL: calloc failed for fixed string\n"); EXIT_FAILURE_HANDLER(); }
            } else {
                s->buffer = strdup("");
                if (!s->buffer) { fprintf(stderr, "FATAL: strdup failed for dynamic string\n"); EXIT_FAILURE_HANDLER(); }
                #ifdef DEBUG
                fprintf(stderr, "[DEBUG makeValueForType] Allocated dynamic string.\n");
                #endif
            }
            break;
        }
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
            SET_CHAR_VALUE(&v, '\0');
            break;
        case TYPE_BOOLEAN: SET_INT_VALUE(&v, 0); break;
        case TYPE_FILE: {
            FileObj *fo = pscalFileObjCreate();
            pscalValueSetHeapPtrBits(&v, fo);
            fo->f = NULL;
            fo->filename = NULL;
            fo->record_size = PSCAL_DEFAULT_FILE_RECORD_SIZE;
            fo->record_size_explicit = false;
            fo->element_type = TYPE_VOID;
            fo->element_type_def = NULL;

            AST *fileTypeNode = node_to_inspect ? resolveTypeAliasForRecord(node_to_inspect) : NULL;
            if (fileTypeNode && fileTypeNode->type == AST_TYPE_REFERENCE && fileTypeNode->right) {
                fileTypeNode = resolveTypeAliasForRecord(fileTypeNode->right);
            }
            if (fileTypeNode && fileTypeNode->type == AST_VARIABLE && fileTypeNode->token &&
                fileTypeNode->token->value && strcasecmp(fileTypeNode->token->value, "file") == 0 &&
                fileTypeNode->right) {
                AST *elementNode = fileTypeNode->right;
                VarType elementType = resolveValueTypeNode(&elementNode);
                if (elementType != TYPE_VOID && elementType != TYPE_UNKNOWN) {
                    fo->element_type = elementType;
                    fo->element_type_def = elementNode;

                    long long elementBytes = 0;
                    if (pascalVarTypeSize(elementType, &elementBytes) && elementBytes > 0 && elementBytes <= INT_MAX) {
                        fo->record_size = (int)elementBytes;
                        fo->record_size_explicit = true;
                    }
                }
            }
            break;
        }
        case TYPE_RECORD: {
            // The wrapper itself is never NULL (AS_RECORD dereferences it
            // unconditionally); only .fields can be NULL, matching the old
            // "no node_to_inspect" behavior exactly.
            RecordObj *r = node_to_inspect ? pscalRecordObjCreateForType(node_to_inspect) : NULL;
            if (!r) {
                r = pscalRecordObjCreate(NULL);
            }
            pscalValueSetHeapPtrBits(&v, r);
            break;
        }
        case TYPE_ARRAY: {

            AST* definition_node_for_array = node_to_inspect ? resolveTypeAliasForRecord(node_to_inspect) : NULL;

            if (definition_node_for_array && definition_node_for_array->type == AST_TYPE_REFERENCE) {
                #ifdef DEBUG
                fprintf(stderr, "[DEBUG makeValueForType ARRAY] type_def_param is TYPE_REFERENCE ('%s'). Looking up actual type.\n",
                        definition_node_for_array->token ? definition_node_for_array->token->value : "?");
                #endif
                AST* resolved_type_ast = lookupType(definition_node_for_array->token->value);
                if (!resolved_type_ast) {
                     fprintf(stderr, "Error: Could not resolve array type reference '%s' in makeValueForType for array initialization.\n",
                             pscalPlainName(definition_node_for_array->token ? definition_node_for_array->token->value : "?"));
                } else {
                    definition_node_for_array = resolved_type_ast;
                }
            }

            if (definition_node_for_array && definition_node_for_array->type == AST_ARRAY_TYPE) {
                 #ifdef DEBUG
                 fprintf(stderr, "[DEBUG makeValueForType] Initializing ARRAY from (resolved) AST_ARRAY_TYPE node %p.\n", (void*)definition_node_for_array);
                 #endif

                 int dims = definition_node_for_array->child_count;
                 AST* elemTypeDefNode = definition_node_for_array->right;
                 VarType elemType = TYPE_VOID;

                 if(elemTypeDefNode) {
                     elemType = elemTypeDefNode->var_type;
                       if (elemType == TYPE_VOID || elemType == TYPE_UNKNOWN) {
                             if (elemTypeDefNode->type == AST_VARIABLE && elemTypeDefNode->token) {
                                 const char *tn = elemTypeDefNode->token->value;
                                 if (strcasecmp(tn, "integer") == 0) elemType = TYPE_INT32;
                                 else if (strcasecmp(tn, "real") == 0) elemType = TYPE_DOUBLE;
                                 else if (strcasecmp(tn, "char") == 0) elemType = TYPE_CHAR;
                                 else if (strcasecmp(tn, "boolean") == 0) elemType = TYPE_BOOLEAN;
                                 else if (strcasecmp(tn, "byte") == 0) elemType = TYPE_BYTE;
                                 else if (strcasecmp(tn, "word") == 0) elemType = TYPE_WORD;
                                 else if (strcasecmp(tn, "string") == 0) elemType = TYPE_STRING;
                                 else {
                                     AST* userTypeDef = lookupType(tn);
                                     if (userTypeDef) elemType = userTypeDef->var_type;
                                     if (userTypeDef) elemTypeDefNode = userTypeDef;
                                 }
                             } else if (elemTypeDefNode->type == AST_RECORD_TYPE) {
                                elemType = TYPE_RECORD;
                             } else if (elemTypeDefNode->type == AST_ARRAY_TYPE) {
                                elemType = TYPE_ARRAY;
                             }
                       }
                 }

                 bool is_open_array = (dims == 0);
                 if (is_open_array) {
                     VarType initElemType = (elemType != TYPE_VOID && elemType != TYPE_UNKNOWN)
                                                ? elemType
                                                : TYPE_UNKNOWN;
                     v = makeEmptyArray(initElemType, elemTypeDefNode);
                 } else if (dims > 0 && elemType != TYPE_VOID && elemType != TYPE_UNKNOWN) {
                     int *lbs = (int*)malloc(sizeof(int) * dims);
                     int *ubs = (int*)malloc(sizeof(int) * dims);
                     bool bounds_ok = true;
                     if (!lbs || !ubs) {
                         fprintf(stderr, "Memory allocation error for bounds in makeValueForType.\n");
                         EXIT_FAILURE_HANDLER();
                         bounds_ok = false; // reached only when the exit is suppressed
                     }

                     for (int i = 0; bounds_ok && i < dims; i++) {
                         AST *subrange = definition_node_for_array->children[i];
                         if (!subrange || subrange->type != AST_SUBRANGE || !subrange->left || !subrange->right) {
                             bounds_ok = false; break;
                         }

                         // --- MODIFICATION: Use evaluateCompileTimeValue instead of eval ---
                         Value low_val = evaluateCompileTimeValue(subrange->left);
                         Value high_val = evaluateCompileTimeValue(subrange->right);
                         long long low_ord = 0;
                         long long high_ord = 0;

                         if (tryValueToOrdinal(&low_val, &low_ord) &&
                             tryValueToOrdinal(&high_val, &high_ord) &&
                             low_ord >= INT_MIN && low_ord <= INT_MAX &&
                             high_ord >= INT_MIN && high_ord <= INT_MAX) {
                             lbs[i] = (int)low_ord;
                             ubs[i] = (int)high_ord;
                         } else {
                             fprintf(stderr, "Runtime error: Array bounds must be constant ordinal values. Dim %d has types %s..%s\n", i, varTypeToString(low_val.type), varTypeToString(high_val.type));
                             bounds_ok = false;
                         }
                         freeValue(&low_val);
                         freeValue(&high_val);
                         if (!bounds_ok || lbs[i] > ubs[i]) {
                             bounds_ok = false; break;
                         }
                     }

                     if (bounds_ok) {
                         v = makeArrayND(dims, lbs, ubs, elemType, elemTypeDefNode);
                         PSCAL_VALUE_PTR(v, ArrayObj)->is_bitpacked = pascalArrayTypeIsBitpacked(definition_node_for_array);
                     } else {
                         fprintf(stderr, "Error: Failed to initialize array in makeValueForType due to invalid or non-integer bounds.\n");
                         // Still a real (empty) array: every TYPE_ARRAY Value
                         // has an ArrayObj, which AS_ARRAY and friends assume.
                         v = makeEmptyArray(elemType, elemTypeDefNode);
                     }
                     free(lbs);
                     free(ubs);
                 } else {
                     v = makeEmptyArray(TYPE_UNKNOWN, elemTypeDefNode);
                 }
            } else {
                 v = makeEmptyArray(TYPE_UNKNOWN, definition_node_for_array);
            }

            #ifdef DEBUG
            fprintf(stderr, "[DEBUG makeValueForType - ARRAY CASE EXIT] Returning Value: type=%s, dimensions=%d\n",
                    varTypeToString(v.type), PSCAL_VALUE_PTR(v, ArrayObj) ? ARRAY_DIMENSIONS(v) : 0);
            #endif
            break;
        }
        case TYPE_MEMORYSTREAM: {
             MStream *ms = createMStream();
             pscalValueSetHeapPtrBits(&v, ms);
             break;
        }
        case TYPE_ENUM: {
             EnumObj *e = pscalEnumObjCreate();
             pscalValueSetHeapPtrBits(&v, e);
             e->ordinal = 0;
             /* A subrange names the enumeration it is a part of. */
             if (actual_type_def && actual_type_def->type == AST_SUBRANGE && actual_type_def->token) {
                 actual_type_def = lookupType(actual_type_def->token->value);
             }
             e->enum_name = pscalInternName((actual_type_def && actual_type_def->token && actual_type_def->token->value)
                                                ? actual_type_def->token->value
                                                : "<unknown_enum>");
             e->enum_type_def = actual_type_def;
             break;
        }
        case TYPE_SET: {
             SetObj *so = pscalSetObjCreate();
             pscalValueSetHeapPtrBits(&v, so);
             break;
        }
        case TYPE_POINTER: {
            // A nil-valued pointer variable still gets a wrapper (never a
            // NULL v.ptr_val itself) -- "nil" is address==NULL inside a
            // real PointerObj, matching every other boxed type's "wrapper
            // always present" invariant. AS_POINTER(v) dereferences
            // v.ptr_val unconditionally, same as AS_FILE/AS_ARRAY/etc.
            PointerObj *po = pscalPointerObjCreate();
            pscalValueSetHeapPtrBits(&v, po);
            po->base_type_node = resolved_pointer_base_type_node;
            break;
        }
        case TYPE_THREAD:
            SET_INT_VALUE(&v, -1);
            break;
        case TYPE_TASK:
            // No live task yet -- a NULL heap pointer, same "nil until
            // assigned" convention as TYPE_POINTER's wrapper-with-NULL-
            // address, except TASK's ObjHeader-tagged-pointer scheme uses
            // no-wrapper-at-all-when-empty (freeValue/AS_TASK already treat
            // a NULL PSCAL_VALUE_PTR as the empty/unset case).
            pscalValueSetHeapPtrBits(&v, NULL);
            break;
        case TYPE_CHANNEL:
            // Same "nil until assigned" convention as TYPE_TASK just above
            // -- a channel-declared variable has no live channel until
            // ChannelCreate is called (freeValue/AS_CHANNEL already treat a
            // NULL PSCAL_VALUE_PTR as the empty/unset case, mirrored below).
            pscalValueSetHeapPtrBits(&v, NULL);
            break;
        case TYPE_MAP: {
            // A declared map starts empty (Aether D68). The value type rides
            // on the type node's `right` (the Aether front end builds it).
            VarType value_type = TYPE_UNKNOWN;
            AST *map_type = actual_type_def ? actual_type_def : type_def_param;
            if (map_type && map_type->right) value_type = map_type->right->var_type;
            pscalValueSetHeapPtrBits(&v, pscalMapObjCreate(value_type));
            break;
        }
        case TYPE_INTERFACE: {
            InterfaceObj *iface = pscalInterfaceObjCreate();
            pscalValueSetHeapPtrBits(&v, iface);
            iface->type_def = actual_type_def ? actual_type_def : type_def_param;
            iface->payload = NULL;
            break;
        }
        case TYPE_NIL:
            return makeNil();
        case TYPE_VOID:
            v.bits = pscalTagVoid();
            break;
        default:
            /* An Aether list that was empty when it was read from a map has no element
             * type, and its slots are written at once (setLengthSlotValue): the program
             * cannot act on this. Nor on a variable of a type parameter in Rea, which takes
             * the type of whatever is stored in it. */
            if (type == TYPE_UNKNOWN && (frontendIsAether() || frontendIsRea())) break;
            fprintf(stderr, "Warning: makeValueForType called with unhandled type %d (%s)\n", type, varTypeToString(type));
            break;
    }

    return v;
}

Value makeMStream(MStream *ms) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_MEMORYSTREAM;
    pscalValueSetHeapPtrBits(&v, ms); // Takes ownership or shares pointer based on usage context
    return v;
}

// Value constructor for creating a Value representing a general pointer.
// Used by the 'new' builtin after memory allocation.
// Creates a Value of type TYPE_POINTER with a given memory address and base type link.
// @param address        The memory address the pointer points to (e.g., allocated by malloc).
// @param base_type_node The AST node defining the type being pointed to (e.g., the Integer node in ^Integer).
Value makePointer(void* address, AST* base_type_node) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_POINTER; // The type of the value is POINTER
    PointerObj *po = pscalPointerObjCreate();
    pscalValueSetHeapPtrBits(&v, po);
    po->address = (Value*)address; // The actual memory address it points to
    po->base_type_node = base_type_node; // Link to the definition of the type being pointed to
    return v;
}

// Orders a pin's two counts against pscalStorageShares. Nothing else is locked
// and nothing is released while it is held.
static pthread_mutex_t storage_pin_mutex = PTHREAD_MUTEX_INITIALIZER;

static uint32_t storagePins(ObjHeader *storage) {
    switch (storage->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
            return atomic_load_explicit(&((StringObj *)storage)->pins, memory_order_relaxed);
        case TYPE_RECORD:
            return atomic_load_explicit(&((RecordObj *)storage)->pins, memory_order_relaxed);
        case TYPE_ARRAY:
            return atomic_load_explicit(&((ArrayObj *)storage)->pins, memory_order_relaxed);
        default:
            return 0; // no address leads into it
    }
}

static void storagePinsAdd(ObjHeader *storage, int by) {
    switch (storage->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
            atomic_fetch_add_explicit(&((StringObj *)storage)->pins, (uint32_t)by, memory_order_relaxed);
            break;
        case TYPE_RECORD:
            atomic_fetch_add_explicit(&((RecordObj *)storage)->pins, (uint16_t)by, memory_order_relaxed);
            break;
        case TYPE_ARRAY:
            atomic_fetch_add_explicit(&((ArrayObj *)storage)->pins, (uint32_t)by, memory_order_relaxed);
            break;
        default:
            break;
    }
}

void pscalStoragePin(ObjHeader *storage) {
    if (!storage) return;
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&storage_pin_mutex);
    pscalObjRetain(storage);
    storagePinsAdd(storage, 1);
    if (lock) pthread_mutex_unlock(&storage_pin_mutex);
}

void pscalStorageUnpin(ObjHeader *storage) {
    if (!storage) return;
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&storage_pin_mutex);
    storagePinsAdd(storage, -1);
    uint32_t refs = atomic_load_explicit(&storage->refcount, memory_order_relaxed);
    while (refs > 1u && !atomic_compare_exchange_weak_explicit(&storage->refcount, &refs, refs - 1u,
                                                               memory_order_release, memory_order_relaxed)) {
    }
    if (lock) pthread_mutex_unlock(&storage_pin_mutex);
    // The last reference: what goes with the storage may be pinned as well.
    if (refs <= 1u) pscalObjRelease(storage);
}

void pscalStorageCountAsPin(ObjHeader *storage) {
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&storage_pin_mutex);
    storagePinsAdd(storage, 1);
    if (lock) pthread_mutex_unlock(&storage_pin_mutex);
}

uint32_t pscalStorageShares(ObjHeader *storage) {
    if (!storage || atomic_load_explicit(&storage->refcount, memory_order_acquire) <= 1u) return 0;
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&storage_pin_mutex);
    uint32_t others = 1u + storagePins(storage);
    uint32_t refs = atomic_load_explicit(&storage->refcount, memory_order_acquire);
    if (lock) pthread_mutex_unlock(&storage_pin_mutex);
    return refs > others ? refs - others : 0;
}

void pscalPointerRetainArray(ArrayObj* owner) {
    if (!owner) return;
    // SetLength, which holds this, counts the addresses into a dynamic array.
    bool lock = owner->is_dynamic && pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&dynamic_array_refcount_mutex);
    pscalStoragePin(&owner->header);
    if (lock) pthread_mutex_unlock(&dynamic_array_refcount_mutex);
}

/* The address of a row (b[2] of array[1..2, 1..3]) is that of a view made for it, which goes with the first use.
 * This gives the view a place that the pointer and its copies keep, for a VAR parameter or a pointer variable, and
 * makes it a pin on the array: it is an address into it, and no second holder of its value. */
bool pscalKeepRow(Value* pointer) {
    PointerObj* po = pointer->type == TYPE_POINTER ? PSCAL_VALUE_PTR(*pointer, PointerObj) : NULL;
    if (!po || po->base_type_node != OWNED_POINTER_SENTINEL || !po->address || po->address->type != TYPE_ARRAY) return true;
    ArrayObj* view = PSCAL_VALUE_PTR(*po->address, ArrayObj);
    if (!view || !view->view_of || view->view_pins) return true;
    int zero = 0;
    Value place = makeArrayND(1, &zero, &zero, TYPE_INT32, NULL);
    ArrayObj* holder = place.type == TYPE_ARRAY ? PSCAL_VALUE_PTR(place, ArrayObj) : NULL;
    if (!holder || !holder->elements) {
        freeValue(&place);
        return false;
    }
    pscalStorageCountAsPin(&view->view_of->header);
    view->view_pins = true;
    freeValue(&holder->elements[0]);
    holder->elements[0] = *po->address;
    holder->element_type = TYPE_ARRAY;
    free(po->address);
    po->address = holder->elements;
    po->base_type_node = NULL;
    po->inside_element = true;
    pscalPointerRetainArray(holder);
    po->retained_array = holder;
    freeValue(&place);
    return true;
}

void pscalPointerReleaseArray(ArrayObj* owner) {
    if (owner) pscalStorageUnpin(&owner->header);
}

long long pscalPointerElement(const PointerObj* po, long long* total) {
    const ArrayObj* a = po->inside_element ? NULL : po->retained_array;
    if (!a || !a->elements || !po->address || a->dimensions < 1 || !a->lower_bounds || !a->upper_bounds) return -1;
    long long count = 1;
    for (int d = 0; d < a->dimensions; d++) {
        long long span = (long long)a->upper_bounds[d] - a->lower_bounds[d] + 1;
        count *= span > 0 ? span : 0;
    }
    const char* first = (const char*)a->elements;   // and a->raw: they are one pointer
    const char* at = (const char*)po->address;
    if (at < first) return -1;
    long long pos = (long long)((size_t)(at - first) / (a->is_packed ? 1u : sizeof(Value)));
    if (pos >= count && a->kept_to > count) count = a->kept_to;
    *total = count;
    return pos <= count ? pos : -1;
}

long long pscalPointerExtent(const PointerObj* po) {
    long long total;
    long long pos = pscalPointerElement(po, &total);
    if (pos >= 0) return total - pos;
    if (po->retained_array && !po->inside_element) return 0;
    if (!po->extent_known) return -1;
    return po->extent > 0 ? po->extent : 0;
}

void pscalPointerSetExtent(PointerObj* po, long long extent) {
    po->extent = extent;
    po->extent_known = true;
}

Value makeRetainedArrayElementPointer(void* address, AST* base_type_node, ArrayObj* owner) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_POINTER;
    PointerObj *po = pscalPointerObjCreate();
    pscalValueSetHeapPtrBits(&v, po);
    po->address = (Value*)address;
    po->base_type_node = base_type_node;
    po->retained_array = owner;
    return v;
}

Value makeInnerElementPointer(void* address, AST* base_type_node, ArrayObj* owner) {
    Value v = makeRetainedArrayElementPointer(address, base_type_node, owner);
    if (owner) {
        /* An element of a row lies among the elements of the whole array. */
        const char* first = owner->is_packed ? (const char*)owner->raw : (const char*)owner->elements;
        size_t bytes = owner->is_packed ? 1 : sizeof(Value);
        for (int d = 0; d < owner->dimensions && owner->lower_bounds && owner->upper_bounds; d++) {
            long long span = (long long)owner->upper_bounds[d] - owner->lower_bounds[d] + 1;
            bytes *= (size_t)(span > 0 ? span : 0);
        }
        PSCAL_VALUE_PTR(v, PointerObj)->inside_element =
            !first || (const char*)address < first || (const char*)address >= first + bytes;
    }
    return v;
}

Value makeStringCharPointer(Value* string_val, size_t index, bool index_is_codepoint, char* address) {
    Value v = makePointer(address, STRING_CHAR_PTR_SENTINEL);
    StringObj *s = (string_val && isPascalStringType(string_val->type))
                       ? PSCAL_VALUE_PTR(*string_val, StringObj)
                       : NULL;
    if (s) {
        PointerObj *po = PSCAL_VALUE_PTR(v, PointerObj);
        pscalStoragePin(&s->header);
        po->retained_string = s;
        po->string_index = index;
        po->string_index_is_codepoint = index_is_codepoint;
    }
    return v;
}

Value makeStringObjCharPointer(StringObj* s, size_t index) {
    /* index may be "before" the string (a PChar stepped back from its first
     * character), so form the address without pointer arithmetic. */
    char* address = (s && s->buffer) ? (char*)((uintptr_t)s->buffer + index) : NULL;
    Value v = makePointer(address, STRING_CHAR_PTR_SENTINEL);
    if (s) {
        PointerObj *po = PSCAL_VALUE_PTR(v, PointerObj);
        pscalStoragePin(&s->header);
        po->retained_string = s;
        po->string_index = index;
        po->string_index_is_codepoint = false;
    }
    return v;
}

// Drops a variant field pointer's pin and reference (PointerObj.overlay_record).
void pscalPointerReleaseOverlay(PointerObj *po) {
    RecordObj *r = po ? po->overlay_record : NULL;
    if (!r) return;
    po->overlay_record = NULL;
    po->overlay_field = 0;
    pscalStorageUnpin(&r->header);
}

// Makes `po` point at variant field `index` (1-based) of r, retained and
// pinned; any record it pointed into before is let go.
static void pscalPointerTakeOverlay(PointerObj *po, RecordObj *r, uint16_t index) {
    if (!po || po->overlay_record == r) {
        if (po) po->overlay_field = r ? index : 0;
        return;
    }
    pscalPointerReleaseOverlay(po);
    if (!r || !index) return;
    // A pin count that would wrap leaves the pointer untagged: it then sees
    // the arms only as fieldValueStorage keeps them.
    if (atomic_load_explicit(&r->pins, memory_order_relaxed) >= 0xFFF0u) return;
    pscalStoragePin(&r->header);
    po->overlay_record = r;
    po->overlay_field = index;
}

void pscalPointerCopyOverlay(PointerObj *dst, const PointerObj *src) {
    if (!dst || dst == src) return;
    pscalPointerTakeOverlay(dst, src ? src->overlay_record : NULL, src ? src->overlay_field : 0);
}

void pscalPointerOverlayClaim(PointerObj *po) {
    RecordObj *r = po->overlay_record;
    uint32_t index = po->overlay_field;
    // The field itself or a part of it (an element of an array arm). Using
    // a field is always safe: it only brings its value up to date.
    if (!r || index == 0 || index > r->field_count) return;
    FieldValue *f = &r->field_block[index - 1];
    if (f->overlay_index != index) return;
    pscalVariantArmClaim(f);
}

Value makeFieldAddressPointer(FieldValue *field, AST *base_type_node, ArrayObj *owner) {
    Value v = makeRetainedArrayElementPointer(fieldValueStorage(field), base_type_node, owner);
    PSCAL_VALUE_PTR(v, PointerObj)->inside_element = owner != NULL;
    if (field && field->overlay_index) {
        FieldValue *first = field - (field->overlay_index - 1);
        RecordObj *r = (RecordObj *)(void *)((char *)first - offsetof(RecordObj, field_block));
        pscalPointerTakeOverlay(PSCAL_VALUE_PTR(v, PointerObj), r, field->overlay_index);
    }
    return v;
}

void pscalPointerDropOwners(PointerObj *po) {
    if (!po) return;
    pscalPointerReleaseOverlay(po);
    if (po->retained_array) {
        pscalPointerReleaseArray(po->retained_array);
        po->retained_array = NULL;
    }
    po->inside_element = false;
    if (po->retained_string) {
        pscalStorageUnpin(&po->retained_string->header);
        po->retained_string = NULL;
    }
    po->string_index = 0;
    po->string_index_is_codepoint = false;
    po->extent_known = false;
    po->view_type = 0;
}

// VM 2.0 Phase 4b (Docs/pscal_vm2_plan.md §5.10.4/§5.10.3): ClosureEnvPayload
// already carried its own ad hoc refcount; this routes it through the
// generic ObjHeader mechanism instead. One destructor, registered under
// both TYPE_CLOSURE and TYPE_INTERFACE, since both Value variants share
// this exact payload shape and identical teardown logic -- the
// distinction that matters (whether a slot's cell is owned and must be
// freed) is carried by the payload itself, not by which VarType created it:
// a closure's slot is either a reference to a ClosureCell (env->cells[i]) or
// a pointer into a live stack frame, which it does not own, and only an
// interface payload (no symbol) owns plain malloc'd cells. Ownership used to
// follow env->symbol->closure_escapes, a per-routine flag, which would free
// stack slots once one routine had both kinds of closure.
static void closureEnvPayloadDestroy(ObjHeader *header) {
    ClosureEnvPayload *env = (ClosureEnvPayload *)header;
    if (env->slot_count > 0 && env->slots) {
        for (uint16_t i = 0; i < env->slot_count; ++i) {
            if (env->cells && env->cells[i]) {
                closureCellRelease(env->cells[i]);
                continue;
            }
            Value* cell = env->slots[i];
            if (cell && !env->symbol) {
                freeValue(cell);
                free(cell);
            }
        }
        free(env->slots);
    }
    free(env->cells);
    free(env);
}

ClosureCell* closureCellCreate(Value value) {
    ClosureCell* cell = (ClosureCell*)malloc(sizeof(ClosureCell));
    if (!cell) {
        fprintf(stderr, "FATAL: Memory allocation failed in closureCellCreate\n");
        EXIT_FAILURE_HANDLER();
    }
    atomic_init(&cell->refcount, 1);
    cell->value = value;
    cell->origin = NULL;
    return cell;
}

void closureCellRetain(ClosureCell* cell) {
    if (cell) {
        atomic_fetch_add_explicit(&cell->refcount, 1, memory_order_relaxed);
    }
}

void closureCellRelease(ClosureCell* cell) {
    if (cell && atomic_fetch_sub_explicit(&cell->refcount, 1, memory_order_acq_rel) == 1) {
        freeValue(&cell->value);
        free(cell);
    }
}

void closureEnvBindCell(ClosureEnvPayload* env, uint16_t index, ClosureCell* cell) {
    if (!env || index >= env->slot_count || !cell) {
        return;
    }
    if (!env->cells) {
        env->cells = (ClosureCell**)calloc(env->slot_count, sizeof(ClosureCell*));
        if (!env->cells) {
            fprintf(stderr, "FATAL: Memory allocation failed in closureEnvBindCell\n");
            EXIT_FAILURE_HANDLER();
        }
    }
    closureCellRetain(cell);
    ClosureCell* old = env->cells[index];
    env->cells[index] = cell;
    // A worker thread running this closure reads slots[index] through its
    // frame's upvalue array, which aliases env->slots.
    __atomic_store_n(&env->slots[index], &cell->value, __ATOMIC_RELEASE);
    if (old) {
        closureCellRelease(old);
    }
}

static pthread_once_t g_closure_env_destructor_once = PTHREAD_ONCE_INIT;
static _Atomic bool g_closure_env_destructor_registered = false;
static void registerClosureEnvDestructor(void) {
    pscalObjRegisterDestructor(TYPE_CLOSURE, closureEnvPayloadDestroy);
    pscalObjRegisterDestructor(TYPE_INTERFACE, closureEnvPayloadDestroy);
    atomic_store_explicit(&g_closure_env_destructor_registered, true, memory_order_release);
}

ClosureEnvPayload* createClosureEnv(uint16_t slot_count, VarType owner_type) {
    PSCAL_ENSURE_DESTRUCTOR(g_closure_env_destructor_registered, g_closure_env_destructor_once, registerClosureEnvDestructor);
    ClosureEnvPayload* env = (ClosureEnvPayload*)calloc(1, sizeof(ClosureEnvPayload));
    if (!env) {
        fprintf(stderr, "FATAL: Memory allocation failed in createClosureEnv\n");
        EXIT_FAILURE_HANDLER();
    }
    pscalObjHeaderInit(&env->header, owner_type);
    env->slot_count = slot_count;
    if (slot_count > 0) {
        env->slots = (Value**)calloc(slot_count, sizeof(Value*));
        if (!env->slots) {
            fprintf(stderr, "FATAL: Memory allocation failed in createClosureEnv slots\n");
            free(env);
            EXIT_FAILURE_HANDLER();
        }
    }
    return env;
}

void retainClosureEnv(ClosureEnvPayload* env) {
    if (!env) {
        return;
    }
    pscalObjRetain(&env->header);
}

void releaseClosureEnv(ClosureEnvPayload* env) {
    if (!env) {
        return;
    }
    pscalObjRelease(&env->header);
}

Value makeClosure(uint32_t entry_offset, struct Symbol_s* symbol, ClosureEnvPayload* env) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_CLOSURE;
    ClosureObj *co = pscalClosureObjCreate();
    pscalValueSetHeapPtrBits(&v, co);
    co->entry_offset = entry_offset;
    co->symbol = symbol;
    co->env = env;
    if (env) {
        retainClosureEnv(env);
    }
    return v;
}

Value makeInterface(AST* interfaceType, ClosureEnvPayload* payload) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_INTERFACE;
    InterfaceObj *iface = pscalInterfaceObjCreate();
    pscalValueSetHeapPtrBits(&v, iface);
    iface->type_def = interfaceType;
    iface->payload = payload;
    if (payload) {
        retainClosureEnv(payload);
    }
    return v;
}


// Token
/* Create a new token */
Token *newToken(TokenType type, const char *value, int line, int column) { // Added line, column
    Token *token = calloc(1, sizeof(Token));
    if (!token) {
        fprintf(stderr, "Memory allocation error in newToken\n");
        EXIT_FAILURE_HANDLER();
    }
    token->type = type;
    token->length = value ? strlen(value) : 0;
    if (value) {
        token->value = (char*)malloc(token->length + 1);
        if (!token->value) {
            fprintf(stderr, "Memory allocation error (token value) in newToken\n");
            free(token);
            EXIT_FAILURE_HANDLER();
        }
        memcpy(token->value, value, token->length + 1); // include terminator
    } else {
        token->value = NULL;
    }
    token->line = line;     // <<< SET LINE
    token->column = column; // <<< SET COLUMN
    token->is_char_code = false;
    token->char_code_value = 0;
    return token;
}

/* Copy a token */
Token *copyToken(const Token *orig_token) { // Renamed parameter to avoid conflict if any
    if (!orig_token) return NULL;
    Token *new_token = calloc(1, sizeof(Token));
    if (!new_token) { fprintf(stderr, "Memory allocation error in copyToken (Token struct)\n"); EXIT_FAILURE_HANDLER(); }

    new_token->type = orig_token->type;
    new_token->length = orig_token->length;
    new_token->is_char_code = orig_token->is_char_code;
    new_token->char_code_value = orig_token->char_code_value;
    if (orig_token->value) {
        new_token->value = (char*)malloc(orig_token->length + 1);
        if (!new_token->value) {
            fprintf(stderr, "Memory allocation error (token value) in copyToken\n");
            free(new_token);
            EXIT_FAILURE_HANDLER();
        }
        memcpy(new_token->value, orig_token->value, orig_token->length);
        new_token->value[orig_token->length] = '\0';
    } else {
        new_token->value = NULL;
    }
    new_token->line = orig_token->line;
    new_token->column = orig_token->column;
    new_token->display = orig_token->display;
    return new_token;
}

/* Free a token */
static PSCAL_THREAD_LOCAL Token **gTokenArena = NULL;
static PSCAL_THREAD_LOCAL size_t gTokenArenaCount = 0;
static PSCAL_THREAD_LOCAL size_t gTokenArenaCapacity = 0;

/* See core/token_arena.h. */
Token *tokenArenaTrack(Token *token) {
    if (token && gTokenArenaCount == gTokenArenaCapacity) {
        size_t capacity = gTokenArenaCapacity ? gTokenArenaCapacity * 2 : 256;
        Token **items = realloc(gTokenArena, sizeof(Token *) * capacity);
        if (!items) {
            return token; /* Not recorded: it outlives the run, which is harmless. */
        }
        gTokenArena = items;
        gTokenArenaCapacity = capacity;
    }
    if (token) {
        gTokenArena[gTokenArenaCount++] = token;
    }
    return token;
}

size_t tokenArenaMark(void) {
    return gTokenArenaCount;
}

void freeToken(Token *token);

void tokenArenaRelease(size_t mark) {
    while (gTokenArenaCount > mark) {
        freeToken(gTokenArena[--gTokenArenaCount]);
    }
    if (mark == 0) {
        free(gTokenArena);
        gTokenArena = NULL;
        gTokenArenaCapacity = 0;
    }
}

void freeToken(Token *token) {
    if (!token) return;
    if (token->value) {
        free(token->value); // Free the duplicated string
        token->value = NULL; // Prevent double-free
    }
    free(token); // Free the token struct itself
}

void freeProcedureTable(void) {
    freeScopeTables();
    if (!procedure_table) {
        return;
    }
    DEBUG_PRINT("[DEBUG SYMBOL] Freeing Procedure HashTable at %p.\n", (void*)procedure_table);

    for (int i = 0; i < HASHTABLE_SIZE; ++i) {
        Symbol *current_sym = procedure_table->buckets[i]; // current_sym is Symbol*
        while (current_sym) {
            Symbol *next_sym = current_sym->next; // Use Symbol's 'next' field

            #ifdef DEBUG
            fprintf(stderr, "[DEBUG FREE_PROC_TABLE] Freeing Symbol (routine) '%s' (AST @ %p type_def).\n",
                    current_sym->name ? current_sym->name : "?", (void*)current_sym->type_def);
            #endif
            
            if (current_sym->name) {
                free(current_sym->name);
                current_sym->name = NULL;
            }

            // The AST declaration is stored in type_def for Symbols in procedure_table
            if (current_sym->type_def) {
                // This AST node is a deep copy owned by this Symbol struct.
                freeAST(current_sym->type_def);
                current_sym->type_def = NULL;
            }

            if (current_sym->value) {
                freeValue(current_sym->value);
                free(current_sym->value);
                current_sym->value = NULL;
            }

            free(current_sym); // Free the Symbol struct itself
            
            current_sym = next_sym;
        }
        procedure_table->buckets[i] = NULL;
    }
    // free(procedure_table->buckets); // The buckets array is part of HashTable struct, not separately allocated
    free(procedure_table); // Free the HashTable struct itself
    procedure_table = NULL;
}

void freeTypeTable(void) {
    typeTableForget();
    TypeEntry *entry = type_table;
    while (entry) {
        TypeEntry *next = entry->next;
        free(entry->name); // Free the duplicated type name
        // AST node (entry->typeAST) is freed separately by freeTypeTableASTNodes
        free(entry); // Free the TypeEntry struct itself
        entry = next;
    }
    type_table = NULL;
    pscalNoteTypeTablesChanged(); // lookupTypeCached results may name freed nodes
}

void freeValue(Value *v) {
    if (!v) return;

//#ifdef DEBUG
//    fprintf(stderr, "[DEBUG] freeValue called for Value* at %p, type=%s\n",
 //           (void*)v, varTypeToString(v->type));
//    fflush(stderr); // Ensure debug message is printed immediately
//#endif
    switch (v->type) {
        case TYPE_VOID:
        case TYPE_INT32:
        case TYPE_DOUBLE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
        case TYPE_WIDECHAR:
        case TYPE_BYTE:
        case TYPE_WORD:
        case TYPE_NIL: // <<<< ADDED TYPE_NIL HERE
            // No heap data associated with the Value struct itself for these simple types.
            // For TYPE_POINTER, ptr_val itself is an address, not heap data owned by this Value.
            // The memory pointed *to* by a TYPE_POINTER is managed by new/dispose.
//#ifdef DEBUG
 //           fprintf(stderr, "[DEBUG]   No heap data to free for type %s directly within Value struct.\n", varTypeToString(v->type));
  //          fflush(stderr);
//#endif
            break;
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY:
            break; // stored inline in bits
        // long_double_box is the only heap data TYPE_LONG_DOUBLE owns.
        case TYPE_LONG_DOUBLE: {
            LongDoubleBox *box = PSCAL_VALUE_PTR(*v, LongDoubleBox);
            if (box) {
                pscalObjRelease(&box->header);
            }
            v->bits = pscalTagPointer(NULL);
            break;
        }
        case TYPE_ENUM: {
            EnumObj *e = PSCAL_VALUE_PTR(*v, EnumObj);
            if (e) {
                pscalObjRelease(&e->header);
            }
            pscalValueSetHeapPtrBits(v, NULL);
            break;
        }
        case TYPE_POINTER: {
            // For a Value struct of TYPE_POINTER, freeValue should NOT free the memory
            // that the pointer's address points to, in general -- that's the job of
            // dispose/FreeMem. Sentinel-tagged flavors are the deliberate exception:
            // OWNED_POINTER_SENTINEL/SERIALIZED_CHAR_PTR_SENTINEL DO own their target.
            // VM 2.0 Phase 4i: this check now reads ptr_val->base_type_node
            // (moved inside PointerObj) and must still happen HERE, before
            // pscalObjRelease, not in pointerObjDestroy's generic ObjHeader
            // dispatch -- multiple Values can share one PointerObj by the
            // time the last reference lets go, with no single "owning Value"
            // for a generic destructor to consult.
            PointerObj *po = PSCAL_VALUE_PTR(*v, PointerObj);
#ifdef DEBUG
            fprintf(stderr, "[DEBUG]   Releasing ptr_val for POINTER Value* at %p. Base type node (%p) is preserved. Pointed-to memory freed only for owning sentinels.\n",
                    (void*)v, (void*)(po ? po->base_type_node : NULL));
            fflush(stderr);
#endif
            if (po) {
                if (AS_POINTER(*v) && po->base_type_node == OWNED_POINTER_SENTINEL) {
                    Value* owned = AS_POINTER(*v);
                    freeValue(owned);
                    free(owned);
                } else if (AS_POINTER(*v) && po->base_type_node == SERIALIZED_CHAR_PTR_SENTINEL) {
                    free((char*)AS_POINTER(*v));
                }
                // VM 2.0 follow-up to dynamic_array_fresh_publish_race
                // (pscal-core f65432e): see PointerObj.retained_array's
                // comment (core/types.h) -- releases the reference this
                // pointer was keeping the target array's owning ArrayObj
                // alive with, independent of the sentinel handling above.
                // Released without dynamic_array_refcount_mutex, like any
                // other ArrayObj reference (TYPE_ARRAY below): the count is
                // atomic, and a last release destroys the array, whose
                // elements can hold pointers with retained arrays of their
                // own -- re-locking that non-recursive mutex here deadlocked.
                if (po->retained_array) {
                    ArrayObj *retained = po->retained_array;
                    po->retained_array = NULL;
                    pscalPointerReleaseArray(retained);
                }
                if (po->retained_string) {
                    pscalStorageUnpin(&po->retained_string->header);
                    po->retained_string = NULL;
                }
                pscalPointerReleaseOverlay(po);
                pscalObjRelease(&po->header);
            }
            pscalValueSetHeapPtrBits(v, NULL);
            break;
        }

        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            StringObj *s = PSCAL_VALUE_PTR(*v, StringObj);
            if (s) {
#ifdef DEBUG
                fprintf(stderr, "[DEBUG]   Releasing StringObj at %p (buffer '%s') for Value* %p\n",
                        (void*)s, s->buffer ? s->buffer : "<NULL>", (void*)v);
                fflush(stderr);
#endif
                pscalObjRelease(&s->header);
                pscalValueSetHeapPtrBits(v, NULL);
            } else {
#ifdef DEBUG
                fprintf(stderr, "[DEBUG]   StringObj pointer is NULL for Value* %p, nothing to free.\n", (void*)v);
                fflush(stderr);
#endif
            }
            break;
        }

        case TYPE_RECORD: {
            RecordObj *r = PSCAL_VALUE_PTR(*v, RecordObj);
#ifdef DEBUG
            fprintf(stderr, "[DEBUG]   Releasing RecordObj at %p for Value* at %p\n", (void*)r, (void*)v);
            fflush(stderr);
#endif
            if (r) {
                pscalObjRelease(&r->header);
            }
            pscalValueSetHeapPtrBits(v, NULL);
            break;
        }
        case TYPE_ARRAY: {
             // VM 2.0 Phase 4e/4f: pscalObjRelease unifies what used to be
             // two separate paths here (decrement-or-free for a dynamic
             // array's shared refcount vs. unconditionally free for a
             // static one) -- arrayObjDestroy only runs once the refcount
             // actually reaches zero, which is exactly the same outcome
             // for both cases. Safe without additional locking here
             // specifically because freeValue only ever runs on a Value
             // this thread already exclusively owns (e.g. replaceValueCell
             // in vm.c calls it on a local copy *after* releasing
             // value_cell_mutex/dynamic_array_refcount_mutex, not on the
             // shared cell itself) -- the torn-whole-struct race those
             // mutexes guard against is a concern for concurrent readers
             // of a *shared* cell, not for tearing down a value nothing
             // else can see anymore.
             ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
#ifdef DEBUG
             fprintf(stderr, "[DEBUG]   Releasing ArrayObj at %p for Value* at %p\n", (void*)a, (void*)v);
             fflush(stderr);
#endif
             if (a) {
                 pscalObjRelease(&a->header);
             }
             pscalValueSetHeapPtrBits(v, NULL);
             break;
        }
        case TYPE_FILE: {
            // Teardown (including the runtime-owned-stdio-wrapper check)
            // now lives in fileObjDestroy, run by pscalObjRelease only
            // once the last reference lets go -- matches freeValue's
            // treatment of every other boxed type this phase.
            FileObj *fo = PSCAL_VALUE_PTR(*v, FileObj);
            if (fo) {
                pscalObjRelease(&fo->header);
            }
            pscalValueSetHeapPtrBits(v, NULL);
            break; // Break from the switch statement
        }
        case TYPE_MEMORYSTREAM: {
              MStream *ms = PSCAL_VALUE_PTR(*v, MStream);
              if (ms) {
#ifdef DEBUG
                  fprintf(stderr, "[DEBUG freeValue] Releasing MStream for Value* %p. MStream* %p (refcount=%u)\n",
                          (void*)v, (void*)ms, atomic_load(&ms->header.refcount));
                  fflush(stderr);
#endif
                  releaseMStream(ms);
                  pscalValueSetHeapPtrBits(v, NULL);
              }
              break;
        }
        case TYPE_SET: { // VM 2.0 Phase 4c: SetObj carries its own ObjHeader
            SetObj *so = PSCAL_VALUE_PTR(*v, SetObj);
            if (so) {
#ifdef DEBUG
                fprintf(stderr, "[DEBUG]   Releasing SetObj at %p for Value* %p\n", (void*)so, (void*)v);
                fflush(stderr);
#endif
                pscalObjRelease(&so->header);
                pscalValueSetHeapPtrBits(v, NULL);
            }
            break;
        }
        case TYPE_INTERFACE: {
            // VM 2.0 Phase 4i checkpoint 3a: InterfaceObj is a plain
            // singly-owned allocation (no ObjHeader -- see its comment in
            // core/types.h), so this Value's copy is never shared with
            // another Value's (makeCopyOfValue allocates fresh per copy,
            // only the payload itself is retained/shared) -- always
            // safe to release the payload and free the wrapper directly.
            InterfaceObj *iface = PSCAL_VALUE_PTR(*v, InterfaceObj);
            if (iface) {
                if (iface->payload) {
                    releaseClosureEnv(iface->payload);
                }
                free(iface);
            }
            pscalValueSetHeapPtrBits(v, NULL);
            break;
        }
        case TYPE_CLOSURE: {
            ClosureObj *co = PSCAL_VALUE_PTR(*v, ClosureObj);
            if (co) {
                if (co->env) {
                    releaseClosureEnv(co->env);
                }
                free(co);
            }
            pscalValueSetHeapPtrBits(v, NULL);
            break;
        }
        case TYPE_TASK: {
            TaskObj *t = PSCAL_VALUE_PTR(*v, TaskObj);
            if (t) {
                pscalObjRelease(&t->header);
                pscalValueSetHeapPtrBits(v, NULL);
            }
            break;
        }
        case TYPE_CHANNEL: {
            ChannelObj *ch = PSCAL_VALUE_PTR(*v, ChannelObj);
            if (ch) {
                pscalObjRelease(&ch->header);
                pscalValueSetHeapPtrBits(v, NULL);
            }
            break;
        }
        case TYPE_MAP: {
            MapObj *m = PSCAL_VALUE_PTR(*v, MapObj);
            if (m) {
                pscalObjRelease(&m->header);
                pscalValueSetHeapPtrBits(v, NULL);
            }
            break;
        }
        // Add other types if they allocate memory pointed to by Value struct members
        default:
#ifdef DEBUG
             fprintf(stderr, "[DEBUG]   Unhandled type %s in freeValue for Value* %p\n", varTypeToString(v->type), (void*)v);
             fflush(stderr);
#endif
             break;
    }
    // Optionally mark type as VOID after freeing contents, but this might mask issues
    // if the Value struct is reused without proper reinitialization.
    // v->type = TYPE_VOID;
}

void dumpSymbol(Symbol *sym) {
    if (!sym) return;

    printf("Name: %s, Type: %s", sym->name, varTypeToString(sym->type));

    if (sym->value) {
        printf(", Value: ");
        switch (sym->type) {
            case TYPE_INT32:
                printf("%lld", VAL_INT(*sym->value));
                break;
            case TYPE_FLOAT:
                printf("%f", (double)VAL_REAL32(*sym->value));
                break;
            case TYPE_DOUBLE:
                printf("%f", VAL_REAL64(*sym->value));
                break;
            case TYPE_LONG_DOUBLE:
                printf("%Lf", VAL_REAL_LD(*sym->value));
                break;
            case TYPE_STRING:
            case TYPE_UNICODE_STRING: {
                StringObj *s = PSCAL_VALUE_PTR(*sym->value, StringObj);
                printf("\"%s\"", (s && s->buffer) ? s->buffer : "(null)");
                break;
            }
            case TYPE_CHAR:
            case TYPE_WIDECHAR:
                printf("'%c'", AS_CHAR(*sym->value));
                break;
            case TYPE_BOOLEAN:
                printf("%s", VAL_INT(*sym->value) ? "true" : "false");
                break;
            case TYPE_BYTE:
                printf("Byte %lld", VAL_INT(*sym->value));
                break;
            case TYPE_WORD:
                printf("Word %u", (unsigned int)VAL_INT(*sym->value));
                break;
            case TYPE_ENUM: {
                EnumObj *e = PSCAL_VALUE_PTR(*sym->value, EnumObj);
                printf("Enumerated Type '%s', Ordinal: %d",
                       (e && e->enum_name) ? e->enum_name : "?",
                       e ? e->ordinal : 0);
                break;
            }
            case TYPE_ARRAY: {
                ArrayObj *a = PSCAL_VALUE_PTR(*sym->value, ArrayObj);
                printf("Array[");
                for (int i = 0; a && i < a->dimensions; i++) {
                    printf("%d..%d", a->lower_bounds[i], a->upper_bounds[i]);
                    if (i < a->dimensions - 1) {
                        printf(", ");
                    }
                }
                printf("] of %s", varTypeToString(a ? a->element_type : TYPE_VOID));
                break;
            }
            case TYPE_RECORD: {
                printf("Record { ");
                RecordObj *rec = PSCAL_VALUE_PTR(*sym->value, RecordObj);
                FieldValue *fv = rec ? rec->fields : NULL;
                while (fv) {
                    const Value *fieldValue = fieldValueStorageConst(fv);
                    printf("%s: %s", fv->name, varTypeToString(fieldValue->type));
                    if (fieldValue->type == TYPE_ENUM) {
                        EnumObj *fe = PSCAL_VALUE_PTR(*fieldValue, EnumObj);
                        printf(" ('%s', Ordinal: %d)",
                               (fe && fe->enum_name) ? fe->enum_name : "?",
                               fe ? fe->ordinal : 0);
                    } else if (fieldValue->type == TYPE_STRING) {
                        StringObj *fs = PSCAL_VALUE_PTR(*fieldValue, StringObj);
                        printf(" (\"%s\")", (fs && fs->buffer) ? fs->buffer : "(null)");
                    }
                    fv = fv->next;
                    if (fv) {
                        printf(", ");
                    }
                }
                printf(" }");
                break;
            }
            case TYPE_FILE:
                printf("File (handle: %p)", (void *)PSCAL_VALUE_PTR(*sym->value, FileObj));
                break;
            case TYPE_MEMORYSTREAM:
                printf("MStream (size: %d)", PSCAL_VALUE_PTR(*sym->value, MStream)->size);
                break;
            case TYPE_TASK:
                printf("Task (threadId: %d)", PSCAL_VALUE_PTR(*sym->value, TaskObj)->threadId);
                break;
            case TYPE_CHANNEL: {
                ChannelObj *ch = PSCAL_VALUE_PTR(*sym->value, ChannelObj);
                printf("Channel (capacity: %zu, count: %zu, closed: %s)",
                       ch->capacity, ch->count, ch->closed ? "true" : "false");
                break;
            }
            case TYPE_NIL:
                 // A TYPE_NIL Value struct represents the absence of a pointer.
                 // It does not own any heap data itself (the ptr_val field is NULL).
                 // Therefore, there is nothing specific to free for a TYPE_NIL value.
                 // Just break and let the Value struct container potentially be freed by the caller.
                 #ifdef DEBUG
                 fprintf(stderr, "[DEBUG]   Handling TYPE_NIL in freeValue - no heap data to free.\n");
                 #endif
                 break; // No dynamic memory specific to the NIL type to free
            default:
                printf("(not printed)");
                break;
        }
    } else {
        printf(", Value: (null)");
    }

    printf("\n");
}

/*
 * debug_ast - A simple wrapper that begins dumping at the root with zero indent.
 */
void debugASTFile(AST *node) {
    dumpAST(node, 0);
}

bool pscalLibDirBesideExecutable(const char *language, char *out, size_t out_size) {
    char exe[PATH_MAX];
#if defined(__APPLE__)
    uint32_t exe_size = (uint32_t)sizeof(exe);
    if (_NSGetExecutablePath(exe, &exe_size) != 0) {
        return false;
    }
#elif defined(__linux__)
    ssize_t exe_len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (exe_len <= 0) {
        return false;
    }
    exe[exe_len] = '\0';
#else
    (void)exe;
    (void)language;
    (void)out;
    (void)out_size;
    return false;
#endif
#if defined(__APPLE__) || defined(__linux__)
    char resolved[PATH_MAX];
    if (!realpath(exe, resolved)) {
        return false;
    }
    /* Drop the binary's name, then the directory holding it. */
    for (int i = 0; i < 2; ++i) {
        char *slash = strrchr(resolved, '/');
        if (!slash) {
            return false;
        }
        *slash = '\0';
    }
    int written = snprintf(out, out_size, "%s/lib/%s", resolved, language);
    return written > 0 && (size_t)written < out_size;
#endif
}

/* Per run (per thread on iOS, where front ends run in threads). */
static PSCAL_THREAD_LOCAL char g_pascal_program_dir[PATH_MAX];

void pscalSetPascalProgramDir(const char *dir) {
    if (!dir) {
        g_pascal_program_dir[0] = '\0';
        return;
    }
    snprintf(g_pascal_program_dir, sizeof(g_pascal_program_dir), "%s", dir);
}

/* A program's own unit, beside it or in the current directory: <name>.pas,
 * .pp or .pl, the way Free Pascal finds one. NULL if there is none. */
static char *findLocalUnitFile(const char *unit_name) {
    const char *dirs[2] = {g_pascal_program_dir[0] ? g_pascal_program_dir : NULL, "."};
    static const char *const exts[] = {".pas", ".pp", ".pl"};
    for (size_t d = 0; d < 2; ++d) {
        if (!dirs[d]) continue;
        for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); ++e) {
            char path[PATH_MAX];
            int n = snprintf(path, sizeof(path), "%s/%s%s", dirs[d], unit_name, exts[e]);
            if (n <= 0 || (size_t)n >= sizeof(path)) continue;
            struct stat st;
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                return strdup(path);
            }
        }
        /* The name in the uses clause is lowercased, and a file system that
         * tells case apart would miss FpcHelper.pas: match the name in any
         * case, as Free Pascal does. */
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *entry;
        size_t name_len = strlen(unit_name);
        char *found = NULL;
        while (!found && (entry = readdir(dir)) != NULL) {
            if (strncasecmp(entry->d_name, unit_name, name_len) != 0) continue;
            for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); ++e) {
                if (strcasecmp(entry->d_name + name_len, exts[e]) != 0) continue;
                char path[PATH_MAX];
                int n = snprintf(path, sizeof(path), "%s/%s", dirs[d], entry->d_name);
                struct stat st;
                if (n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                    found = strdup(path);
                }
                break;
            }
        }
        closedir(dir);
        if (found) return found;
    }
    return NULL;
}

/* Adds a line about a folder to the list: it hasn't got the unit, or it isn't there (without a unit's name). */
static void noteFolderWithoutUnit(char **list, const char *folder, const char *unit_name) {
    size_t length = *list ? strlen(*list) : 0;
    size_t more = strlen(folder) + (unit_name ? strlen(unit_name) : 0) + sizeof("  -  (directory not found)\n");
    char *longer = realloc(*list, length + more);
    if (!longer) return;   /* It is for a message only. */
    if (unit_name) snprintf(longer + length, more, "  - %s (missing %s.pl)\n", folder, unit_name);
    else snprintf(longer + length, more, "  - %s (directory not found)\n", folder);
    *list = longer;
}

static char *searchUnitFile(const char *unit_name, char **looked_in) {
    if (*unit_name && !strchr(unit_name, '/')) {
        char *local = findLocalUnitFile(unit_name);
        if (local) return local;
    }
    char beside_binary[PATH_MAX];
    if (!pscalLibDirBesideExecutable("pascal", beside_binary, sizeof(beside_binary))) beside_binary[0] = '\0';
    const char *const folders[] = {
        getenv("PASCAL_LIB_DIR"), beside_binary, PSCAL_PASCAL_LIB_DIR, "./lib/pascal", "../lib/pascal",
        "../../lib/pascal", "../../../lib/pascal", "../../../../lib/pascal"
    };
    char *list = NULL;
    for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); ++i) {
        const char *folder = folders[i];
        if (!folder || !*folder) continue;
        struct stat info;
        if (stat(folder, &info) != 0 || !S_ISDIR(info.st_mode)) {
            noteFolderWithoutUnit(&list, folder, NULL);
            continue;
        }
        size_t size = strlen(folder) + strlen(unit_name) + sizeof("/.pl");
        char *file_name = malloc(size);
        if (!file_name) {
            fprintf(stderr, "Memory allocation error in findUnitFile\n");
            EXIT_FAILURE_HANDLER();
        }
        snprintf(file_name, size, "%s%s%s.pl", folder, folder[strlen(folder) - 1] == '/' ? "" : "/", unit_name);
        if (access(file_name, F_OK) == 0) {
            free(list);
            return file_name;
        }
        free(file_name);
        noteFolderWithoutUnit(&list, folder, unit_name);
    }

    /* Not an error here: most of what a Free Pascal program takes from
     * SysUtils, StrUtils or Math is built in, so the caller skips a unit
     * there is no file for (with a warning unless it knows the name). The
     * list of places looked in is for PSCAL_UNIT_DEBUG. */
    if (getenv("PSCAL_UNIT_DEBUG")) {
        fprintf(stderr, "Pascal unit '%s' not found. Searched paths:\n%s", unit_name, list ? list : "");
    }
    if (looked_in) *looked_in = list;
    else free(list);
    return NULL;
}

char *findUnitFile(const char *unit_name) {
    return searchUnitFile(unit_name, NULL);
}

char *pascalUnitFolders(const char *unit_name) {
    char *folders = NULL;
    free(searchUnitFile(unit_name, &folders));
    return folders;
}

static void ensureEnumMemberExported(AST* enum_type_node, AST* value_node, const char* unit_name) {
    if (!enum_type_node || !value_node || !value_node->token || !value_node->token->value) {
        return;
    }

    const char* member_name = value_node->token->value;
    Symbol* sym = lookupGlobalSymbol(member_name);
    if (sym) {
        Symbol* resolved = resolveSymbolAlias(sym);
        if (resolved) {
            bool conflict = false;
            if (resolved->value && resolved->type == TYPE_ENUM &&
                ENUM_TYPE_DEF(*resolved->value) &&
                ENUM_TYPE_DEF(*resolved->value) != enum_type_node) {
                conflict = true;
            } else if (resolved->type != TYPE_ENUM && resolved->type != TYPE_UNKNOWN) {
                conflict = true;
            }

            if (conflict) {
                const char* other_enum_name = NULL;
                EnumObj *resolved_enum = resolved->value ? PSCAL_VALUE_PTR(*resolved->value, EnumObj) : NULL;
                if (resolved_enum && resolved_enum->enum_name) {
                    other_enum_name = resolved_enum->enum_name;
                }
                fprintf(stderr,
                        "Error: Enum member '%s' from unit '%s' conflicts with existing symbol from %s%s%s.\n",
                        pscalPlainName(member_name),
                        unit_name ? unit_name : "(unknown)",
                        other_enum_name ? "enum '" : "unit ",
                        pscalPlainName(other_enum_name ? other_enum_name : "(unknown)"),
                        other_enum_name ? "'" : "");
                EXIT_FAILURE_HANDLER();
                return;
            }
        }
    }

    if (!sym) {
        insertGlobalSymbol(member_name, TYPE_ENUM, enum_type_node);
        sym = lookupGlobalSymbol(member_name);
    }

    sym = resolveSymbolAlias(sym);
    if (!sym) {
        return;
    }

    if (!sym->value) {
        sym->value = malloc(sizeof(Value));
        if (!sym->value) {
            fprintf(stderr, "Memory allocation failure while exporting enum member '%s'.\n", member_name);
            EXIT_FAILURE_HANDLER();
        }
        *(sym->value) = makeValueForType(TYPE_ENUM, enum_type_node, sym);
    }

    sym->type = TYPE_ENUM;
    sym->is_const = true;
    sym->value->type = TYPE_ENUM;
    pscalEnumEnsureObj(sym->value);
    EnumObj *exported_enum = PSCAL_VALUE_PTR(*sym->value, EnumObj);
    exported_enum->ordinal = value_node->i_val;
    exported_enum->enum_type_def = enum_type_node;

    const char* enum_name = enum_type_node->token ? enum_type_node->token->value : NULL;
    if (enum_name) {
        exported_enum->enum_name = pscalInternName(enum_name);
    }

    if (unit_name && *unit_name) {
        char qualified_name[MAX_SYMBOL_LENGTH * 2 + 2];
        snprintf(qualified_name, sizeof(qualified_name), "%s.%s", unit_name, member_name);
        toLowerString(qualified_name);
        insertGlobalAlias(qualified_name, sym);
    }
}

static void exportEnumMembersFromNode(AST* node, const char* unit_name) {
    if (!node || astNoRoomFor(node)) return;

    if (node->type == AST_TYPE_DECL) {
        AST* type_node = node->left;
        if (type_node && type_node->type == AST_TYPE_REFERENCE && type_node->right) {
            type_node = type_node->right;
        }
        if (type_node && type_node->type == AST_ENUM_TYPE) {
            for (int i = 0; i < type_node->child_count; i++) {
                AST* value_node = type_node->children[i];
                ensureEnumMemberExported(type_node, value_node, unit_name);
            }
        }
    }

    if (node->left) exportEnumMembersFromNode(node->left, unit_name);
    if (node->right) exportEnumMembersFromNode(node->right, unit_name);
    if (node->extra) exportEnumMembersFromNode(node->extra, unit_name);
    for (int i = 0; i < node->child_count; i++) {
        exportEnumMembersFromNode(node->children[i], unit_name);
    }
}

/* Enters a unit's enumeration values (interface and implementation) as
 * global constants, so the unit's own code compiles against them; linkUnit
 * does the same again, which finds them already there. */
void exportUnitEnumMembers(AST *unit_ast) {
    if (!unit_ast) return;
    const char* unit_name = unit_ast->token ? unit_ast->token->value : NULL;
    exportEnumMembersFromNode(unit_ast->left, unit_name);
    exportEnumMembersFromNode(unit_ast->extra, unit_name);
}

void linkUnit(AST *unit_ast, int recursion_depth) {
    if (!unit_ast) return;

    // The unit parser has built a temporary (unit-scoped) symbol list, unless the interface declares
    // types only, or the list has been entered by an earlier call.

    const char* unit_name_original = unit_ast->token ? unit_ast->token->value : NULL;

    exportEnumMembersFromNode(unit_ast->left, unit_name_original);

    // Walk the unit's symbol list and merge ONLY variables/constants into globals.
    Symbol *unit_symbol = unit_ast->symbol_table;
    while (unit_symbol) {

        // Skip procedures/functions (these live in procedure_table and are handled elsewhere).
        bool is_routine_symbol =
            (unit_symbol->type_def &&
            (unit_symbol->type_def->type == AST_PROCEDURE_DECL ||
             unit_symbol->type_def->type == AST_FUNCTION_DECL));
        // A function's symbol carries its result type, not its declaration: a
        // global of its name would give a variable called Sec the type of
        // Math's Sec.
        if (!is_routine_symbol && frontendIsPascal() && unit_symbol->name && unit_ast->left &&
            unit_ast->left->type == AST_COMPOUND) {
            for (int i = 0; i < unit_ast->left->child_count && !is_routine_symbol; i++) {
                AST *decl = unit_ast->left->children[i];
                is_routine_symbol = decl && decl->type == AST_FUNCTION_DECL && decl->token &&
                                    decl->token->value &&
                                    strcasecmp(decl->token->value, unit_symbol->name) == 0;
            }
        }
        if (is_routine_symbol) {
            DEBUG_PRINT("[DEBUG] linkUnit: Skipping routine symbol '%s' (type %s) from unit interface.\n",
                        unit_symbol->name, varTypeToString(unit_symbol->type));
            unit_symbol = unit_symbol->next;
            continue;
        }

        // Already present in globals?
        Symbol *existing_global = lookupGlobalSymbol(unit_symbol->name);
        if (existing_global) {
            DEBUG_PRINT("[DEBUG] linkUnit: '%s' already exists globally.\n", unit_symbol->name);

            // If the unit provided a constant value, update the existing global
            // using a DEEP COPY so updateSymbol can free its temp safely.
            if (unit_symbol->is_const && unit_symbol->value) {
                DEBUG_PRINT("[DEBUG] linkUnit: Updating existing global const '%s' from unit.\n",
                            unit_symbol->name);
                Value dup = makeCopyOfValue(unit_symbol->value);  // deep copy
                updateSymbol(unit_symbol->name, dup);             // updateSymbol will free dup
                existing_global->is_const = true;
            }

            if (unit_name_original && *unit_name_original) {
                char qualified_name[MAX_SYMBOL_LENGTH * 2 + 2];
                snprintf(qualified_name, sizeof(qualified_name), "%s.%s", unit_name_original, unit_symbol->name);
                toLowerString(qualified_name);
                insertGlobalAlias(qualified_name, existing_global);
            }

            unit_symbol = unit_symbol->next;
            continue;
        }

        // Insert a fresh global (Value is default-initialized inside insertGlobalSymbol).
        DEBUG_PRINT("[DEBUG] linkUnit: Inserting global '%s' (type %s) from unit.\n",
                    unit_symbol->name, varTypeToString(unit_symbol->type));
        insertGlobalSymbol(unit_symbol->name, unit_symbol->type, unit_symbol->type_def);

        Symbol *g = lookupGlobalSymbol(unit_symbol->name);
        if (!g) {
            fprintf(stderr, "Internal Error: Failed to find global '%s' after insertion.\n",
                    pscalPlainName(unit_symbol->name));
            EXIT_FAILURE_HANDLER();
        }
        DEBUG_PRINT("[DEBUG] linkUnit: Successfully inserted '%s'.\n", g->name);

        // If the unit symbol is a constant with a value, copy that value into the global now.
        if (unit_symbol->is_const && unit_symbol->value) {
            DEBUG_PRINT("[DEBUG] linkUnit: Copying constant value for '%s'.\n", unit_symbol->name);
            Value dup = makeCopyOfValue(unit_symbol->value);  // deep copy
            updateSymbol(unit_symbol->name, dup);             // updateSymbol will free dup
            g->is_const = true;
        }
        // If the unit symbol is an initialized array *variable* in the interface (rare),
        // copy its initial value too (deep copy). Constants were handled above already.
        else if (unit_symbol->type == TYPE_ARRAY && unit_symbol->value) {
            DEBUG_PRINT("[DEBUG] linkUnit: Copying initial array value for '%s'.\n",
                        unit_symbol->name);
            Value dup = makeCopyOfValue(unit_symbol->value);  // deep copy
            updateSymbol(unit_symbol->name, dup);             // updateSymbol will free dup
        }

        if (unit_name_original && *unit_name_original) {
            char qualified_name[MAX_SYMBOL_LENGTH * 2 + 2];
            snprintf(qualified_name, sizeof(qualified_name), "%s.%s", unit_name_original, unit_symbol->name);
            toLowerString(qualified_name);
            insertGlobalAlias(qualified_name, g);
        }

        // NOTE:
        // We intentionally do NOT perform additional manual per-type copying here.
        // updateSymbol(...) already handles all supported types (ENUM, SET, POINTER, etc.)
        // and takes ownership of the temporary deep-copied Value safely. Doing manual
        // re-copies after updateSymbol risks double-frees and is redundant.

        unit_symbol = unit_symbol->next;
    }

    // Done merging: free the temporary unit symbol list. Its Values are still owned by the unit
    // list and will be freed here; globals now own their own deep copies, so this is safe.
    if (unit_ast->symbol_table) {
        DEBUG_PRINT("[DEBUG] linkUnit: Freeing unit symbol table for '%s' at %p\n",
                    unit_ast->token ? unit_ast->token->value : "NULL",
                    (void*)unit_ast->symbol_table);
        freeUnitSymbolTable(unit_ast->symbol_table);
        unit_ast->symbol_table = NULL; // prevent double free when freeing the AST later
    }

    // Register types declared in the unit's interface (these ASTs are managed by the type table).
    AST *type_decl = unit_ast->right;
    while (type_decl && type_decl->type == AST_TYPE_DECL) {
        insertType(type_decl->token->value, type_decl->left);
        type_decl = type_decl->right;
    }

    // Add unqualified aliases for interface routines (procedure_table logic unchanged).
    AST *interface_compound_node = unit_ast->left;
    if (interface_compound_node && interface_compound_node->type == AST_COMPOUND) {
        DEBUG_PRINT("[DEBUG] linkUnit: Adding unqualified aliases for interface routines of unit '%s'.\n",
                    unit_ast->token ? unit_ast->token->value : "UNKNOWN_UNIT");

        for (int i = 0; i < interface_compound_node->child_count; i++) {
            AST *interface_decl_node = interface_compound_node->children[i];

            if (interface_decl_node && interface_decl_node->token &&
                (interface_decl_node->type == AST_PROCEDURE_DECL ||
                 interface_decl_node->type == AST_FUNCTION_DECL)) {

                const char* unq_orig = interface_decl_node->token->value;
                char unq_lower[MAX_ID_LENGTH + 1];
                strncpy(unq_lower, unq_orig, MAX_ID_LENGTH);
                unq_lower[MAX_ID_LENGTH] = '\0';
                toLowerString(unq_lower);

                const char* unit_name = unit_ast->token ? unit_ast->token->value : NULL;
                if (!unit_name) {
                    fprintf(stderr, "[ERROR] linkUnit: Cannot determine unit name for aliasing '%s'.\n", pscalPlainName(unq_orig));
                    continue;
                }

                char qualified_lower[MAX_ID_LENGTH * 2 + 2];
                snprintf(qualified_lower, sizeof(qualified_lower), "%s.%s", unit_name, unq_orig);
                toLowerString(qualified_lower);

                Symbol* qualified_proc_symbol = hashTableLookup(procedure_table, qualified_lower);
                qualified_proc_symbol = resolveSymbolAlias(qualified_proc_symbol);
                if (qualified_proc_symbol && qualified_proc_symbol->type_def &&
                    qualified_proc_symbol->type_def != (AST*)0x1) {

                    Symbol* existing_unq = hashTableLookup(procedure_table, unq_lower);
                    if (!existing_unq) {
                        DEBUG_PRINT("[DEBUG] linkUnit: Adding unqualified alias '%s' -> '%s'.\n",
                                    unq_lower, qualified_lower);
                        Symbol* alias_sym = (Symbol*)calloc(1, sizeof(Symbol));
                        if (!alias_sym) { EXIT_FAILURE_HANDLER(); }
                        alias_sym->name = strdup(unq_lower);
                        alias_sym->is_alias = true;
                        alias_sym->real_symbol = qualified_proc_symbol;
                        /* Copy metadata so the alias behaves like the real symbol during compilation */
                        alias_sym->type = qualified_proc_symbol->type;
                        alias_sym->arity = qualified_proc_symbol->arity;
                        alias_sym->locals_count = qualified_proc_symbol->locals_count;
                        alias_sym->bytecode_address = qualified_proc_symbol->bytecode_address;
                        alias_sym->is_defined = qualified_proc_symbol->is_defined;
                        hashTableInsert(procedure_table, alias_sym);
                    } else {
                        /* Update existing placeholder with real implementation details */
                        existing_unq->is_alias = true;
                        existing_unq->real_symbol = qualified_proc_symbol;
                        existing_unq->type = qualified_proc_symbol->type;
                        existing_unq->arity = qualified_proc_symbol->arity;
                        existing_unq->locals_count = qualified_proc_symbol->locals_count;
                        existing_unq->bytecode_address = qualified_proc_symbol->bytecode_address;
                        existing_unq->is_defined = qualified_proc_symbol->is_defined;
                    }
                } else {
                    DEBUG_PRINT("[WARN] linkUnit: No implementation for '%s'; cannot alias '%s'.\n",
                                qualified_lower, unq_lower);
                }
            }
        }
    }
}


// buildUnitSymbolTable traverses the interface AST node and creates a symbol table
// containing all exported symbols (variables, procedures, functions, types) for the unit.
// buildUnitSymbolTable traverses the unit's interface AST node and builds a linked list
// of Symbols for all exported constants, variables, and procedures/functions.
Symbol *buildUnitSymbolTable(AST *interface_ast) {
    if (!interface_ast || interface_ast->type != AST_COMPOUND) return NULL;

    Symbol *unitSymbols = NULL;
    Symbol **tail = &unitSymbols; // Pointer-to-pointer for efficient list appending

    // Iterate over all declarations in the interface.
    for (int i = 0; i < interface_ast->child_count; i++) {
        AST *decl = interface_ast->children[i];
        if (!decl) continue;

        Symbol *sym = NULL; // Symbol to potentially add

        switch(decl->type) {
            case AST_CONST_DECL: {
                if (!decl->token) break;
                // The constant's value, of its declared type: `X: Real = 3` is 3.0.
                Value v = evaluateTypedConstant(decl->left, decl->right);
                if (v.type == TYPE_VOID || v.type == TYPE_UNKNOWN) {
                    // An array's value: compileUnitInterface() enters it.
                    freeValue(&v);
                    break;
                }
                sym = malloc(sizeof(Symbol)); /* null check */
                if (!sym) { fprintf(stderr, "Malloc failed (Symbol) in buildUnitSymbolTable\n"); freeValue(&v); EXIT_FAILURE_HANDLER(); }

                sym->name = strdup(decl->token->value); /* null check */
                if (!sym->name) { fprintf(stderr, "Malloc failed (name) in buildUnitSymbolTable\n"); free(sym); freeValue(&v); EXIT_FAILURE_HANDLER(); }

                sym->value = malloc(sizeof(Value)); /* null check */
                if (!sym->value) { fprintf(stderr, "Malloc failed (Value) in buildUnitSymbolTable\n"); free(sym->name); free(sym); freeValue(&v); EXIT_FAILURE_HANDLER(); }

                *sym->value = makeCopyOfValue(&v); // deep copy the evaluated value
                sym->type = v.type;                // Use evaluated value's type
                sym->type_def = decl->right;       // Link to type node if present
                sym->is_const = true;              // Mark as constant
                sym->is_alias = false;
                sym->is_local_var = false;
                sym->is_inline = false;
                sym->closure_captures = false;
                sym->closure_escapes = false;
                sym->next = NULL;
                sym->enclosing = NULL;
                freeValue(&v); // Free the temporary value from eval
                break;
            }
            case AST_VAR_DECL: {
                 // Interface VARs typically represent external linkage in other systems.
                 // Here, we can add them to the unit's symbol table, but they won't
                 // have actual storage allocated unless the implementation part defines them.
                 // The main purpose here is to make their name and type known.
                 for (int j = 0; j < decl->child_count; j++) {
                     AST *varNode = decl->children[j];
                     if (!varNode || !varNode->token) continue;
                     DEBUG_PRINT("[DEBUG BUILD_UNIT_SYM] Adding interface VAR '%s' (type %s)\n", varNode->token->value, varTypeToString(decl->var_type));
                     Symbol *varSym = malloc(sizeof(Symbol)); /* null check */
                     if (!varSym) { /* error */ }
                     varSym->name = strdup(varNode->token->value); /* null check */
                      if (!varSym->name) { /* error */ }
                     varSym->type = decl->var_type;
                     varSym->type_def = decl->right; // Store type def link
                     varSym->value = NULL; // Interface VARs don't have values initially
                     varSym->is_const = false;
                     varSym->is_alias = false;
                     varSym->is_local_var = false; // Not local to the unit's execution scope yet
                     varSym->is_inline = false;
                     varSym->closure_captures = false;
                     varSym->closure_escapes = false;
                     varSym->next = NULL;
                     varSym->enclosing = NULL;

                     // Append to list
                     *tail = varSym;
                     tail = &varSym->next;
                 }
                 // Skip adding to list via 'sym' below
                 continue; // Process next declaration
             }
            case AST_PROCEDURE_DECL:
            case AST_FUNCTION_DECL: {
                if (!decl->token) break;
                sym = malloc(sizeof(Symbol)); /* null check */
                 if (!sym) { /* error */ }
                sym->name = strdup(decl->token->value); /* null check */
                 if (!sym->name) { /* error */ }

                // Determine type (return type for functions, VOID for procedures)
                if (decl->type == AST_FUNCTION_DECL && decl->right) {
                    sym->type = decl->right->var_type; // Use pre-annotated type
                    sym->type_def = decl->right;      // Link to return type node
                } else {
                    sym->type = TYPE_VOID;
                    sym->type_def = NULL;
                }
                sym->value = NULL; // Procedures/functions don't have a 'value' in this context
                sym->is_const = false;
                sym->is_alias = false;
                sym->is_local_var = false;
                sym->is_inline = decl->is_inline;
                sym->next = NULL;
                sym->enclosing = NULL;
                break;
            }
            default:
                // Skip other declaration types (e.g. TYPE_DECL)
                break;
        } // End switch

        // Append the created symbol (if any) to the list
        if (sym) {
            *tail = sym;
            tail = &sym->next;
        }
    } // End for loop

    return unitSymbols;
}

Value makeEnum(const char *enum_name, int ordinal) {
    Value v;
    memset(&v, 0, sizeof(Value));
    v.type = TYPE_ENUM;
    EnumObj *e = pscalEnumObjCreate();
    pscalValueSetHeapPtrBits(&v, e);
    e->enum_name = pscalInternName(enum_name);
    e->ordinal = ordinal;
    return v;
}


// getTerminalSize remains the same
int getTerminalSize(int *rows, int *cols) {
    // Default values in case of error or non-TTY
    *rows = 24; // Default height
    *cols = 80; // Default width

    if (!pscalRuntimeStdoutIsInteractive()) {
        return 0;
    }

    if (pscalRuntimeStdoutHasRealTTY()) {
        struct winsize ws;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1) {
            return -1; // Indicate an error occurred
        }
        if (ws.ws_row > 0 && ws.ws_col > 0) {
            *rows = ws.ws_row;
            *cols = ws.ws_col;
        }
        return 0;
    }

    const char *env_lines = getenv("LINES");
    const char *env_cols = getenv("COLUMNS");
    if (env_lines) {
        long value = strtol(env_lines, NULL, 10);
        if (value > 0 && value < INT_MAX) {
            *rows = (int)value;
        }
    }
    if (env_cols) {
        long value = strtol(env_cols, NULL, 10);
        if (value > 0 && value < INT_MAX) {
            *cols = (int)value;
        }
    }
    return 0;
}

void freeUnitSymbolTable(Symbol *symbol_table) {
    Symbol *current = symbol_table;
    while (current) {
        Symbol *next = current->next;
        if (current->name) {
            free(current->name);
        }
        // Only free the value if it's not NULL (i.e., for constants built here)
        if (current->value) {
            freeValue(current->value); // Free the deep-copied value content
            free(current->value);      // Free the Value struct itself
        }
        free(current); // Free the Symbol struct
        current = next;
    }
}

void toLowerString(char *str) {
    if (!str) return;
    for (int i = 0; str[i]; i++) {
        str[i] = tolower(str[i]);
    }
}

// printValueToStream follows at most this many pointers deep (a linked
// structure can point back at itself).
#define PRINT_POINTER_MAX_DEPTH 4
static PSCAL_PER_THREAD int s_printPointerDepth = 0;

/* The declaration of the enumeration a value belongs to, or NULL. */
static AST *enumDeclarationOf(const Value *v) {
    if (!v || VALUE_TYPE(*v) != TYPE_ENUM) return NULL;
    EnumObj *eo = PSCAL_VALUE_PTR(*v, EnumObj);
    if (!eo) return NULL;
    const char *type_name = eo->enum_name ? eo->enum_name
                                          : (eo->enum_meta ? eo->enum_meta->name : NULL);
    AST *type = eo->enum_type_def;
    if (!type && type_name) type = lookupType(type_name);
    for (int hops = 0; type && type->type != AST_ENUM_TYPE && hops < 8; hops++) {
        type = type->type != AST_TYPE_DECL && type->type != AST_TYPE_REFERENCE ? NULL : type->left ? type->left : type->right;
    }
    return type && type->type == AST_ENUM_TYPE ? type : NULL;
}

/* How many members the value's enumeration has, or -1 when that isn't known. */
int pscalEnumMemberCount(const Value *v) {
    if (v && VALUE_TYPE(*v) == TYPE_ENUM && ENUM_META(*v)) return ENUM_META(*v)->member_count;
    AST *type = enumDeclarationOf(v);
    return type ? type->child_count : -1;
}

int pscalEnumOrdinalOf(const Value *v, const char *name, size_t length) {
    AST *enum_ast = enumDeclarationOf(v);
    for (int i = 0; enum_ast && i < enum_ast->child_count; i++) {
        AST *member = enum_ast->children[i];
        if (!member || !member->token || !member->token->value) continue;
        const char *plain = pscalPlainName(member->token->value);
        if (strlen(plain) == length && strncasecmp(plain, name, length) == 0) return i;
    }
    return -1;
}

/* The name an enumeration value's ordinal has in its declaration, spelled as
 * the source spells it (Token.display), or NULL when the value has no
 * declaration to look in or the ordinal is outside it. */
const char *pscalEnumValueName(const Value *v) {
    AST *enum_ast = enumDeclarationOf(v);
    if (!enum_ast) return NULL;
    int ordinal = PSCAL_VALUE_PTR(*v, EnumObj)->ordinal;
    if (ordinal < 0 || ordinal >= enum_ast->child_count) return NULL;
    AST *val_node = enum_ast->children[ordinal];
    if (!val_node || !val_node->token || !val_node->token->value) return NULL;
    return val_node->token->display ? val_node->token->display : val_node->token->value;
}

void printValueToStream(Value v, FILE *stream) {
    if (!stream) {
        stream = stdout;
    }

    switch (v.type) {
        case TYPE_INT8:
            fprintf(stream, "%hhd", (int8_t)VAL_INT(v));
            break;
        case TYPE_UINT8:
            fprintf(stream, "%hhu", (uint8_t)VAL_UINT(v));
            break;
        case TYPE_INT16:
            fprintf(stream, "%hd", (int16_t)VAL_INT(v));
            break;
        case TYPE_UINT16:
            fprintf(stream, "%hu", (uint16_t)VAL_UINT(v));
            break;
        case TYPE_INT32:
            fprintf(stream, "%lld", VAL_INT(v));
            break;
        case TYPE_UINT32:
            fprintf(stream, "%u", (uint32_t)VAL_UINT(v));
            break;
        case TYPE_INT64:
            fprintf(stream, "%lld", VAL_INT(v));
            break;
        case TYPE_CURRENCY: {
            char *text = pscalFormatFpcCurrency((int64_t)v.bits, -1, -1);
            if (text) {
                fputs(text, stream);
                free(text);
            }
            break;
        }
        case TYPE_UINT64:
            fprintf(stream, "%llu", VAL_UINT(v));
            break;
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            if (frontendIsAether()) {
                /* D74: the shortest round-trip form, not six decimals. */
                double dv = v.type == TYPE_FLOAT ? (double)VAL_REAL32(v)
                          : v.type == TYPE_DOUBLE ? VAL_REAL64(v) : (double)VAL_REAL_LD(v);
                char rb[64];
                pscalFormatRealRepr(dv, rb, sizeof(rb));
                fputs(rb, stream);
            } else if (frontendIsPascal()) {
                long double lv = v.type == TYPE_FLOAT ? (long double)VAL_REAL32(v)
                               : v.type == TYPE_DOUBLE ? (long double)VAL_REAL64(v) : VAL_REAL_LD(v);
                char *txt = pscalFormatFpcRealScientific(lv, v.type == TYPE_FLOAT, -1);
                if (txt) { fputs(txt, stream); free(txt); }
            } else if (v.type == TYPE_FLOAT) {
                fprintf(stream, "%f", (double)VAL_REAL32(v));
            } else if (v.type == TYPE_DOUBLE) {
                fprintf(stream, "%f", VAL_REAL64(v));
            } else {
                fprintf(stream, "%Lf", VAL_REAL_LD(v));
            }
            break;
        case TYPE_BOOLEAN:
            if (gUppercaseBooleans) {
                fprintf(stream, "%s", VAL_INT(v) ? "TRUE" : "FALSE");
            } else {
                fprintf(stream, "%s", VAL_INT(v) ? "true" : "false");
            }
            break;
        case TYPE_CHAR:
        {
            if (AS_CHAR(v) >= 0 && AS_CHAR(v) <= 0xFF && (AS_CHAR(v) < 0x80 || pascalStreamTakesRawBytes(stream))) {
                fputc(AS_CHAR(v), stream);
                break;
            }
            char utf8[5];
            size_t len = encodePascalCharUtf8(AS_CHAR(v), utf8);
            fwrite(utf8, 1, len, stream);
            break;
        }
        case TYPE_WIDECHAR:
        {
            char utf8[5];
            size_t len = encodeUtf8Codepoint((uint32_t)AS_CHAR(v), utf8);
            fwrite(utf8, 1, len, stream);
            break;
        }
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            StringObj *s = PSCAL_VALUE_PTR(v, StringObj);
            if (s && s->buffer) {
                writePascalText(stream, s->buffer, strlen(s->buffer));
            } else {
                fprintf(stream, "(null string)");
            }
            break;
        }
        case TYPE_NIL:
            fprintf(stream, "nil");
            break;
        case TYPE_POINTER: {
            PointerObj *po = PSCAL_VALUE_PTR(v, PointerObj);
            fprintf(stream, "POINTER(@%p -> ", (void*)(po ? AS_POINTER(v) : NULL));
            if (po && AS_POINTER(v) && isPointerSentinel(po->base_type_node) &&
                po->base_type_node != OWNED_POINTER_SENTINEL) {
                // A character/byte/opaque address, not a Value.
                fprintf(stream, "...");
            } else if (po && AS_POINTER(v)) { // If it's not a nil pointer, try to print what it points to
                // Pointer targets can form cycles (p^.next := p), so only a
                // few levels are followed.
                if (s_printPointerDepth >= PRINT_POINTER_MAX_DEPTH) {
                    fprintf(stream, "...");
                } else {
                    s_printPointerDepth++;
                    printValueToStream(*AS_POINTER(v), stream); // Recursive call
                    s_printPointerDepth--;
                }
            } else {
                fprintf(stream, "NIL_TARGET");
            }
            fprintf(stream, ")");
            break;
        }
        case TYPE_INTERFACE: {
            InterfaceObj *iface = PSCAL_VALUE_PTR(v, InterfaceObj);
            const char* name = "<anonymous interface>";
            if (iface && iface->type_def && iface->type_def->token && iface->type_def->token->value) {
                name = iface->type_def->token->value;
            }
            fprintf(stream, "INTERFACE(%s)", name);
            break;
        }
        case TYPE_ARRAY: {
            // VM 2.0 Phase 4e/4f: array metadata now lives in the ArrayObj
            // wrapper, not directly on v -- see core/types.h.
            ArrayObj *a = PSCAL_VALUE_PTR(v, ArrayObj);
            fprintf(stream, "ARRAY(dims:%d, base_type:%s, elements_at:%p)",
                    a ? ARRAY_DIMENSIONS(v) : 0,
                    varTypeToString(a ? ARRAY_ELEMENT_TYPE(v) : TYPE_VOID),
                    (void*)(a ? AS_ARRAY(v) : NULL));
            // For a more detailed print, you'd iterate based on dimensions and bounds.
            break;
        }
        case TYPE_RECORD: {
            fprintf(stream, "RECORD{");
            RecordObj *rec = PSCAL_VALUE_PTR(v, RecordObj);
            FieldValue *field = rec ? rec->fields : NULL;
            bool first_field = true;
            while (field) {
                if (!first_field) {
                    fprintf(stream, "; ");
                }
                fprintf(stream, "%s: ", field->name ? field->name : "?");
                printValueToStream(*fieldValueStorage(field), stream);
                first_field = false;
                field = field->next;
            }
            fprintf(stream, "}");
            break;
        }
        case TYPE_ENUM: {
            EnumObj *eo = PSCAL_VALUE_PTR(v, EnumObj);
            const char *type_name = (eo && eo->enum_name) ?
                eo->enum_name :
                ((eo && eo->enum_meta) ? eo->enum_meta->name : NULL);
            const char *member_name = pscalEnumValueName(&v);
            int ordinal = eo ? eo->ordinal : 0;
            if (member_name) {
                fprintf(stream, "%s", member_name);
            } else {
                fprintf(stream, "ENUM(%s, ord: %d)",
                        type_name ? type_name : "<type_unknown>",
                        ordinal);
            }
            break;
        }
        case TYPE_SET: {
            SetObj *so = PSCAL_VALUE_PTR(v, SetObj);
            if (!so) {
                fprintf(stream, "SET(size:0, values:[])");
                break;
            }
            pscalSetList(so);
            fprintf(stream, "SET(size:%d, values:[", so->set_size);
            for(int i = 0; i < so->set_size; ++i) {
                fprintf(stream, "%lld%s", so->set_values[i], (i == so->set_size - 1) ? "" : ", ");
            }
            fprintf(stream, "])");
            break;
        }
        case TYPE_FILE: {
            FileObj *fo = PSCAL_VALUE_PTR(v, FileObj);
            if (fo && fo->filename) {
                fprintf(stream, "FILE(%s, handle: %p)", fo->filename, (void*)fo);
            } else {
                fprintf(stream, "FILE(UNNAMED, handle: %p)", (void*)fo);
            }
            break;
        }
        case TYPE_MEMORYSTREAM: {
            MStream *ms = PSCAL_VALUE_PTR(v, MStream);
            if (ms) {
                // Corrected format specifiers for int members of MStream
                fprintf(stream, "MSTREAM(size:%d, cap:%d, data:%p)",
                        ms->size,
                        ms->capacity,
                        (void*)ms->buffer);
            } else {
                fprintf(stream, "MSTREAM(NULL)");
            }
            break;
        }
        case TYPE_BYTE:
            fprintf(stream, "%lld", VAL_INT(v) & 0xFF);
            break;
        case TYPE_WORD:
            fprintf(stream, "%lld", VAL_INT(v) & 0xFFFF);
            break;
        case TYPE_CLOSURE: {
            ClosureObj *co = PSCAL_VALUE_PTR(v, ClosureObj);
            fprintf(stream, "CLOSURE(entry=%u", co ? co->entry_offset : 0);
            if (co && co->symbol && co->symbol->name) {
                fprintf(stream, ", symbol=%s", co->symbol->name);
            }
            if (co && co->env) {
                fprintf(stream, ", env=%p, slots=%u, ref=%u)",
                        (void*)co->env,
                        (unsigned)co->env->slot_count,
                        atomic_load(&co->env->header.refcount));
            } else {
                fprintf(stream, ", env=NULL)");
            }
            break;
        }
        case TYPE_THREAD:
            fprintf(stream, "%lld", VAL_INT(v));
            break;
        case TYPE_TASK: {
            TaskObj *t = PSCAL_VALUE_PTR(v, TaskObj);
            fprintf(stream, "TASK(threadId=%d)", t ? t->threadId : -1);
            break;
        }
        case TYPE_CHANNEL: {
            ChannelObj *ch = PSCAL_VALUE_PTR(v, ChannelObj);
            if (ch) {
                fprintf(stream, "CHANNEL(capacity=%zu, count=%zu, closed=%s)",
                        ch->capacity, ch->count, ch->closed ? "true" : "false");
            } else {
                fprintf(stream, "CHANNEL(nil)");
            }
            break;
        }
        case TYPE_MAP:
            pscalMapPrint(stream, PSCAL_VALUE_PTR(v, MapObj));
            break;
        case TYPE_VOID:
            fprintf(stream, "<VOID_TYPE>");
            break;
        default:
            fprintf(stream, "<UnknownType:%s>", varTypeToString(v.type));
            break;
    }
}
Value makeCopyOfValue(const Value *src) {
    Value v;
    v = *src;  // shallow copy to start

    switch (src->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            // `v = *src` above left v's bits ALIASING src's StringObj --
            // capture what's needed from src's StringObj before
            // overwriting with a fresh one; never mutate the aliased
            // pointer in place.
            StringObj *src_s = PSCAL_VALUE_PTR(*src, StringObj);
            int src_max_length = src_s ? src_s->max_length : -1;
            const char *src_buffer = src_s ? src_s->buffer : NULL;
            StringObj *s = pscalStringObjCreate(src_max_length, src->type);
            pscalValueSetHeapPtrBits(&v, s);
            if (src_max_length > 0) {
                s->buffer = malloc((size_t)src_max_length + 1);
                if (!s->buffer) {
                    fprintf(stderr, "Memory allocation failed in makeCopyOfValue (string)\n");
                    EXIT_FAILURE_HANDLER();
                }
                if (src_buffer) {
                    strncpy(s->buffer, src_buffer, (size_t)src_max_length);
                    s->buffer[src_max_length] = '\0';
                } else {
                    s->buffer[0] = '\0';
                }
            } else if (src_buffer) {
                size_t len = strlen(src_buffer);
                s->buffer = malloc(len + 1);
                if (!s->buffer) {
                    fprintf(stderr, "Memory allocation failed in makeCopyOfValue (string)\n");
                    EXIT_FAILURE_HANDLER();
                }
                strcpy(s->buffer, src_buffer);
            } else {
                s->buffer = NULL;
            }
            break;
        }
        case TYPE_ENUM: {
            // `v = *src` above left v's bits ALIASING src->enum_val --
            // capture what's needed from src's EnumObj before overwriting
            // with a fresh one; never mutate the aliased pointer in
            // place. enum_meta is copied as-is (a non-owned,
            // shared/interned pointer -- see EnumObj's comment).
            EnumObj *src_enum = PSCAL_VALUE_PTR(*src, EnumObj);
            EnumObj *e = pscalEnumObjCreate();
            pscalValueSetHeapPtrBits(&v, e);
            e->enum_meta = src_enum ? src_enum->enum_meta : NULL;
            e->ordinal = src_enum ? src_enum->ordinal : 0;
            e->enum_name = src_enum ? src_enum->enum_name : NULL; // interned, shared
            e->enum_type_def = src_enum ? src_enum->enum_type_def : NULL;
            break;
        }
        case TYPE_RECORD: {
            // `v = *src` above left v's bits ALIASING src->record_val --
            // read src's fields before overwriting with a fresh wrapper,
            // never mutate the aliased pointer in place.
            RecordObj *src_rec = PSCAL_VALUE_PTR(*src, RecordObj);
            RecordObj *r = pscalRecordObjCopy(src_rec);
            pscalValueSetHeapPtrBits(&v, r);
            break;
        }
        case TYPE_ARRAY: {
            // `v = *src` above left v's bits ALIASING src->array_val.
            // For the dynamic (shared) case that's exactly what we want --
            // just retain it below. For the static (deep-copy) case,
            // overwrite it with a fresh ArrayObj before touching anything,
            // same pattern as TYPE_STRING/TYPE_SET above.
            ArrayObj *s = PSCAL_VALUE_PTR(*src, ArrayObj);
            if (!s) {
                pscalValueSetHeapPtrBits(&v, NULL);
                break;
            }

            if (s->is_dynamic) {
                // Reference semantics: share the same ArrayObj. Still
                // taken under dynamic_array_refcount_mutex -- see
                // core/types.h's ArrayObj comment for why this pairing
                // with replaceValueCell/copyDynamicArraySnapshotValue's
                // locking isn't retired yet; only the counter mechanism
                // (now atomic, via pscalObjRetain) replaces the old
                // manual (*array_refcount)++.
                pthread_mutex_lock(&dynamic_array_refcount_mutex);
                pscalObjRetain(&s->header);
                pthread_mutex_unlock(&dynamic_array_refcount_mutex);
                pscalValueSetHeapPtrBits(&v, s);
                break;
            }

            ArrayObj *out = pscalArrayObjCreate();
            pscalValueSetHeapPtrBits(&v, out);
            out->element_type = s->element_type;
            out->element_type_def = s->element_type_def;
            out->is_packed = s->is_packed;
            out->is_bitpacked = s->is_bitpacked;
            out->is_dynamic = false;
            out->dimensions = s->dimensions;
            out->lower_bound = s->lower_bound;
            out->upper_bound = s->upper_bound;

            int total = 1;
            if (out->dimensions > 0 && s->lower_bounds && s->upper_bounds) {
                out->lower_bounds = malloc(sizeof(int) * s->dimensions);
                out->upper_bounds = malloc(sizeof(int) * s->dimensions);
                if (!out->lower_bounds || !out->upper_bounds) {
                    fprintf(stderr, "Memory allocation failed in makeCopyOfValue (array bounds)\n");
                    EXIT_FAILURE_HANDLER();
                }

                for (int i = 0; i < s->dimensions; i++) {
                    out->lower_bounds[i] = s->lower_bounds[i];
                    out->upper_bounds[i] = s->upper_bounds[i];
                    int size_i = (out->upper_bounds[i] - out->lower_bounds[i] + 1);
                    if (size_i <= 0) { total = 0; break; }
                    if (__builtin_mul_overflow(total, size_i, &total)) { total = -1; break; }
                }
            } else {
                total = 0;
            }

            if (total > 0) {
                if (out->is_packed) {
                    out->raw = (uint8_t*)calloc((size_t)total, sizeof(uint8_t));
                    if (!out->raw) {
                        fprintf(stderr, "Memory allocation failed in makeCopyOfValue (array raw)\n");
                        EXIT_FAILURE_HANDLER();
                    }
                    if (s->raw) {
                        memcpy(out->raw, s->raw, (size_t)total);
                    }
                } else if (s->elements) {
                    out->elements = malloc(sizeof(Value) * (size_t)total);
                    if (!out->elements) {
                        fprintf(stderr, "Memory allocation failed in makeCopyOfValue (array elements)\n");
                        EXIT_FAILURE_HANDLER();
                    }
                    for (int i = 0; i < total; i++) {
                        out->elements[i] = makeCopyOfValue(&s->elements[i]);
                    }
                }
            } else if (total < 0) {
                fprintf(stderr, "Error: Array size overflow during copy.\n");
                out->dimensions = 0;
                free(out->lower_bounds); out->lower_bounds = NULL;
                free(out->upper_bounds); out->upper_bounds = NULL;
            }
            break;
        }
        // TYPE_CHAR/TYPE_WIDECHAR: the `v = *src` shallow copy above
        // already carried `bits` (a self-contained immediate tag, no
        // heap pointer to alias) over correctly -- nothing left to do.
        case TYPE_MEMORYSTREAM: {
            MStream *src_ms = PSCAL_VALUE_PTR(*src, MStream);
            pscalValueSetHeapPtrBits(&v, NULL);
            if (src_ms) {
                MStream *ms = malloc(sizeof(MStream));
                if (!ms) {
                    fprintf(stderr, "Memory allocation failed in makeCopyOfValue (mstream)\n");
                    EXIT_FAILURE_HANDLER();
                }
                pscalObjHeaderInit(&ms->header, TYPE_MEMORYSTREAM);
                pscalValueSetHeapPtrBits(&v, ms);
                ms->buffer = NULL;
                ms->size = src_ms->size;
                ms->capacity = 0;
                if (src_ms->buffer && src_ms->size >= 0) {
                    size_t copy_size = (size_t)src_ms->size + 1;
                    ms->buffer = malloc(copy_size);
                    if (!ms->buffer) {
                        free(ms);
                        fprintf(stderr, "Memory allocation failed in makeCopyOfValue (mstream buffer)\n");
                        EXIT_FAILURE_HANDLER();
                    }
                    memcpy(ms->buffer, src_ms->buffer, copy_size);
                    ms->capacity = (int)copy_size;
                }
            }
            break;
        }
        case TYPE_SET: {
            // `v = *src` above left v's bits ALIASING src->set_val -- must
            // replace it with a fresh SetObj before touching anything,
            // never mutate the aliased pointer in place (that would
            // corrupt src's own SetObj).
            SetObj *src_set = pscalSetList(PSCAL_VALUE_PTR(*src, SetObj));
            SetObj *so = pscalSetObjCreate();
            pscalValueSetHeapPtrBits(&v, so);
            if (src_set && src_set->set_size > 0 && src_set->set_values != NULL) {
                size_t array_size_bytes = sizeof(long long) * (size_t)src_set->set_size;
                so->set_values = malloc(array_size_bytes);
                if (!so->set_values) {
                    freeValue(&v);
                    fprintf(stderr,
                            "Memory allocation failed in makeCopyOfValue (set)\n");
                    EXIT_FAILURE_HANDLER();
                }
                memcpy(so->set_values, src_set->set_values, array_size_bytes);
                so->set_size = src_set->set_size;
                so->capacity = src_set->set_size; // exact-fit copy
                // Its bits too, if the source's are good for its list.
                int bst = atomic_load_explicit(&src_set->bits_state, memory_order_acquire);
                if ((bst == 1 || bst == 2) &&
                    atomic_load_explicit(&src_set->bits_for, memory_order_relaxed) == src_set->set_values &&
                    atomic_load_explicit(&src_set->bits_n, memory_order_relaxed) == src_set->set_size) {
                    for (int bi = 0; bi < 4; bi++)
                        atomic_store_explicit(&so->bits[bi], atomic_load_explicit(&src_set->bits[bi], memory_order_relaxed), memory_order_relaxed);
                    atomic_store_explicit(&so->bits_for, so->set_values, memory_order_relaxed);
                    atomic_store_explicit(&so->bits_n, so->set_size, memory_order_relaxed);
                    atomic_store_explicit(&so->bits_state, (unsigned char)bst, memory_order_relaxed);
                }
            }
            break;
        }
        case TYPE_INTERFACE: {
            // `v = *src` above left v's bits ALIASING src->interface (a
            // plain pointer copy). InterfaceObj has no ObjHeader/
            // refcount of its own (see its comment in core/types.h) --
            // freeValue frees the wrapper directly and unconditionally,
            // so two Values must never share one wrapper instance.
            // Allocate a FRESH wrapper and copy the plain fields over;
            // the payload itself (the actually-shared, actually-
            // refcounted resource) is retained, matching pre-4i
            // behavior exactly.
            InterfaceObj *src_io = PSCAL_VALUE_PTR(*src, InterfaceObj);
            InterfaceObj *iface = pscalInterfaceObjCreate();
            pscalValueSetHeapPtrBits(&v, iface);
            if (src_io) {
                iface->type_def = src_io->type_def;
                iface->payload = src_io->payload;
                if (iface->payload) {
                    retainClosureEnv(iface->payload);
                }
            }
            break;
        }
        case TYPE_CLOSURE: {
            ClosureObj *src_co = PSCAL_VALUE_PTR(*src, ClosureObj);
            ClosureObj *co = pscalClosureObjCreate();
            pscalValueSetHeapPtrBits(&v, co);
            if (src_co) {
                co->entry_offset = src_co->entry_offset;
                co->symbol = src_co->symbol;
                co->env = src_co->env;
                if (co->env) {
                    retainClosureEnv(co->env);
                }
            }
            break;
        }
        case TYPE_TASK: {
            // Unlike TYPE_CLOSURE above, a Task has no per-copy fields worth
            // duplicating -- its whole identity IS the pool slot it names,
            // so every copy must retain-and-share the SAME TaskObj (see its
            // comment in core/types.h), not allocate a fresh wrapper.
            TaskObj *t = PSCAL_VALUE_PTR(*src, TaskObj);
            pscalValueSetHeapPtrBits(&v, NULL);
            if (t) {
                pscalObjRetain(&t->header);
                pscalValueSetHeapPtrBits(&v, t);
            }
            break;
        }
        case TYPE_CHANNEL: {
            // Same reasoning as TYPE_TASK just above: a channel's whole
            // identity is the shared buffer, so every copy must retain-and-
            // share the SAME ChannelObj (see its comment in core/types.h),
            // not allocate a fresh wrapper.
            ChannelObj *ch = PSCAL_VALUE_PTR(*src, ChannelObj);
            pscalValueSetHeapPtrBits(&v, NULL);
            if (ch) {
                pscalObjRetain(&ch->header);
                pscalValueSetHeapPtrBits(&v, ch);
            }
            break;
        }
        case TYPE_MAP: {
            // A map is a value (Aether D68): a copy is a fresh MapObj. The
            // cheap retain-and-share copy is copyValueForStack's; a write
            // through a shared one clones here via valueEnsureUnique.
            MapObj *src_m = PSCAL_VALUE_PTR(*src, MapObj);
            pscalValueSetHeapPtrBits(&v, src_m ? pscalMapClone(src_m) : NULL);
            break;
        }
        case TYPE_POINTER: {
            // `v = *src` above left v's bits ALIASING src->ptr_val --
            // corrected from an earlier draft that kept this a bare,
            // unretained alias (matching TYPE_FILE's pattern at the time).
            // That draft was wrong for pointers specifically: unlike TYPE_FILE
            // arguments (which CALL_BUILTIN's cleanup then skipped
            // freeValue for), a transient TYPE_POINTER copy gets
            // freeValue'd directly and unconditionally by plenty of other
            // opcodes (SET_INDIRECT among them) that have no such skip --
            // confirmed by hitting exactly this: `px := @x; px^ := 99;`
            // crashed because px^'s read pushed a bare-aliased copy of
            // px's own PointerObj, and freeValue on that transient copy
            // released px's real, persistent wrapper out from under it.
            // Every copy must therefore be a genuinely independent
            // PointerObj (refcount 1, never shared) -- matching the
            // original design note's "copy-on-construct" mandate, which
            // this reinstates. SERIALIZED_CHAR_PTR_SENTINEL additionally
            // deep-copies the string itself (it always has), since that
            // flavor owns its target the same way OWNED_POINTER_SENTINEL
            // owns its pointee.
            PointerObj *src_po = PSCAL_VALUE_PTR(*src, PointerObj);
            void *src_address = (src_po && AS_POINTER(*src)) ? (void*)AS_POINTER(*src) : NULL;
            AST *src_base_type_node = src_po ? src_po->base_type_node : NULL;
            ArrayObj *src_retained_array = src_po ? src_po->retained_array : NULL;
            PointerObj *po = pscalPointerObjCreate();
            pscalValueSetHeapPtrBits(&v, po);
            // VM 2.0 Phase 4i: base_type_node now lives inside the fresh
            // PointerObj above, not copied automatically by the earlier
            // `v = *src` shallow struct copy the way the old top-level
            // field was -- must propagate explicitly.
            po->base_type_node = src_base_type_node;
            po->extent = src_po ? src_po->extent : 0;
            po->extent_known = src_po && src_po->extent_known;
            po->view_type = src_po ? src_po->view_type : 0;
            if (src_address && src_base_type_node == SERIALIZED_CHAR_PTR_SENTINEL) {
                const char *text = (const char *)src_address;
                size_t len = strlen(text);
                char *dup = (char *)malloc(len + 1u);
                if (!dup) {
                    fprintf(stderr, "Memory allocation failed in makeCopyOfValue (serialized char pointer)\n");
                    EXIT_FAILURE_HANDLER();
                }
                memcpy(dup, text, len + 1u);
                po->address = (Value*)dup;
            } else {
                po->address = (Value*)src_address;
            }
            // VM 2.0 follow-up to dynamic_array_fresh_publish_race
            // (pscal-core f65432e): a retained-array-owning pointer
            // (core/types.h's PointerObj.retained_array) must keep the
            // copy-on-construct invariant every other PointerObj field
            // already has -- re-retain for the fresh copy rather than
            // sharing src_po's single reference, so each independent
            // PointerObj holds its own.
            if (src_retained_array) {
                pscalPointerRetainArray(src_retained_array);
                po->retained_array = src_retained_array;
                po->inside_element = src_po->inside_element;
            }
            // Same for a pinned string character pointer
            // (PointerObj.retained_string): each copy holds its own pin.
            if (src_po && src_po->retained_string) {
                pscalStoragePin(&src_po->retained_string->header);
                po->retained_string = src_po->retained_string;
                po->string_index = src_po->string_index;
                po->string_index_is_codepoint = src_po->string_index_is_codepoint;
            } else if (src_po) {
                // A Pascal s[0] / past-the-length pointer (STRING_LENGTH_SENTINEL)
                // carries its position here too.
                po->string_index = src_po->string_index;
            }
            // And a variant field's pointer: each copy holds its own pin.
            pscalPointerCopyOverlay(po, src_po);
            break;
        }
        case TYPE_FILE: {
            // `v = *src` above left v's bits pointing at src's FileObj. A
            // file's handle has identity, so every copy shares that same
            // FileObj (never a clone) -- and holds its own reference, since
            // freeValue releases one for every copy: an argument slot freed
            // by returnFromCall or CALL_BUILTIN, a record/array/map clone
            // freed after a copy-on-write, a stack temporary. (Copies used
            // to be unretained aliases, and freeing one closed and freed
            // the original's file: a by-value `Text` parameter, or a record
            // holding a Text field that was copied, left the caller's file
            // dangling.) stdin/stdout/stderr wrappers are only flushed when
            // their last reference goes (fileObjDestroy).
            FileObj *fo = PSCAL_VALUE_PTR(*src, FileObj);
            if (fo) {
                pscalObjRetain(&fo->header);
            }
            break;
        }
        // `v = *src` above left v's bits ALIASING src's box -- overwrite
        // with a fresh one, copy-on-construct, matching the
        // STRING/ENUM/RECORD/SET precedent above. (TYPE_INT64/UINT64 are
        // inline in bits, so `v = *src` already copied them.)
        case TYPE_LONG_DOUBLE: {
            LongDoubleBox *src_box = PSCAL_VALUE_PTR(*src, LongDoubleBox);
            LongDoubleBox *box = pscalLongDoubleBoxCreate(src_box ? src_box->value : VAL_REAL_LD(*src));
            pscalValueSetHeapPtrBits(&v, box);
            break;
        }
        default:
            break;
    }

    return v;
}

// VM 2.0 Phase 4j (Stage B): the CoW choke point. `hdr` doubles as both the
// "is this a CoW-eligible boxed type" dispatch and the uniqueness check --
// every one of these structs embeds `ObjHeader header` as its first member
// (verified: StringObj/SetObj/RecordObj/EnumObj/ArrayObj), so `&x->header`
// is always a valid ObjHeader*.
// The CoW header of `target`'s payload, or NULL when it is not CoW-eligible.
static ObjHeader *valueCowHeader(const Value *target) {
    ObjHeader *hdr = NULL;
    switch (target->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            StringObj *s = PSCAL_VALUE_PTR(*target, StringObj);
            if (s) hdr = &s->header;
            break;
        }
        case TYPE_SET: {
            SetObj *s = PSCAL_VALUE_PTR(*target, SetObj);
            if (s) hdr = &s->header;
            break;
        }
        case TYPE_RECORD: {
            RecordObj *r = PSCAL_VALUE_PTR(*target, RecordObj);
            if (r) hdr = &r->header;
            break;
        }
        case TYPE_ENUM: {
            EnumObj *e = PSCAL_VALUE_PTR(*target, EnumObj);
            if (e) hdr = &e->header;
            break;
        }
        case TYPE_MAP: {
            MapObj *m = PSCAL_VALUE_PTR(*target, MapObj);
            if (m) hdr = &m->header;
            break;
        }
        case TYPE_ARRAY: {
            // Permanent exemption: dynamic arrays are reference types by
            // design (Engine^.Matrix := BuildGrid(...) observed from a
            // second alias is SUPPOSED to see the mutation -- real
            // Free/Delphi dynamic-array semantics, already implemented via
            // copyDynamicArraySnapshotValue's retain-only sharing above).
            // CoW-cloning a dynamic array on write would silently turn
            // that into value semantics -- a regression, not a fix.
            ArrayObj *a = PSCAL_VALUE_PTR(*target, ArrayObj);
            if (a && !a->is_dynamic) hdr = &a->header;
            break;
        }
        // Permanent exemption: TYPE_FILE's OS handle is identity-bearing
        // state (Phase 6's assign/reset/rewrite/close-by-address finding);
        // cloning it would silently open a second, independent handle
        // where the program expects one shared, mutating-in-place
        // resource. TYPE_POINTER's boxed cell uses copy-on-construct, a
        // distinct concern from this write-time uniqueness guard (see
        // Docs/pscal_vm2_plan.md sec 5.10.5 point 3). Every other type
        // reaching here (scalars, TYPE_FILE, TYPE_POINTER,
        // TYPE_CLOSURE/INTERFACE/MEMORYSTREAM which are reference types by
        // design, TYPE_INT64/UINT64 which live inline in bits, TYPE_LONG_DOUBLE
        // whose "mutation" is always release-then-allocate-fresh and
        // therefore already CoW-safe) is not CoW-eligible and needs no action.
        default:
            hdr = NULL;
            break;
    }

    return hdr;
}

void valueEnsureUnique(Value *target) {
    if (!target) return;

    // Only payloads that can be shared copy-on-write need anything. A cell's
    // type does not change while another thread clones it, so this test
    // needs no lock.
    switch (target->type) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
        case TYPE_SET:
        case TYPE_RECORD:
        case TYPE_ENUM:
        case TYPE_MAP:
        case TYPE_ARRAY:
            break;
        default:
            return;
    }

    // The uniqueness test itself must run under the lock, not only the
    // clone. Another thread may be cloning this same cell right now
    // (makeCopyOfValue, freeValue, install). Tested without the lock, the
    // old payload can read as unshared in that window -- the other thread
    // has already dropped the cell's reference to it -- so the caller
    // writes into it while it is about to be released: a heap
    // use-after-free in GET_FIELD_ADDRESS/SET_INDIRECT
    // (Tests/vm_stack_growth_stress/mt_static_cow_race.pas). An unlocked
    // refcount-1 shortcut here (pscal-core 1183157) caused exactly that.
    //
    // Serializes against vm.c's copyValueForStack() (the cheap retain-share
    // copy this function's clone-on-write exists to protect against) and
    // against a second concurrent valueEnsureUnique() call racing to clone
    // the SAME shared object -- without this, two threads can each
    // independently decide "still shared, clone it", then stomp on each
    // other's install/release (confirmed as a real heap-corruption crash
    // under a multithreaded stress test before this lock was added).
    // Addresses into it (`pins`) keep the payload alive without owning its
    // value; only another Value sharing it forces the clone.
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&value_cell_mutex);

    if (pscalStorageShares(valueCowHeader(target))) {
        Value fresh = makeCopyOfValue(target);
        freeValue(target);
        *target = fresh;
    }

    if (lock) pthread_mutex_unlock(&value_cell_mutex);
}

// Types whose whole value lives in `bits`: no payload to copy or free.
static bool valueTypeIsImmediate(VarType t) {
    switch (t) {
        case TYPE_INT8: case TYPE_UINT8: case TYPE_INT16: case TYPE_UINT16:
        case TYPE_INT32: case TYPE_UINT32: case TYPE_BYTE: case TYPE_WORD:
        case TYPE_INT64: case TYPE_UINT64: case TYPE_CURRENCY:
        case TYPE_BOOLEAN: case TYPE_CHAR: case TYPE_WIDECHAR:
        case TYPE_FLOAT: case TYPE_DOUBLE: case TYPE_NIL: case TYPE_VOID:
            return true;
        default:
            return false;
    }
}

// A string of fixed length keeps its characters' places, for addresses of them
// that are about (a VAR parameter for r.name[1]), as vmStoreFixedString does it
// for the string by itself. False if there are none.
static bool assignPinnedText(struct VM_s *vm, Value *dst, const Value *src) {
    if (dst->type != TYPE_STRING || src->type != TYPE_STRING) return false;
    StringObj *to = PSCAL_VALUE_PTR(*dst, StringObj), *from = PSCAL_VALUE_PTR(*src, StringObj);
    if (!to || !from || !to->buffer || !from->buffer || to->max_length <= 0 ||
        atomic_load_explicit(&to->pins, memory_order_acquire) == 0) {
        return false;
    }
    if (to == from) return true;
    vmOwnCellForWrite(vm, dst);
    to = PSCAL_VALUE_PTR(*dst, StringObj);
    size_t room = (size_t)to->max_length;
    strncpy(to->buffer, from->buffer, room);
    to->buffer[room] = '\0';
    return true;
}

// One leaf of an in-place aggregate assignment: *dst becomes a copy of *src.
// Same locking as vm.c's replaceValueCell (a reader on another thread may be
// snapshotting this cell).
static void assignAggregateLeaf(struct VM_s *vm, Value *dst, const Value *src) {
    if (dst->type == src->type && valueTypeIsImmediate(dst->type)) {
        dst->bits = src->bits;
        return;
    }
    if (vm && assignPinnedText(vm, dst, src)) return;
    Value copy = makeCopyOfValue(src);
    pthread_mutex_lock(&value_cell_mutex);
    pthread_mutex_lock(&dynamic_array_refcount_mutex);
    Value old = *dst;
    *dst = copy;
    pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    pthread_mutex_unlock(&value_cell_mutex);
    freeValue(&old);
}

static bool recordShapesMatch(const FieldValue *a, const FieldValue *b) {
    while (a && b) {
        if (a->owns_storage != b->owns_storage) return false;
        if ((a->name == NULL) != (b->name == NULL)) return false;
        // Names are interned, so the same spelling is the same pointer.
        if (a->name != b->name && strcasecmp(a->name, b->name) != 0) return false;
        a = a->next;
        b = b->next;
    }
    return a == NULL && b == NULL;
}

// Element count per dimension and packing agree; returns the total count
// through *out_total.
static bool arrayShapesMatch(const ArrayObj *a, const ArrayObj *b, size_t *out_total) {
    if (a->is_packed != b->is_packed || a->dimensions != b->dimensions || a->dimensions <= 0 ||
        !a->lower_bounds || !a->upper_bounds || !b->lower_bounds || !b->upper_bounds) {
        return false;
    }
    size_t total = 1;
    for (int i = 0; i < a->dimensions; i++) {
        long long extent = (long long)a->upper_bounds[i] - a->lower_bounds[i] + 1;
        if (extent != (long long)b->upper_bounds[i] - b->lower_bounds[i] + 1) return false;
        if (extent <= 0) {
            total = 0;
            continue;
        }
        total *= (size_t)extent;
    }
    if (total > 0 && (a->is_packed ? (!a->raw || !b->raw) : (!a->elements || !b->elements))) {
        return false;
    }
    *out_total = total;
    return true;
}

static void assignArrayElements(struct VM_s *vm, ArrayObj *dst, const ArrayObj *src, size_t total) {
    if (dst->is_packed) {
        if (total > 0) memmove(dst->raw, src->raw, total);
        return;
    }
    for (size_t i = 0; i < total; i++) {
        if (!valueAssignAggregateInPlaceFor(vm, &dst->elements[i], &src->elements[i])) {
            assignAggregateLeaf(vm, &dst->elements[i], &src->elements[i]);
        }
    }
}

bool valueAssignAggregateInPlace(Value *target, const Value *src) {
    return valueAssignAggregateInPlaceFor(NULL, target, src);
}

bool valueAssignAggregateInPlaceFor(struct VM_s *vm, Value *target, const Value *src) {
    if (!target || !src || target->type != src->type) return false;

    if (target->type == TYPE_RECORD) {
        RecordObj *dst = PSCAL_VALUE_PTR(*target, RecordObj);
        RecordObj *from = PSCAL_VALUE_PTR(*src, RecordObj);
        if (!dst || !from) return false;
        if (dst == from) return true; // r := r
        // Retain-shared (copyValueForStack) or otherwise aliased storage must
        // be cloned, not written: the caller's replacement path does that,
        // or vmOwnCellForWrite.
        // Pointers to its variant fields (pins) are not sharers: they are
        // to see what is assigned.
        if (!recordShapesMatch(dst->fields, from->fields)) return false;
        if (pscalStorageShares(&dst->header)) {
            if (!vm) return false;
            vmOwnCellForWrite(vm, target);
            dst = PSCAL_VALUE_PTR(*target, RecordObj);
        }
        RecordOverlay *dov = recordOverlayOf(dst), *sov = recordOverlayOf(from);
        if ((dov == NULL) != (sov == NULL) ||
            (dov && (dov->nfields != sov->nfields || dov->nbytes != sov->nbytes))) {
            return false;
        }
        if (dov) {
            // The values below are the source's, so its bytes and its
            // active field come too.
            memcpy(dov, sov, recordOverlayAllocSize(sov->nfields, sov->nbytes));
        }
        // Aliased (variant/slot-sharing) fields follow their owner's storage.
        // Raw storage: a variant overlay field is copied as it is.
        const FieldValue *s = from->fields;
        for (FieldValue *d = dst->fields; d && s; d = d->next, s = s->next) {
            if (!d->owns_storage) continue;
            Value *dv = d->storage ? d->storage : &d->value;
            const Value *sv = fieldValueStorageConst(s);
            if (!dv || !sv) continue;
            if (!valueAssignAggregateInPlaceFor(vm, dv, sv)) {
                assignAggregateLeaf(vm, dv, sv);
            }
        }
        return true;
    }

    if (target->type == TYPE_ARRAY) {
        ArrayObj *dst = PSCAL_VALUE_PTR(*target, ArrayObj);
        ArrayObj *from = PSCAL_VALUE_PTR(*src, ArrayObj);
        // Dynamic arrays are reference types: `a := b` shares b's array.
        if (!dst || !from || dst->is_dynamic || from->is_dynamic) return false;
        if (dst == from) return true;
        size_t total = 0;
        if (!arrayShapesMatch(dst, from, &total)) return false;
        /* A pin is not a share: a pointer into the array (p := @a[k]) is to
         * see what is assigned to it. */
        if (pscalStorageShares(&dst->header)) {
            if (!vm) return false;
            vmOwnCellForWrite(vm, target);
            dst = PSCAL_VALUE_PTR(*target, ArrayObj);
        }
        assignArrayElements(vm, dst, from, total);
        return true;
    }

    return false;
}

bool valueAssignArrayElementsInPlaceFor(struct VM_s *vm, Value *target, const Value *src) {
    if (!target || !src || target->type != TYPE_ARRAY || src->type != TYPE_ARRAY) return false;
    ArrayObj *dst = PSCAL_VALUE_PTR(*target, ArrayObj);
    ArrayObj *from = PSCAL_VALUE_PTR(*src, ArrayObj);
    if (!dst || !from) return false;
    if (dst == from) return true;
    size_t total = 0;
    if (!arrayShapesMatch(dst, from, &total)) return false;
    assignArrayElements(vm, dst, from, total);
    return true;
}

void pscalValueSwap(Value *a, Value *b) {
    if (!a || !b || a == b) return;
    Value temp = *a;
    *a = *b;
    *b = temp;
}

Value copyDynamicArraySnapshotValue(const Value *src) {
    if (!src) {
        return makeNil();
    }

    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&dynamic_array_refcount_mutex);
    Value snapshot = *src;
    ArrayObj *a = PSCAL_VALUE_PTR(snapshot, ArrayObj);
    if (snapshot.type == TYPE_ARRAY && a && a->is_dynamic) {
        pscalObjRetain(&a->header);
    }
    if (lock) pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    return snapshot;
}

/* Builds `*out` as a lower-dimensional VIEW into `src`'s existing storage,
 * consuming `src`'s outer `consumed_dims` dimensions via `indices`. Needed
 * because indexing always supplies one dimension per opcode (dimension_count
 * is always 1; the parser splits `g[i][j]`/`g[i,j]` into one
 * GET_ELEMENT_ADDRESS/LOAD_ELEMENT_VALUE per index, since it cannot know at
 * compile time how many of an array's dimensions a single runtime Value
 * covers), so when a caller has fewer indices than `src->dimensions`, the
 * VM must treat them as selecting a sub-array rather than a final scalar.
 *
 * The storage is one contiguous buffer over all dimensions (a static
 * array[a..b, c..d] of T, T an array or not; the rows of an `array of array`
 * are arrays of their own, each with one dimension). The view shares (does
 * not copy) lower_bounds/upper_bounds and the elements with `src` via pointer
 * arithmetic -- dims [consumed_dims, dims) are a contiguous suffix of src's
 * own bounds arrays, and the sub-array's data is a contiguous sub-range of
 * src's own flat buffer -- and shares src's refcount (incrementing it) so the
 * underlying storage stays alive exactly as long as any alias of it does.
 *
 * Returns false if the src/out arguments are unusable -- callers should treat
 * that as an internal error. On a false return with *out_of_bounds set, one
 * of the consumed indices was outside its dimension's bounds (caller should
 * raise the normal "array index out of bounds" runtime error). */
bool makeDynamicArraySliceValue(const Value *src, int consumed_dims, const int *indices,
                                 Value *out, bool *out_of_bounds) {
    if (out_of_bounds) *out_of_bounds = false;
    ArrayObj *s = src ? PSCAL_VALUE_PTR(*src, ArrayObj) : NULL;
    if (!src || !out || !indices || consumed_dims <= 0 || !s ||
        consumed_dims >= s->dimensions ||
        !s->lower_bounds || !s->upper_bounds) {
        return false;
    }

    long long inner_size = 1;
    for (int i = consumed_dims; i < s->dimensions; i++) {
        inner_size *= (long long)(s->upper_bounds[i] - s->lower_bounds[i] + 1);
    }

    long long partial_offset = 0;
    long long multiplier = inner_size;
    for (int i = consumed_dims - 1; i >= 0; i--) {
        if (indices[i] < s->lower_bounds[i] || indices[i] > s->upper_bounds[i]) {
            if (out_of_bounds) *out_of_bounds = true;
            return false;
        }
        partial_offset += (long long)(indices[i] - s->lower_bounds[i]) * multiplier;
        multiplier *= (long long)(s->upper_bounds[i] - s->lower_bounds[i] + 1);
    }

    // Genuinely flat multi-dimensional storage: build a lightweight VIEW
    // ArrayObj that aliases s's own buffers via pointer arithmetic
    // (mirroring the pre-4e/4f design, which pointed a bare Value's
    // array_val/lower_bounds/etc directly into src's own arrays) and keeps
    // s alive via a retained header reference instead of a shared flat
    // refcount pointer -- see core/types.h's ArrayObj.view_of comment.
    *out = makeNil();
    out->type = TYPE_ARRAY;
    ArrayObj *view = pscalArrayObjCreate();
    // The raw `out->type = TYPE_ARRAY;` above (not SET_VALUE_TYPE) left
    // .bits holding makeNil()'s PSCAL_TAG_NIL immediate -- tag the real
    // ArrayObj view we just built instead.
    pscalValueSetHeapPtrBits(out, view);
    view->is_dynamic = s->is_dynamic;
    view->is_packed = s->is_packed;
    view->is_bitpacked = s->is_bitpacked;
    view->dimensions = s->dimensions - consumed_dims;
    view->lower_bounds = s->lower_bounds + consumed_dims;
    view->upper_bounds = s->upper_bounds + consumed_dims;
    view->element_type = s->element_type;
    view->element_type_def = s->element_type_def;
    if (s->is_packed) {
        view->raw = s->raw ? s->raw + partial_offset : NULL;
    } else {
        view->elements = s->elements ? s->elements + partial_offset : NULL;
    }
    pthread_mutex_lock(&dynamic_array_refcount_mutex);
    pscalObjRetain(&s->header);
    view->view_of = s;
    pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    return true;
}

int calculateArrayTotalSize(const Value* array_val) {
    ArrayObj *a = array_val ? PSCAL_VALUE_PTR(*array_val, ArrayObj) : NULL;
    if (!array_val || array_val->type != TYPE_ARRAY || !a ||
        a->dimensions == 0) {
        return 0;
    }
    if (!a->lower_bounds || !a->upper_bounds) {
        return 0;
    }
    int total_size = 1;
    for (int i = 0; i < a->dimensions; i++) {
        total_size *= (a->upper_bounds[i] - a->lower_bounds[i] + 1);
    }
    return total_size;
}

int computeFlatOffset(Value *array, int *indices) {
    ArrayObj *a = PSCAL_VALUE_PTR(*array, ArrayObj);
    int offset = 0;
    int multiplier = 1;

    for (int i = a->dimensions - 1; i >= 0; i--) {
        // Bounds check for the current dimension
        if (indices[i] < a->lower_bounds[i] || indices[i] > a->upper_bounds[i]) {
            fprintf(stderr, "Runtime error: Index %d out of bounds [%d..%d] in dimension %lld.\n",
                    indices[i], a->lower_bounds[i], a->upper_bounds[i],
                    (long long)i + 1);
            EXIT_FAILURE_HANDLER();
        }

        // Add the contribution of the current dimension to the total offset
        offset += (indices[i] - a->lower_bounds[i]) * multiplier;

        // Update the multiplier for the next (more significant) dimension
        multiplier *= (a->upper_bounds[i] - a->lower_bounds[i] + 1);
    }
    return offset;
}

// --- Set utility helpers (internal) ---
static bool setContainsOrdinalUtil(const Value* setVal, long long ordinal) {
    SetObj *so = setVal ? PSCAL_VALUE_PTR(*setVal, SetObj) : NULL;
    if (!setVal || setVal->type != TYPE_SET || !so || !so->set_values) {
        return false;
    }
    return pscalSetHasOrdinal(so, ordinal);
}

static void addOrdinalToResultSetUtil(Value* resultVal, long long ordinal) {
    SetObj *s = resultVal ? PSCAL_VALUE_PTR(*resultVal, SetObj) : NULL;
    if (!resultVal || resultVal->type != TYPE_SET || !s) return;

    if (setContainsOrdinalUtil(resultVal, ordinal)) {
        return;
    }

    if (s->set_size >= s->capacity) {
        int new_capacity = (s->capacity == 0) ? 8 : s->capacity * 2;
        if (!pscalSetReserve(s, new_capacity)) {
            fprintf(stderr, "FATAL: realloc failed in addOrdinalToResultSetUtil\n");
            EXIT_FAILURE_HANDLER();
        }
    }

    s->set_values[s->set_size] = ordinal;
    s->set_size++;
}

// Union, difference and intersection keep, for ordinals in [0, 1024) (every
// set of Char, Byte or a small enumeration), a bit per ordinal of what the
// result already holds and of what B holds, instead of scanning the result
// for every element: a set of 100 characters took 5,000 comparisons a union.
// Other ordinals take the scan, as before. The result's order is unchanged.
#define SET_BITS_RANGE 1024
typedef struct { uint64_t w[SET_BITS_RANGE / 64]; } SetBitsUtil;

static inline bool setBitsFitsUtil(long long o) { return o >= 0 && o < SET_BITS_RANGE; }
static inline bool setBitsHasUtil(const SetBitsUtil* b, long long o) { return (b->w[o >> 6] >> (o & 63)) & 1u; }
static inline void setBitsPutUtil(SetBitsUtil* b, long long o) { b->w[o >> 6] |= (uint64_t)1 << (o & 63); }

// True, with *bits holding s, when every element of s is in range.
static bool setBitsFromSetUtil(const SetObj* s, SetBitsUtil* bits) {
    memset(bits, 0, sizeof(*bits));
    if (!s || !s->set_values) return true;
    for (int i = 0; i < s->set_size; i++) {
        long long o = s->set_values[i];
        if (!setBitsFitsUtil(o)) return false;
        setBitsPutUtil(bits, o);
    }
    return true;
}

// addOrdinalToResultSetUtil, with `seen` standing for the result's elements
// in range.
static void addOrdinalSeenUtil(Value* result, SetBitsUtil* seen, long long ordinal) {
    if (setBitsFitsUtil(ordinal)) {
        if (setBitsHasUtil(seen, ordinal)) return;
        setBitsPutUtil(seen, ordinal);
        SetObj* r = PSCAL_VALUE_PTR(*result, SetObj);
        if (r->set_size >= r->capacity) {
            int new_capacity = (r->capacity == 0) ? 8 : r->capacity * 2;
            if (!pscalSetReserve(r, new_capacity)) {
                fprintf(stderr, "FATAL: realloc failed in addOrdinalSeenUtil\n");
                EXIT_FAILURE_HANDLER();
            }
        }
        r->set_values[r->set_size++] = ordinal;
        return;
    }
    addOrdinalToResultSetUtil(result, ordinal);
}

// Union ('+'), difference ('-') or intersection ('*') of two sets whose
// members are all in 0..255 with none listed twice, from their bits: true
// with the result in *out. When the result is A as it stands (a member
// already there added, nothing of B in A taken away) it is A itself, shared
// as a copy of a set is; otherwise a new set, its members in the order the
// general code below gives them (A's, then for a union B's that A lacks).
static bool setAlgebraBitsUtil(Value setA, Value setB, char op, Value *out) {
    SetObj *a = PSCAL_VALUE_PTR(setA, SetObj);
    SetObj *b = PSCAL_VALUE_PTR(setB, SetObj);
    if (!a || !b || pscalSetBitsState(a) != 1 || pscalSetBitsState(b) != 1) return false;
    uint64_t A[4], B[4], R[4];
    int same = 1, count = 0;
    for (int i = 0; i < 4; i++) {
        A[i] = atomic_load_explicit(&a->bits[i], memory_order_relaxed);
        B[i] = atomic_load_explicit(&b->bits[i], memory_order_relaxed);
        R[i] = op == '+' ? (A[i] | B[i]) : op == '-' ? (A[i] & ~B[i]) : (A[i] & B[i]);
        if (R[i] != A[i]) same = 0;
        count += __builtin_popcountll(R[i]);
    }
    if (same) {
        pscalObjRetain(&a->header);
        *out = setA;
        return true;
    }
    // Its bits now; its list when something asks (pscalSetList), from the
    // two operands, which it holds until then. Each has its own list by now,
    // so no result waits on another.
    Value result;
    memset(&result, 0, sizeof(result));
    result.type = TYPE_SET;
    SetObj *r = pscalSetObjCreate();
    pscalValueSetHeapPtrBits(&result, r);
    if (count > 0) {
        pscalSetList(a);
        pscalSetList(b);
        pscalObjRetain(&a->header);
        pscalObjRetain(&b->header);
        r->lazy_a = a;
        r->lazy_b = b;
        r->lazy_op = op;
        for (int i = 0; i < 4; i++) atomic_store_explicit(&r->bits[i], R[i], memory_order_relaxed);
        atomic_store_explicit(&r->bits_state, 3, memory_order_release);
    }
    *out = result;
    return true;
}

// --- Set operations exported via utils.h ---
Value setUnion(Value setA, Value setB) {
    if (setA.type != TYPE_SET || setB.type != TYPE_SET) {
        fprintf(stderr, "Internal Error: Non-set type passed to setUnion.\n");
        return makeVoid();
    }
    { Value fast; if (setAlgebraBitsUtil(setA, setB, '+', &fast)) return fast; }
    pscalSetList(PSCAL_VALUE_PTR(setA, SetObj));
    pscalSetList(PSCAL_VALUE_PTR(setB, SetObj));

    SetObj *a = PSCAL_VALUE_PTR(setA, SetObj);
    SetObj *b = PSCAL_VALUE_PTR(setB, SetObj);
    Value result = makeValueForType(TYPE_SET, NULL, NULL);
    SetObj *r = PSCAL_VALUE_PTR(result, SetObj);
    int estimated_capacity = (a ? a->set_size : 0) + (b ? b->set_size : 0);
    if (estimated_capacity > 0) {
        r->set_values = malloc(sizeof(long long) * (size_t)estimated_capacity);
        if (!r->set_values) {
            fprintf(stderr, "Malloc failed for set union result\n");
            EXIT_FAILURE_HANDLER();
        }
        r->capacity = estimated_capacity;
    }

    SetBitsUtil seen;
    memset(&seen, 0, sizeof(seen));
    if (a && a->set_values) {
        for (int i = 0; i < a->set_size; i++) {
            addOrdinalSeenUtil(&result, &seen, a->set_values[i]);
        }
    }
    if (b && b->set_values) {
        for (int i = 0; i < b->set_size; i++) {
            addOrdinalSeenUtil(&result, &seen, b->set_values[i]);
        }
    }

    return result;
}

Value setDifference(Value setA, Value setB) {
    if (setA.type != TYPE_SET || setB.type != TYPE_SET) {
        return makeVoid();
    }
    { Value fast; if (setAlgebraBitsUtil(setA, setB, '-', &fast)) return fast; }
    pscalSetList(PSCAL_VALUE_PTR(setA, SetObj));
    pscalSetList(PSCAL_VALUE_PTR(setB, SetObj));

    SetObj *a = PSCAL_VALUE_PTR(setA, SetObj);
    Value result = makeValueForType(TYPE_SET, NULL, NULL);
    SetObj *r = PSCAL_VALUE_PTR(result, SetObj);
    int estimated_capacity = a ? a->set_size : 0;
    if (estimated_capacity > 0) {
        r->set_values = malloc(sizeof(long long) * (size_t)estimated_capacity);
        if (!r->set_values) {
            EXIT_FAILURE_HANDLER();
        }
        r->capacity = estimated_capacity;
    }

    SetBitsUtil seen, in_b;
    memset(&seen, 0, sizeof(seen));
    bool b_bits = setBitsFromSetUtil(PSCAL_VALUE_PTR(setB, SetObj), &in_b);
    if (a && a->set_values) {
        for (int i = 0; i < a->set_size; i++) {
            long long o = a->set_values[i];
            // With all of B in range, an ordinal out of range is not in B.
            bool contained = b_bits ? (setBitsFitsUtil(o) && setBitsHasUtil(&in_b, o))
                                    : setContainsOrdinalUtil(&setB, o);
            if (!contained) {
                addOrdinalSeenUtil(&result, &seen, o);
            }
        }
    }
    return result;
}

Value setIntersection(Value setA, Value setB) {
    if (setA.type != TYPE_SET || setB.type != TYPE_SET) {
        return makeVoid();
    }
    { Value fast; if (setAlgebraBitsUtil(setA, setB, '*', &fast)) return fast; }
    pscalSetList(PSCAL_VALUE_PTR(setA, SetObj));
    pscalSetList(PSCAL_VALUE_PTR(setB, SetObj));

    SetObj *a = PSCAL_VALUE_PTR(setA, SetObj);
    SetObj *b = PSCAL_VALUE_PTR(setB, SetObj);
    Value result = makeValueForType(TYPE_SET, NULL, NULL);
    SetObj *r = PSCAL_VALUE_PTR(result, SetObj);
    int sizeA = a ? a->set_size : 0;
    int sizeB = b ? b->set_size : 0;
    int estimated_capacity = (sizeA < sizeB) ? sizeA : sizeB;
    if (estimated_capacity > 0) {
        r->set_values = malloc(sizeof(long long) * (size_t)estimated_capacity);
        if (!r->set_values) {
            EXIT_FAILURE_HANDLER();
        }
        r->capacity = estimated_capacity;
    }

    SetBitsUtil seen, in_b;
    memset(&seen, 0, sizeof(seen));
    bool b_bits = setBitsFromSetUtil(PSCAL_VALUE_PTR(setB, SetObj), &in_b);
    if (a && a->set_values) {
        for (int i = 0; i < a->set_size; i++) {
            long long o = a->set_values[i];
            // With all of B in range, an ordinal out of range is not in B.
            bool contained = b_bits ? (setBitsFitsUtil(o) && setBitsHasUtil(&in_b, o))
                                    : setContainsOrdinalUtil(&setB, o);
            if (contained) {
                addOrdinalSeenUtil(&result, &seen, o);
            }
        }
    }
    return result;
}

// Helper function to map 0-15 to ANSI FG codes
int map16FgColorToAnsi(int pscalColorCode, bool isBold) {
    // ((x % 8) + 8) % 8: C's % keeps the sign, and a negative index read
    // outside pscalToAnsiBase.
    int basePscalColor = ((pscalColorCode % 8) + 8) % 8;
    bool isBright = isBold || (pscalColorCode >= 8);
    int ansiBaseOffset = pscalToAnsiBase[basePscalColor];
    return (isBright ? 90 : 30) + ansiBaseOffset;
}

// Helper function to map 0-7 to ANSI BG codes
int map16BgColorToAnsi(int pscalColorCode) {
    int basePscalColor = ((pscalColorCode % 8) + 8) % 8;
    return 40 + pscalToAnsiBase[basePscalColor];
}

bool applyCurrentTextAttributes(FILE* stream) {
    bool stream_is_stdout = (stream == stdout);
    bool is_default_state = (gCurrentTextColor == 7 && gCurrentTextBackground == 0 &&
                             !gCurrentTextBold && !gCurrentTextUnderline &&
                             !gCurrentTextBlink && !gCurrentColorIsExt &&
                             !gCurrentBgIsExt);

    if (is_default_state) {
        if (!stream_is_stdout || !gConsoleAttrDirty) {
            return false;
        }
        if (gConsoleAttrDirtyFromReset) {
            gConsoleAttrDirty = false;
            gConsoleAttrDirtyFromReset = false;
            return false;
        }
    }

    if (stream_is_stdout && !gConsoleAttrDirty) {
        return false;
    }

    char escape_sequence[64] = "\x1B[";
    char code_str[64];
    bool first_attr = true;

    if (gCurrentTextBold) { strcat(escape_sequence, "1"); first_attr = false; }
    if (gCurrentTextUnderline) {
        if (!first_attr) strcat(escape_sequence, ";");
        strcat(escape_sequence, "4");
        first_attr = false;
    }
    if (gCurrentTextBlink) {
        if (!first_attr) strcat(escape_sequence, ";");
        strcat(escape_sequence, "5");
        first_attr = false;
    }
    if (gCurrentColorIsExt) {
        if (!first_attr) strcat(escape_sequence, ";");
        snprintf(code_str, sizeof(code_str), "38;5;%d", gCurrentTextColor);
    } else {
        if (!first_attr) strcat(escape_sequence, ";");
        snprintf(code_str, sizeof(code_str), "%d",
                 map16FgColorToAnsi(gCurrentTextColor, gCurrentTextBold));
    }
    strcat(escape_sequence, code_str);
    first_attr = false;
    strcat(escape_sequence, ";");
    if (gCurrentBgIsExt) {
        snprintf(code_str, sizeof(code_str), "48;5;%d", gCurrentTextBackground);
    } else {
        snprintf(code_str, sizeof(code_str), "%d",
                 map16BgColorToAnsi(gCurrentTextBackground));
    }
    strcat(escape_sequence, code_str);
    strcat(escape_sequence, "m");
    fprintf(stream, "%s", escape_sequence);
    if (stream_is_stdout) {
        gConsoleAttrDirty = false;
        gConsoleAttrDirtyFromReset = false;
    }
    return true;
}

void resetTextAttributes(FILE* stream) {
    fprintf(stream, "\x1B[0m");
    if (stream == stdout) {
        gConsoleAttrDirty = true;
        gConsoleAttrDirtyFromReset = true;
    }
}

uint8_t computeCurrentTextAttr(void) {
    uint8_t fg = (uint8_t)(gCurrentTextColor & 0x0F);

    if (gCurrentTextBold && fg < 8) {
        fg |= 0x08;
    }

    uint8_t bg = (uint8_t)(gCurrentTextBackground & 0x07);

    uint8_t attr = (uint8_t)((bg << 4) | (fg & 0x0F));
    if (gCurrentTextBlink) {
        attr |= 0x80;
    }
    return attr;
}

void markTextAttrDirty(void) {
    gConsoleAttrDirty = true;
    gConsoleAttrDirtyFromReset = false;
}

void setCurrentTextAttrFromByte(uint8_t attr) {
    uint8_t fg = (uint8_t)(attr & 0x0F);
    uint8_t bg = (uint8_t)((attr >> 4) & 0x07);
    bool blink = (attr & 0x80) != 0;

    gCurrentTextColor = fg;
    gCurrentTextBold = (fg & 0x08) != 0;
    gCurrentColorIsExt = false;
    gCurrentTextBackground = bg;
    gCurrentBgIsExt = false;
    gCurrentTextBlink = blink;
    markTextAttrDirty();
}
