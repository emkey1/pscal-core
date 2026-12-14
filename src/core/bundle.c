/* A program as one executable; see bundle.h for what and why.
 *
 * Layout of a bundled executable:
 *
 *   [ the frontend executable, byte for byte ]
 *   [ PSB3 container: the program's bytecode, pre-link, no META section ]
 *   [ the program's text (exsh only), optional ]
 *   [ the source's file name, no directory, optional ]
 *   [ trailer, 64 bytes, little-endian ]
 *       u64 chunk_offset     from the start of the file
 *       u64 chunk_length
 *       u64 source_offset    0 with source_length 0 when there is none
 *       u64 source_length
 *       u64 payload_hash     FNV-1a 64 over the chunk bytes, the text, the name
 *       u32 frontend_kind    FrontendKind of the writer
 *       u32 trailer_version  PSCAL_BUNDLE_TRAILER_VERSION
 *       u32 trailer_size     64
 *       u32 name_length      the file name's, right after the text (or the chunk);
 *                            0 in bundles from before 2026-12-14
 *       u8  magic[8]         "PSCALBDL", the file's last bytes
 *
 * `--build` adds the program translated to C, as a shared library, after the
 * file name. Its trailer is version 2, 96 bytes: 32 bytes before the 64 above
 *       u64 native_offset
 *       u64 native_length
 *       u64 reserved[2]      0
 * with trailer_version 2 and trailer_size 96, and payload_hash also covering
 * the library's bytes. The library was built against this same executable
 * (core/vm_native.h), so its build id always matches.
 *
 * The executable is the one that wrote the bundle, so its VM always matches
 * the bytecode; the PSB3 header's own version checks still apply. Data after
 * the end of an executable is ignored by the loaders on Linux and macOS, and a
 * code signature's hashes stop where the signed image ends, so the copy still
 * runs (strict `codesign --verify` reports the extra bytes; re-sign the output
 * if that matters). */

#include "core/bundle.h"
#include "core/cache.h"
#include "common/frontend_kind.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#define PSCAL_BUNDLE_MAGIC "PSCALBDL"
#define PSCAL_BUNDLE_TRAILER_SIZE 64u
#define PSCAL_BUNDLE_TRAILER_VERSION 1u
#define PSCAL_BUNDLE_NAME_MAX 4096u
#define PSCAL_BUNDLE_NATIVE_TRAILER_SIZE 96u
#define PSCAL_BUNDLE_NATIVE_TRAILER_VERSION 2u

void pscalBundleFree(PscalBundle *bundle) {
    if (!bundle) return;
    free(bundle->chunk_data);
    free(bundle->source);
    free(bundle->native_data);
    free(bundle->exe_path);
    free(bundle->source_name);
    memset(bundle, 0, sizeof(*bundle));
}

char *pscalBundleDefaultOutput(const char *source_path) {
    const char *base = source_path ? strrchr(source_path, '/') : NULL;
    base = base ? base + 1 : (source_path ? source_path : "");
    size_t len = strlen(base);
    const char *dot = strrchr(base, '.');
    if (dot && dot != base) len = (size_t)(dot - base);
    if (len == 0) return strdup("a.out");
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, base, len);
    out[len] = '\0';
    return out;
}

bool pscalBundleTrailingArgs(const char *tool, int argc, char **argv, int start,
                             const char **out_path) {
    int i = start;
    while (i < argc) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            *out_path = argv[i + 1];
            i += 2;
            continue;
        }
        if (strcmp(argv[i], "-o") == 0) {
            fprintf(stderr, "%s: -o requires an output path\n", tool);
        } else {
            fprintf(stderr, "%s: --bundle takes no program arguments (found '%s'); "
                            "they are given to the bundled program when it runs\n",
                    tool, argv[i]);
        }
        return false;
    }
    return true;
}

#if defined(PSCAL_TARGET_IOS)

int pscalBundleOpenSelf(int expected_frontend_kind, PscalBundle *out) {
    (void)expected_frontend_kind;
    if (out) memset(out, 0, sizeof(*out));
    return 0;
}

bool pscalBundleLoadChunk(const PscalBundle *bundle, BytecodeChunk *chunk) {
    (void)bundle;
    (void)chunk;
    return false;
}

bool pscalBundleWrite(const char *out_path, const char *source_path,
                      const BytecodeChunk *chunk,
                      const char *source, size_t source_size) {
    (void)out_path; (void)source_path; (void)chunk; (void)source; (void)source_size;
    fprintf(stderr, "--bundle is not available in the iOS app\n");
    return false;
}

bool pscalBundleAttachNative(const char *out_path, const char *lib_path) {
    (void)out_path; (void)lib_path;
    return false;
}

#else /* !PSCAL_TARGET_IOS */

#define FNV1A64_OFFSET_BASIS 1469598103934665603ULL
#define FNV1A64_PRIME 1099511628211ULL

static void fnvUpdate(uint64_t *hash, const uint8_t *data, size_t len) {
    uint64_t h = *hash;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= FNV1A64_PRIME;
    }
    *hash = h;
}

static void putU32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static void putU64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t getU32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

static uint64_t getU64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

/* The running executable's path (malloc'd), or NULL. */
static char *selfExecutablePath(void) {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(NULL, &size);
    char *raw = (char *)malloc(size ? size : 1);
    if (!raw) return NULL;
    if (_NSGetExecutablePath(raw, &size) != 0) {
        free(raw);
        return NULL;
    }
    char *resolved = realpath(raw, NULL);
    if (resolved) {
        free(raw);
        return resolved;
    }
    return raw;
#elif defined(__linux__)
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return NULL;
    buf[n] = '\0';
    return strdup(buf);
#else
    return NULL;
#endif
}

static bool readExact(int fd, void *buf, size_t len, off_t offset) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = pread(fd, p, len, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
        offset += n;
    }
    return true;
}

int pscalBundleOpenSelf(int expected_frontend_kind, PscalBundle *out) {
    memset(out, 0, sizeof(*out));
    char *exe = selfExecutablePath();
    if (!exe) return 0;
    int fd = open(exe, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        free(exe);
        return 0;
    }
    struct stat st;
    uint8_t t[PSCAL_BUNDLE_TRAILER_SIZE];
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)PSCAL_BUNDLE_TRAILER_SIZE ||
        !readExact(fd, t, sizeof(t), st.st_size - (off_t)PSCAL_BUNDLE_TRAILER_SIZE) ||
        memcmp(t + 56, PSCAL_BUNDLE_MAGIC, 8) != 0) {
        close(fd);
        free(exe);
        return 0;  /* a plain frontend */
    }

    const char *why = NULL;
    uint64_t chunk_off = getU64(t + 0), chunk_len = getU64(t + 8);
    uint64_t src_off = getU64(t + 16), src_len = getU64(t + 24);
    uint64_t want_hash = getU64(t + 32);
    uint32_t kind = getU32(t + 40), version = getU32(t + 44), tsize = getU32(t + 48);
    uint32_t name_len = getU32(t + 52);
    uint64_t name_off = src_len > 0 ? src_off + src_len : chunk_off + chunk_len;
    uint64_t nat_off = 0, nat_len = 0;
    if (version == PSCAL_BUNDLE_NATIVE_TRAILER_VERSION && tsize == PSCAL_BUNDLE_NATIVE_TRAILER_SIZE) {
        uint8_t pre[PSCAL_BUNDLE_NATIVE_TRAILER_SIZE - PSCAL_BUNDLE_TRAILER_SIZE];
        if (st.st_size < (off_t)PSCAL_BUNDLE_NATIVE_TRAILER_SIZE ||
            !readExact(fd, pre, sizeof(pre), st.st_size - (off_t)PSCAL_BUNDLE_NATIVE_TRAILER_SIZE)) {
            why = "its trailer could not be read";
        } else {
            nat_off = getU64(pre + 0);
            nat_len = getU64(pre + 8);
        }
    } else if (version != PSCAL_BUNDLE_TRAILER_VERSION || tsize != PSCAL_BUNDLE_TRAILER_SIZE) {
        why = "its trailer is from another version of the bundle format";
    }
    uint64_t payload_end = (uint64_t)st.st_size - tsize;
    uint64_t text_end = name_off + name_len;  /* the library follows the file name */
    if (why) {
        /* reported below */
    } else if (chunk_len == 0 || chunk_off > payload_end || chunk_len > payload_end - chunk_off ||
               (src_len > 0 && (src_off < chunk_off + chunk_len || src_off > payload_end ||
                                src_len > payload_end - src_off)) ||
               (nat_len > 0 && (nat_off < text_end || nat_off > payload_end ||
                                nat_len > payload_end - nat_off)) ||
               chunk_len > (uint64_t)SIZE_MAX - 1 || src_len > (uint64_t)SIZE_MAX - 1 ||
               nat_len > (uint64_t)SIZE_MAX - 1) {
        why = "its trailer points outside the file";
    } else if (name_len > PSCAL_BUNDLE_NAME_MAX || name_off > payload_end || name_len > payload_end - name_off) {
        why = "its trailer points outside the file";
    } else if (!frontendKindIsValid((int)kind) || kind == FRONTEND_KIND_UNKNOWN) {
        why = "its trailer names no frontend this build knows";
    } else if ((int)kind != expected_frontend_kind) {
        fprintf(stderr, "%s: this bundle was written by %s, not %s\n", exe,
                frontendKindName((FrontendKind)kind), frontendKindName((FrontendKind)expected_frontend_kind));
        close(fd);
        free(exe);
        return -1;
    }

    if (!why) {
        out->chunk_data = (uint8_t *)malloc((size_t)chunk_len);
        out->source = src_len > 0 ? (char *)malloc((size_t)src_len + 1) : NULL;
        out->source_name = name_len > 0 ? (char *)calloc(1, (size_t)name_len + 1) : NULL;
        out->native_data = nat_len > 0 ? (uint8_t *)malloc((size_t)nat_len) : NULL;
        if (!out->chunk_data || (src_len > 0 && !out->source) || (name_len > 0 && !out->source_name) ||
            (nat_len > 0 && !out->native_data)) {
            why = "out of memory";
        } else if (!readExact(fd, out->chunk_data, (size_t)chunk_len, (off_t)chunk_off) ||
                   (src_len > 0 && !readExact(fd, out->source, (size_t)src_len, (off_t)src_off)) ||
                   (name_len > 0 && !readExact(fd, out->source_name, name_len, (off_t)name_off)) ||
                   (nat_len > 0 && !readExact(fd, out->native_data, (size_t)nat_len, (off_t)nat_off))) {
            why = "it could not be read in full";
        } else {
            uint64_t hash = FNV1A64_OFFSET_BASIS;
            fnvUpdate(&hash, out->chunk_data, (size_t)chunk_len);
            if (src_len > 0) fnvUpdate(&hash, (const uint8_t *)out->source, (size_t)src_len);
            if (name_len > 0) fnvUpdate(&hash, (const uint8_t *)out->source_name, name_len);
            if (nat_len > 0) fnvUpdate(&hash, out->native_data, (size_t)nat_len);
            if (name_len > 0 && memchr(out->source_name, '\0', name_len)) why = "its file name holds a NUL";
            if (!why && hash != want_hash) why = "its program does not match the trailer's hash (damaged or altered)";
        }
    }
    close(fd);
    if (why) {
        fprintf(stderr, "%s: cannot run the bundled program: %s\n", exe, why);
        free(exe);
        pscalBundleFree(out);
        return -1;
    }
    out->chunk_size = (size_t)chunk_len;
    if (out->source) {
        out->source[src_len] = '\0';
        out->source_size = (size_t)src_len;
    }
    out->native_size = (size_t)nat_len;
    out->frontend_kind = (int)kind;
    out->exe_path = exe;
    return 1;
}

bool pscalBundleLoadChunk(const PscalBundle *bundle, BytecodeChunk *chunk) {
    if (!bundle || !bundle->chunk_data) return false;
    return loadBytecodeFromMemory(bundle->chunk_data, bundle->chunk_size,
                                  bundle->exe_path ? bundle->exe_path : "bundle", chunk);
}

/* FNV-1a over `len` bytes of `f` from `offset`. */
static bool hashFileRange(FILE *f, off_t offset, uint64_t len, uint64_t *hash) {
    if (fseeko(f, offset, SEEK_SET) != 0) return false;
    uint8_t buf[65536];
    while (len > 0) {
        size_t want = len < sizeof(buf) ? (size_t)len : sizeof(buf);
        size_t n = fread(buf, 1, want, f);
        if (n != want) return false;
        fnvUpdate(hash, buf, n);
        len -= n;
    }
    return true;
}

bool pscalBundleWrite(const char *out_path, const char *source_path,
                      const BytecodeChunk *chunk,
                      const char *source, size_t source_size) {
    if (!out_path || !out_path[0] || !chunk) return false;
    char *exe = selfExecutablePath();
    if (!exe) {
        fprintf(stderr, "--bundle: cannot find this executable's own path on this system\n");
        return false;
    }
    struct stat self_st, out_st;
    if (stat(exe, &self_st) != 0) {
        fprintf(stderr, "--bundle: cannot read %s: %s\n", exe, strerror(errno));
        free(exe);
        return false;
    }
    if (stat(out_path, &out_st) == 0 && out_st.st_dev == self_st.st_dev &&
        out_st.st_ino == self_st.st_ino) {
        fprintf(stderr, "--bundle: %s is this frontend itself; choose another output\n", out_path);
        free(exe);
        return false;
    }

    size_t tmp_len = strlen(out_path) + 32;
    char *tmp = (char *)malloc(tmp_len);
    if (!tmp) {
        free(exe);
        return false;
    }
    snprintf(tmp, tmp_len, "%s.tmp.%ld", out_path, (long)getpid());
    unlink(tmp);

    const char *why = NULL;
    FILE *in = fopen(exe, "rb");
    FILE *out = in ? fopen(tmp, "w+b") : NULL;
    if (!in) why = "cannot read this executable";
    else if (!out) why = strerror(errno);

    off_t base = 0, chunk_end = 0, src_off = 0;
    if (!why) {
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
            if (fwrite(buf, 1, n, out) != n) {
                why = "write failed";
                break;
            }
        }
        if (!why && ferror(in)) why = "reading this executable failed";
    }
    if (!why) {
        base = ftello(out);
        if (base < 0 || base != self_st.st_size) why = "copying this executable came out short";
    }
    if (!why && !saveBytecodeToStream(out, source_path, chunk)) {
        why = pscalCacheLastSaveError()[0] ? pscalCacheLastSaveError() : "writing the bytecode failed";
    }
    if (!why) {
        chunk_end = ftello(out);
        if (chunk_end <= base) why = "writing the bytecode failed";
    }
    if (!why && source && source_size > 0) {
        src_off = chunk_end;
        if (fwrite(source, 1, source_size, out) != source_size) why = "writing the program text failed";
    }
    uint64_t hash = FNV1A64_OFFSET_BASIS;
    uint64_t src_len = (source && source_size > 0) ? (uint64_t)source_size : 0;
    /* The source's file name, for the "file:line:" of a run-time error. Only the
     * name: the directories are the writer's machine's, nothing the user has. */
    const char *name = source_path ? strrchr(source_path, '/') : NULL;
    name = name ? name + 1 : (source_path ? source_path : "");
    size_t name_len = strlen(name);
    if (name_len > PSCAL_BUNDLE_NAME_MAX) name_len = 0;
    if (!why && name_len > 0 && fwrite(name, 1, name_len, out) != name_len) why = "writing the file name failed";
    if (!why) {
        if (fflush(out) != 0 ||
            !hashFileRange(out, base, (uint64_t)(chunk_end - base) + src_len + name_len, &hash) ||
            fseeko(out, 0, SEEK_END) != 0) {
            why = "re-reading the output failed";
        }
    }
    if (!why) {
        uint8_t t[PSCAL_BUNDLE_TRAILER_SIZE];
        memset(t, 0, sizeof(t));
        putU64(t + 0, (uint64_t)base);
        putU64(t + 8, (uint64_t)(chunk_end - base));
        putU64(t + 16, src_len ? (uint64_t)src_off : 0);
        putU64(t + 24, src_len);
        putU64(t + 32, hash);
        putU32(t + 40, (uint32_t)chunk->frontend_kind);
        putU32(t + 44, PSCAL_BUNDLE_TRAILER_VERSION);
        putU32(t + 48, PSCAL_BUNDLE_TRAILER_SIZE);
        putU32(t + 52, (uint32_t)name_len);
        memcpy(t + 56, PSCAL_BUNDLE_MAGIC, 8);
        if (fwrite(t, 1, sizeof(t), out) != sizeof(t)) why = "writing the trailer failed";
    }
    if (in) fclose(in);
    if (out && fclose(out) != 0 && !why) why = "write failed";
    if (!why && chmod(tmp, 0755) != 0) why = "cannot make the output executable";
    if (!why && rename(tmp, out_path) != 0) why = "cannot move the output into place";
    if (why) {
        fprintf(stderr, "--bundle: %s: %s\n", out_path, why);
        unlink(tmp);
    }
    free(tmp);
    free(exe);
    return why == NULL;
}

bool pscalBundleAttachNative(const char *out_path, const char *lib_path) {
    const char *why = NULL;
    int fd = open(out_path, O_RDWR | O_CLOEXEC);
    int lib = open(lib_path, O_RDONLY | O_CLOEXEC);
    struct stat st, lst;
    uint8_t t[PSCAL_BUNDLE_TRAILER_SIZE];
    if (fd < 0 || lib < 0 || fstat(fd, &st) != 0 || fstat(lib, &lst) != 0 || lst.st_size <= 0) {
        why = strerror(errno ? errno : EINVAL);
    } else if (st.st_size < (off_t)PSCAL_BUNDLE_TRAILER_SIZE ||
               !readExact(fd, t, sizeof(t), st.st_size - (off_t)PSCAL_BUNDLE_TRAILER_SIZE) ||
               memcmp(t + 56, PSCAL_BUNDLE_MAGIC, 8) != 0 ||
               getU32(t + 44) != PSCAL_BUNDLE_TRAILER_VERSION ||
               getU32(t + 48) != PSCAL_BUNDLE_TRAILER_SIZE) {
        why = "not a bundle without translated code";
    }
    /* The library goes where the trailer was; the hash continues over it. */
    off_t nat_off = st.st_size - (off_t)PSCAL_BUNDLE_TRAILER_SIZE;
    uint64_t hash = why ? 0 : getU64(t + 32);
    off_t pos = nat_off;
    while (!why) {
        uint8_t buf[65536];
        ssize_t n = read(lib, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) why = "reading the library failed";
        if (n <= 0) break;
        fnvUpdate(&hash, buf, (size_t)n);
        for (ssize_t done = 0; done < n && !why;) {
            ssize_t w = pwrite(fd, buf + done, (size_t)(n - done), pos);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) why = "write failed";
            else { done += w; pos += w; }
        }
    }
    if (!why && pos - nat_off != lst.st_size) why = "the library changed while it was copied";
    if (!why) {
        uint8_t nt[PSCAL_BUNDLE_NATIVE_TRAILER_SIZE];
        memset(nt, 0, sizeof(nt));
        putU64(nt + 0, (uint64_t)nat_off);
        putU64(nt + 8, (uint64_t)(pos - nat_off));
        uint8_t *v1 = nt + (PSCAL_BUNDLE_NATIVE_TRAILER_SIZE - PSCAL_BUNDLE_TRAILER_SIZE);
        memcpy(v1, t, sizeof(t));
        putU64(v1 + 32, hash);
        putU32(v1 + 44, PSCAL_BUNDLE_NATIVE_TRAILER_VERSION);
        putU32(v1 + 48, PSCAL_BUNDLE_NATIVE_TRAILER_SIZE);
        if (pwrite(fd, nt, sizeof(nt), pos) != (ssize_t)sizeof(nt)) why = "writing the trailer failed";
    }
    if (lib >= 0) close(lib);
    if (fd >= 0 && close(fd) != 0 && !why) why = "write failed";
    if (why) {
        fprintf(stderr, "--build: %s: %s\n", out_path, why);
        return false;
    }
    return true;
}

#endif /* PSCAL_TARGET_IOS */
