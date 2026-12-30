#include "common/path_truncate.h"
#include "common/env_snapshot.h"
#include "common/net_snapshot.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <fts.h>
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/un.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <dlfcn.h>
#if defined(__APPLE__)
#include <net/if_dl.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#include <sys/mount.h>
#include <mach-o/dyld.h>
#if !TARGET_OS_IPHONE
#include <libproc.h>
#endif
#endif
#include <time.h>
#include <pthread.h>
#include "vm/vm.h"
#include "runtime/vproc/vproc.h"

static char g_pathTruncatePrimary[PATH_MAX];
static size_t g_pathTruncatePrimaryLen = 0;
static char g_pathTruncateAlias[PATH_MAX];
static size_t g_pathTruncateAliasLen = 0;
enum { PATH_TRUNCATE_MAX_MOUNTS = 64 };
/* The root filesystem and /proc, ahead of the virtual mounts in the app's table. */
enum { PATH_TRUNCATE_FIXED_MOUNTS = 2 };
static PathTruncateMountEntry g_pathTruncateMounts[PATH_TRUNCATE_MAX_MOUNTS];
static size_t g_pathTruncateMountCount = 0;
/* How many of them were asked for `ro`, so that a write needs no lock while none was. */
static _Atomic size_t g_pathTruncateReadOnlyMounts = 0;
#if defined(PSCAL_MAC_APP)
int pscalMacMayMount(const char *host_path);
#endif
static _Thread_local int g_pathTruncateResolving = 0;
static pthread_mutex_t g_pathTruncateMutex = PTHREAD_MUTEX_INITIALIZER;
static time_t g_procBootTime = 0;
/* CLOCK_MONOTONIC when this system came up, which is when the program holding it began: the
 * VM is the kernel here, and what ran on the device before it is not part of its uptime.
 * /proc/uptime, btime and every process's start time count from it. They counted from the
 * device's boot, so w said "up 19:25" in an app a minute old while uptime said "up 1 min". */
static uint64_t g_procBootMonoNs = 0;

static uint64_t pathTruncateMonoNs(void) {
    struct timespec mono = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &mono) != 0) {
        return 0;
    }
    return (uint64_t)mono.tv_sec * 1000000000ull + (uint64_t)mono.tv_nsec;
}

__attribute__((constructor)) static void pathTruncateNoteBoot(void) {
    if (g_procBootMonoNs == 0) {
        g_procBootMonoNs = pathTruncateMonoNs();
        g_procBootTime = time(NULL);
    }
}

/* Seconds since this system came up. */
static double pathTruncateProcUptimeSecs(void) {
    pathTruncateNoteBoot();
    uint64_t now_ns = pathTruncateMonoNs();
    if (now_ns <= g_procBootMonoNs) {
        return 0.0;
    }
    return (double)(now_ns - g_procBootMonoNs) / 1e9;
}
static char g_procBootId[37] = {0};
static uint64_t g_procRefreshLastFullMs = 0;
static uint64_t g_procRefreshLastNetMs = 0;
static uint64_t g_procRefreshLastDeviceMs = 0;
static uint64_t g_procRefreshLastVmMs = 0;
static uint64_t g_procRefreshLastPruneMs = 0;
static uint64_t g_procRefreshLastDevicePruneMs = 0;
/* The root that these times are about. */
static char g_procRefreshRoot[PATH_MAX];
static bool g_procBaseSeeded = false;
static bool g_procPrunePending = false;
static bool g_procDevicePrunePending = false;

/* A kill waits until the lock is free again. The writes of /proc's files are places where it could act,
 * and the lock then stayed taken: `find /`, killed, left an app in which no file could be opened. */
static int g_pathTruncateCancelState; /* of the thread that has the lock */

static inline void pathTruncateLock(void) {
    int state = PTHREAD_CANCEL_ENABLE;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &state);
    pthread_mutex_lock(&g_pathTruncateMutex);
    g_pathTruncateCancelState = state;
}

static inline void pathTruncateUnlock(void) {
    int state = g_pathTruncateCancelState;
    pthread_mutex_unlock(&g_pathTruncateMutex);
    pthread_setcancelstate(state, NULL);
}

static void pathTruncateEnsureDir(const char *path);
static void pathTruncateProvisionUsrBin(const char *prefix);
static bool pathTruncateMayProvision(const char *prefix);
static bool pathTruncateNormalizeAbsolute(const char *input, char *out, size_t out_size);
static bool pathTruncatePrefixMatch(const char *path, const char *prefix, size_t prefix_len);
static int pathTruncateMountCompareByTargetLength(const void *lhs, const void *rhs);
static void pathTruncateMountSortLocked(void);
static bool pathTruncateResolveMountedPathLocked(const char *virtual_path,
                                                 char *out,
                                                 size_t out_size);
static bool pathTruncateStripMountedPathLocked(const char *host_path,
                                               char *out,
                                               size_t out_size);
static size_t pathTruncateMountTableLocked(PathTruncateMountEntry *out, size_t out_capacity);
static bool pathTruncateIsMountedHostPathLocked(const char *path, const char *prefix);
static void pathTruncateCountReadOnlyLocked(void);
static bool pathTruncateMatchesStoredPrefix(const char *path,
                                            size_t path_len,
                                            const char **matched_prefix,
                                            size_t *matched_len);

typedef struct PathTruncateSmallclueApplet {
    const char *name;
    int (*entry)(int argc, char **argv);
    const char *description;
} PathTruncateSmallclueApplet;

#if defined(__APPLE__)
extern const PathTruncateSmallclueApplet *smallclueGetApplets(size_t *count) __attribute__((weak_import));
#else
extern const PathTruncateSmallclueApplet *smallclueGetApplets(size_t *count) __attribute__((weak));
#endif

static uint64_t pathTruncateMonotonicMs(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return ((uint64_t)ts.tv_sec * 1000ull) + ((uint64_t)ts.tv_nsec / 1000000ull);
}

static bool pathTruncateAtomicWriteBytes(const char *path, const void *data, size_t len) {
    if (!path || path[0] == '\0') {
        return false;
    }
    if (len > 0 && !data) {
        return false;
    }

    char tmp_path[PATH_MAX];
    uintptr_t tid = (uintptr_t)pthread_self();
    int tmp_n = snprintf(tmp_path,
                         sizeof(tmp_path),
                         "%s.tmp.%d.%llx.XXXXXX",
                         path,
                         (int)getpid(),
                         (unsigned long long)tid);
    if (tmp_n <= 0 || (size_t)tmp_n >= sizeof(tmp_path)) {
        return false;
    }

    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        return false;
    }
    (void)fchmod(fd, 0644);

    const unsigned char *bytes = (const unsigned char *)data;
    size_t total_written = 0;
    while (total_written < len) {
        ssize_t written = write(fd, bytes + total_written, len - total_written);
        if (written <= 0) {
            close(fd);
            unlink(tmp_path);
            return false;
        }
        total_written += (size_t)written;
    }

    if (close(fd) != 0) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}

/* A file that others may be reading while it is written again: its text is put together first, and
 * takes the name when it is whole. */
typedef struct {
    char *text;
    size_t length;
} PathTruncateText;

static FILE *pathTruncateTextBegin(PathTruncateText *whole) {
    whole->text = NULL;
    whole->length = 0;
    return open_memstream(&whole->text, &whole->length);
}

static void pathTruncateTextEnd(PathTruncateText *whole, FILE *f, const char *path) {
    if (fclose(f) == 0) {
        (void)pathTruncateAtomicWriteBytes(path, whole->text, whole->length);
    }
    free(whole->text);
}

static void write_text_file(const char *path, const char *contents) {
    if (!path || !contents) {
        return;
    }
    size_t len = strlen(contents);
    if (pathTruncateAtomicWriteBytes(path, contents, len)) {
        return;
    }
    FILE *f = fopen(path, "w");
    if (!f) {
        return;
    }
    fputs(contents, f);
    fclose(f);
}

static bool pathTruncateProcPrefixMatch(const char *path, const char *prefix) {
    if (!path || !prefix) {
        return false;
    }
    size_t len = strlen(prefix);
    if (len == 0) {
        return false;
    }
    return strncmp(path, prefix, len) == 0 &&
           (path[len] == '\0' || path[len] == '/');
}

static bool pathTruncateIsProcRequestPath(const char *path) {
    return pathTruncateProcPrefixMatch(path, "/proc") ||
           pathTruncateProcPrefixMatch(path, "/private/proc");
}

/* Whether a request is for a task's directory or something in it: which task, and in `out_rest` the
 * part behind it, "" for the directory. */
static bool pathTruncateParseProcPidRequest(const char *request_path,
                                            int *out_pid,
                                            bool *out_is_self,
                                            const char **out_rest) {
    if (out_pid) {
        *out_pid = -1;
    }
    if (out_is_self) {
        *out_is_self = false;
    }
    if (out_rest) {
        *out_rest = "";
    }
    if (!request_path) {
        return false;
    }

    const char *suffix = NULL;
    if (pathTruncateProcPrefixMatch(request_path, "/proc")) {
        suffix = request_path + strlen("/proc");
    } else if (pathTruncateProcPrefixMatch(request_path, "/private/proc")) {
        suffix = request_path + strlen("/private/proc");
    } else {
        return false;
    }

    while (*suffix == '/') {
        suffix++;
    }
    if (*suffix == '\0') {
        return false;
    }

    const char *segment_start = suffix;
    while (*suffix && *suffix != '/') {
        suffix++;
    }
    size_t segment_len = (size_t)(suffix - segment_start);
    while (*suffix == '/') {
        suffix++;
    }
    if (out_rest) {
        *out_rest = suffix;
    }

    if (segment_len == 4 && strncmp(segment_start, "self", 4) == 0) {
        if (out_is_self) {
            *out_is_self = true;
        }
        return true;
    }

    int pid = 0;
    for (size_t i = 0; i < segment_len; ++i) {
        unsigned char ch = (unsigned char)segment_start[i];
        if (!isdigit(ch)) {
            return false;
        }
        int digit = (int)(ch - '0');
        if (pid > ((INT_MAX - digit) / 10)) {
            return false;
        }
        pid = (pid * 10) + digit;
    }
    if (pid <= 0) {
        return false;
    }
    if (out_pid) {
        *out_pid = pid;
    }
    return true;
}

/* Whether a pattern, such as /proc/[0-9]*, stands for the numbers. glob(3) reads the directory itself,
 * so what the pattern may match has to be there before. */
static bool pathTruncateProcPatternOfTasks(const char *request_path) {
    const char *name = strstr(request_path, "/proc");
    name = name ? name + strlen("/proc") : request_path;
    name += strspn(name, "/");
    return strcspn(name, "*?[") < strcspn(name, "/");
}

static void pathTruncateProcStripContainerPrefix(const char *prefix,
                                                 const char *input,
                                                 char *out,
                                                 size_t out_size) {
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (!input || input[0] == '\0') {
        snprintf(out, out_size, "/");
        return;
    }
    if (!prefix || prefix[0] != '/') {
        snprintf(out, out_size, "%s", input);
        return;
    }

    const char *match_prefix = NULL;
    size_t match_len = 0;
    size_t prefix_len = strlen(prefix);
    if (pathTruncateProcPrefixMatch(input, prefix)) {
        match_prefix = prefix;
        match_len = prefix_len;
    } else {
        const char *private_prefix = "/private";
        size_t private_len = strlen(private_prefix);
        if (strncmp(prefix, private_prefix, private_len) == 0) {
            const char *trimmed = prefix + private_len;
            if (pathTruncateProcPrefixMatch(input, trimmed)) {
                match_prefix = trimmed;
                match_len = strlen(trimmed);
            }
        } else if (pathTruncateProcPrefixMatch(input, "/private")) {
            char prefixed[PATH_MAX];
            if (snprintf(prefixed, sizeof(prefixed), "/private%s", prefix) > 0 &&
                pathTruncateProcPrefixMatch(input, prefixed)) {
                match_prefix = prefixed;
                match_len = strlen(prefixed);
            }
        }
    }

    if (!match_prefix) {
        snprintf(out, out_size, "%s", input);
        return;
    }

    const char *remainder = input + match_len;
    while (*remainder == '/') {
        remainder++;
    }
    if (*remainder == '\0') {
        snprintf(out, out_size, "/");
        return;
    }
    snprintf(out, out_size, "/%s", remainder);
}

static void pathTruncateEnsureSymlink(const char *link_path, const char *target) {
    if (!link_path || !target || target[0] == '\0') {
        return;
    }
    char existing[PATH_MAX];
    ssize_t n = readlink(link_path, existing, sizeof(existing) - 1);
    if (n >= 0) {
        existing[n] = '\0';
        if (strcmp(existing, target) == 0) {
            return;
        }
    }
    char temp_path[PATH_MAX];
    uintptr_t tid = (uintptr_t)pthread_self();
    if (snprintf(temp_path, sizeof(temp_path), "%s.tmp.%d.%llx",
                 link_path,
                 (int)getpid(),
                 (unsigned long long)tid) <= 0) {
        return;
    }
    unlink(temp_path);
    if (symlink(target, temp_path) != 0) {
        return;
    }
    if (rename(temp_path, link_path) != 0) {
        unlink(temp_path);
    }
}

static bool pathTruncatePathIsUsrBinTree(const char *path) {
    static const char *kUsrBin = "/usr/bin";
    if (!path || path[0] != '/') {
        return false;
    }
    size_t len = strlen(kUsrBin);
    if (strncmp(path, kUsrBin, len) != 0) {
        return false;
    }
    return path[len] == '\0' || path[len] == '/';
}

static void pathTruncateProvisionUsrBinLink(const char *usr_bin_dir,
                                            const char *name,
                                            const char *target) {
    if (!usr_bin_dir || !name || !target || name[0] == '\0' || target[0] == '\0') {
        return;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strchr(name, '/')) {
        return;
    }
    char link_path[PATH_MAX];
    int written = snprintf(link_path, sizeof(link_path), "%s/%s", usr_bin_dir, name);
    if (written <= 0 || (size_t)written >= sizeof(link_path)) {
        return;
    }
    pathTruncateEnsureSymlink(link_path, target);
}

typedef struct PathTruncateFrontendAlias {
    const char *name;
    const char *target;
} PathTruncateFrontendAlias;

static const PathTruncateFrontendAlias kPathTruncateFrontendAliases[] = {
    {"pascal", "/bin/pscal_tool_runner"},
    {"clike", "/bin/pscal_tool_runner"},
    {"rea", "/bin/pscal_tool_runner"},
    {"aether", "/bin/pscal_tool_runner"},
    {"pscalvm", "/bin/pscal_tool_runner"},
    {"pscaljson2bc", "/bin/pscal_tool_runner"},
#ifdef BUILD_DASCAL
    {"dascal", "/bin/pscal_tool_runner"},
#endif
#ifdef BUILD_PSCALD
    {"pscald", "/bin/pscal_tool_runner"},
    {"pscalasm", "/bin/pscal_tool_runner"},
#endif
#if defined(PSCAL_TARGET_IOS)
    {"ssh", "/bin/pscal_tool_runner"},
    {"scp", "/bin/pscal_tool_runner"},
    {"sftp", "/bin/pscal_tool_runner"},
#endif
    {"exsh", "/bin/exsh"},
    {"sh", "/bin/exsh"},
#if defined(PSCAL_TARGET_IOS)
    {"bash", "/bin/exsh"},
#endif
    {"smallclue", "/bin/exsh"},
};

static bool pathTruncateUsrBinIsFrontendAlias(const char *name) {
    if (!name || !*name) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kPathTruncateFrontendAliases) / sizeof(kPathTruncateFrontendAliases[0]); ++i) {
        if (strcmp(kPathTruncateFrontendAliases[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

static bool pathTruncateVirtualBinHasName(const char *prefix, const char *name) {
    if (!prefix || prefix[0] != '/' || !name || name[0] == '\0') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strchr(name, '/')) {
        return false;
    }
    char path[PATH_MAX];
    int written = snprintf(path, sizeof(path), "%s/bin/%s", prefix, name);
    if (written <= 0 || (size_t)written >= sizeof(path)) {
        return false;
    }
    struct stat st;
    return lstat(path, &st) == 0;
}

static void pathTruncateProvisionUsrBinFromBinDirectory(const char *prefix, const char *usr_bin_dir) {
    if (!prefix || prefix[0] != '/' || !usr_bin_dir || usr_bin_dir[0] == '\0') {
        return;
    }
    char host_bin[PATH_MAX];
    int written = snprintf(host_bin, sizeof(host_bin), "%s/bin", prefix);
    if (written <= 0 || (size_t)written >= sizeof(host_bin)) {
        return;
    }
    DIR *dir = opendir(host_bin);
    if (!dir) {
        return;
    }
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        if (!name || name[0] == '\0') {
            continue;
        }
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strchr(name, '/')) {
            continue;
        }
        char target[PATH_MAX];
        int target_written = snprintf(target, sizeof(target), "/bin/%s", name);
        if (target_written <= 0 || (size_t)target_written >= sizeof(target)) {
            continue;
        }
        pathTruncateProvisionUsrBinLink(usr_bin_dir, name, target);
    }
    closedir(dir);
}

static void pathTruncateProvisionUsrBin(const char *prefix) {
    if (!pathTruncateMayProvision(prefix)) {
        return;
    }
    char usr_dir[PATH_MAX];
    int written = snprintf(usr_dir, sizeof(usr_dir), "%s/usr", prefix);
    if (written <= 0 || (size_t)written >= sizeof(usr_dir)) {
        return;
    }
    pathTruncateEnsureDir(usr_dir);

    char usr_bin_dir[PATH_MAX];
    written = snprintf(usr_bin_dir, sizeof(usr_bin_dir), "%s/usr/bin", prefix);
    if (written <= 0 || (size_t)written >= sizeof(usr_bin_dir)) {
        return;
    }
    pathTruncateEnsureDir(usr_bin_dir);

    pathTruncateProvisionUsrBinFromBinDirectory(prefix, usr_bin_dir);

    for (size_t i = 0; i < sizeof(kPathTruncateFrontendAliases) / sizeof(kPathTruncateFrontendAliases[0]); ++i) {
        const PathTruncateFrontendAlias *alias = &kPathTruncateFrontendAliases[i];
        if (pathTruncateVirtualBinHasName(prefix, alias->name)) {
            continue;
        }
        pathTruncateProvisionUsrBinLink(usr_bin_dir, alias->name, alias->target);
    }

    if (smallclueGetApplets) {
        size_t applet_count = 0;
        const PathTruncateSmallclueApplet *applets = smallclueGetApplets(&applet_count);
        for (size_t i = 0; applets && i < applet_count; ++i) {
            const char *name = applets[i].name;
            if (!name || name[0] == '\0') {
                continue;
            }
            if (pathTruncateUsrBinIsFrontendAlias(name)) {
                continue;
            }
            if (pathTruncateVirtualBinHasName(prefix, name)) {
                continue;
            }
            pathTruncateProvisionUsrBinLink(usr_bin_dir, name, "/bin/exsh");
        }
    }
}

static bool pathTruncateParseNumericName(const char *name, long *out_value) {
    if (!name || !name[0] || !out_value) {
        return false;
    }
    for (const char *cursor = name; *cursor; ++cursor) {
        if (!isdigit((unsigned char)*cursor)) {
            return false;
        }
    }
    errno = 0;
    char *end = NULL;
    long value = strtol(name, &end, 10);
    if (errno != 0 || !end || *end != '\0' || value < 0) {
        return false;
    }
    *out_value = value;
    return true;
}

static void pathTruncatePruneNumericDirectoryChildren(const char *dir_path,
                                                      const bool *keep,
                                                      long keep_count) {
    if (!dir_path || dir_path[0] == '\0' || !keep || keep_count <= 0) {
        return;
    }
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return;
    }
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        long index = -1;
        if (!pathTruncateParseNumericName(entry->d_name, &index)) {
            continue;
        }
        if (index >= 0 && index < keep_count && keep[index]) {
            continue;
        }
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", dir_path, entry->d_name) <= 0) {
            continue;
        }
        unlink(child);
    }
    closedir(dir);
}

static void pathTruncateRemoveTree(const char *path) {
    if (!path || path[0] == '\0') {
        return;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        DIR *dir = opendir(path);
        if (dir) {
            struct dirent *entry = NULL;
            while ((entry = readdir(dir)) != NULL) {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                    continue;
                }
                char child[PATH_MAX];
                if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) <= 0) {
                    continue;
                }
                pathTruncateRemoveTree(child);
            }
            closedir(dir);
        }
        rmdir(path);
        return;
    }
    unlink(path);
}

static bool pathTruncatePidInList(const int *pids, size_t count, int pid) {
    if (!pids || count == 0) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (pids[i] == pid) {
            return true;
        }
    }
    return false;
}

static bool pathTruncatePruneNumericDirectoryChildrenByPidList(const char *dir_path,
                                                               const int *keep_pids,
                                                               size_t keep_count,
                                                               size_t max_remove) {
    if (!dir_path || dir_path[0] == '\0') {
        return false;
    }
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return false;
    }
    size_t removed = 0;
    bool more_candidates = false;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (max_remove > 0 && removed >= max_remove) {
            more_candidates = true;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        long pid_long = -1;
        if (!pathTruncateParseNumericName(entry->d_name, &pid_long)) {
            continue;
        }
        if (pid_long <= 0 || pid_long > INT32_MAX) {
            continue;
        }
        int pid = (int)pid_long;
        if (pathTruncatePidInList(keep_pids, keep_count, pid)) {
            continue;
        }
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", dir_path, entry->d_name) <= 0) {
            continue;
        }
        pathTruncateRemoveTree(child);
        removed++;
    }
    closedir(dir);
    return more_candidates;
}

static void pathTruncateWriteBinaryFile(const char *path, const void *data, size_t len) {
    if (!path || !data) {
        return;
    }
    if (pathTruncateAtomicWriteBytes(path, data, len)) {
        return;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    (void)fwrite(data, 1, len, f);
    fclose(f);
}

static void pathTruncateWriteProcEnviron(const char *path) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    void *walk = NULL;
    for (char **cursor = pscalEnvironWalkBegin(&walk); cursor && *cursor; ++cursor) {
        const char *entry = *cursor;
        size_t len = strlen(entry);
        if (len > 0) {
            (void)fwrite(entry, 1, len, f);
        }
        fputc('\0', f);
    }
    pscalEnvironWalkEnd(walk);
    pathTruncateTextEnd(&whole, f, path);
}

static bool pathTruncateTaskLimit(pid_t pid, int resource, struct rlimit *limit) {
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    if (vprocTaskLimit((int)pid, resource, limit)) {
        return true;
    }
#else
    (void)pid;
#endif
    return getrlimit(resource, limit) == 0;
}

static void pathTruncateWriteProcLimits(const char *path, pid_t pid) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "Limit                     Soft Limit           Hard Limit           Units\n");
    struct {
        int resource;
        const char *name;
        const char *units;
    } resources[] = {
        { RLIMIT_CPU, "Max cpu time", "seconds" },
        { RLIMIT_FSIZE, "Max file size", "bytes" },
        { RLIMIT_DATA, "Max data size", "bytes" },
        { RLIMIT_STACK, "Max stack size", "bytes" },
        { RLIMIT_CORE, "Max core file size", "bytes" },
        { RLIMIT_RSS, "Max resident set", "bytes" },
        { RLIMIT_NPROC, "Max processes", "processes" },
        { RLIMIT_NOFILE, "Max open files", "files" },
        { RLIMIT_MEMLOCK, "Max locked memory", "bytes" },
        { RLIMIT_AS, "Max address space", "bytes" },
    };
    for (size_t i = 0; i < sizeof(resources) / sizeof(resources[0]); ++i) {
        struct rlimit lim;
        if (!pathTruncateTaskLimit(pid, resources[i].resource, &lim)) {
            continue;
        }
        char soft[32];
        char hard[32];
        if (lim.rlim_cur == RLIM_INFINITY) {
            snprintf(soft, sizeof(soft), "unlimited");
        } else {
            snprintf(soft, sizeof(soft), "%llu", (unsigned long long)lim.rlim_cur);
        }
        if (lim.rlim_max == RLIM_INFINITY) {
            snprintf(hard, sizeof(hard), "unlimited");
        } else {
            snprintf(hard, sizeof(hard), "%llu", (unsigned long long)lim.rlim_max);
        }
        fprintf(f, "%-25s %-20s %-20s %s\n", resources[i].name, soft, hard, resources[i].units);
    }
    pathTruncateTextEnd(&whole, f, path);
}

typedef struct {
    unsigned total;
    unsigned unix_stream;
    unsigned unix_dgram;
    unsigned tcp4;
    unsigned tcp6;
    unsigned udp4;
    unsigned udp6;
    unsigned raw4;
    unsigned raw6;
} ProcSocketStats;

static void pathTruncateCollectSocketStats(ProcSocketStats *stats) {
    if (!stats) {
        return;
    }
    memset(stats, 0, sizeof(*stats));

    long open_max = sysconf(_SC_OPEN_MAX);
    if (open_max <= 0 || open_max > 65536) {
        open_max = 65536;
    }
    /* The lowest free number is what is given out, so a long run of free ones is the end. */
    long unused = 0;
    for (long fd = 0; fd < open_max && unused < 1024; ++fd) {
        if (fcntl((int)fd, F_GETFD) < 0) {
            unused++;
            continue;
        }
        unused = 0;
        struct sockaddr_storage local;
        socklen_t llen = sizeof(local);
        if (getsockname((int)fd, (struct sockaddr *)&local, &llen) != 0) {
            continue;
        }
        int type = 0;
        socklen_t type_len = sizeof(type);
        if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &type_len) != 0) {
            continue;
        }
        stats->total++;
        if (local.ss_family == AF_INET) {
            if (type == SOCK_STREAM) {
                stats->tcp4++;
            } else if (type == SOCK_DGRAM) {
                stats->udp4++;
            } else if (type == SOCK_RAW) {
                stats->raw4++;
            }
        } else if (local.ss_family == AF_INET6) {
            if (type == SOCK_STREAM) {
                stats->tcp6++;
            } else if (type == SOCK_DGRAM) {
                stats->udp6++;
            } else if (type == SOCK_RAW) {
                stats->raw6++;
            }
        } else if (local.ss_family == AF_UNIX) {
            if (type == SOCK_STREAM) {
                stats->unix_stream++;
            } else if (type == SOCK_DGRAM) {
                stats->unix_dgram++;
            }
        }
    }
}

/* /proc/net/dev, route, if_inet6 and ipv6_route come from one net snapshot, the one
 * the app's ip prints, so the two agree. */
static void pathTruncateWriteProcNetFromSnapshot(const char *path, const PscalNetSnapshot *snap,
                                                 void (*write)(const PscalNetSnapshot *, FILE *)) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    write(snap, f);
    pathTruncateTextEnd(&whole, f, path);
}


static void pathTruncateWriteProcNetArp(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path, "IP address       HW type     Flags       HW address            Mask     Device\n");
}


static void pathTruncateWriteProcNetInet(const char *path, int sock_type, bool ipv6) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");

    long open_max = sysconf(_SC_OPEN_MAX);
    if (open_max <= 0 || open_max > 1024) {
        open_max = 256;
    }
    uid_t uid = getuid();
    int sl = 0;
    for (long fd = 0; fd < open_max; ++fd) {
        if (fcntl((int)fd, F_GETFD) < 0) {
            continue;
        }
        struct sockaddr_storage local;
        socklen_t llen = sizeof(local);
        if (getsockname((int)fd, (struct sockaddr *)&local, &llen) != 0) {
            continue;
        }

        int family = local.ss_family;
        if ((ipv6 && family != AF_INET6) || (!ipv6 && family != AF_INET)) {
            continue;
        }

        int type = 0;
        socklen_t type_len = sizeof(type);
        if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &type_len) != 0 || type != sock_type) {
            continue;
        }

        struct sockaddr_storage remote;
        socklen_t rlen = sizeof(remote);
        bool connected = (getpeername((int)fd, (struct sockaddr *)&remote, &rlen) == 0);
        int state = 0x07;
        if (sock_type == SOCK_STREAM) {
            if (connected) {
                state = 0x01;
            } else {
                int accepting = 0;
                socklen_t accepting_len = sizeof(accepting);
                if (getsockopt((int)fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &accepting_len) == 0 && accepting) {
                    state = 0x0A;
                }
            }
        }

        struct stat st;
        unsigned long long inode = 0;
        if (fstat((int)fd, &st) == 0) {
            inode = (unsigned long long)st.st_ino;
        }

        if (!ipv6) {
            const struct sockaddr_in *sin_local = (const struct sockaddr_in *)&local;
            uint32_t local_addr = ntohl(sin_local->sin_addr.s_addr);
            unsigned local_port = ntohs(sin_local->sin_port);
            uint32_t remote_addr = 0;
            unsigned remote_port = 0;
            if (connected && remote.ss_family == AF_INET) {
                const struct sockaddr_in *sin_remote = (const struct sockaddr_in *)&remote;
                remote_addr = ntohl(sin_remote->sin_addr.s_addr);
                remote_port = ntohs(sin_remote->sin_port);
            }
            fprintf(f,
                    "%4d: %08X:%04X %08X:%04X %02X 00000000:00000000 00:00000000 00000000 %5u        0 %llu 1 0000000000000000 100 0 0 10 0\n",
                    sl++,
                    local_addr,
                    local_port,
                    remote_addr,
                    remote_port,
                    state,
                    (unsigned)uid,
                    inode);
        } else {
            const struct sockaddr_in6 *sin_local = (const struct sockaddr_in6 *)&local;
            char local_hex[33];
            memset(local_hex, '0', sizeof(local_hex));
            local_hex[32] = '\0';
            for (int i = 0; i < 16; ++i) {
                snprintf(local_hex + (i * 2), 3, "%02X", sin_local->sin6_addr.s6_addr[i]);
            }
            unsigned local_port = ntohs(sin_local->sin6_port);

            char remote_hex[33];
            memset(remote_hex, '0', sizeof(remote_hex));
            remote_hex[32] = '\0';
            unsigned remote_port = 0;
            if (connected && remote.ss_family == AF_INET6) {
                const struct sockaddr_in6 *sin_remote = (const struct sockaddr_in6 *)&remote;
                for (int i = 0; i < 16; ++i) {
                    snprintf(remote_hex + (i * 2), 3, "%02X", sin_remote->sin6_addr.s6_addr[i]);
                }
                remote_port = ntohs(sin_remote->sin6_port);
            }
            fprintf(f,
                    "%4d: %s:%04X %s:%04X %02X 00000000:00000000 00:00000000 00000000 %5u        0 %llu 1 0000000000000000 100 0 0 10 0\n",
                    sl++,
                    local_hex,
                    local_port,
                    remote_hex,
                    remote_port,
                    state,
                    (unsigned)uid,
                    inode);
        }
    }
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetSockstat(const char *path, bool ipv6_only) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    ProcSocketStats stats;
    pathTruncateCollectSocketStats(&stats);
    if (!ipv6_only) {
        unsigned tcp = stats.tcp4 + stats.tcp6;
        unsigned udp = stats.udp4 + stats.udp6;
        unsigned raw = stats.raw4 + stats.raw6;
        unsigned unix_total = stats.unix_stream + stats.unix_dgram;
        fprintf(f, "sockets: used %u\n", stats.total);
        fprintf(f, "TCP: inuse %u orphan 0 tw 0 alloc %u mem 0\n", tcp, tcp);
        fprintf(f, "UDP: inuse %u mem 0\n", udp);
        fprintf(f, "UDPLITE: inuse 0\n");
        fprintf(f, "RAW: inuse %u\n", raw);
        fprintf(f, "FRAG: inuse 0 memory 0\n");
        fprintf(f, "UNIX: inuse %u\n", unix_total);
    } else {
        fprintf(f, "TCP6: inuse %u\n", stats.tcp6);
        fprintf(f, "UDP6: inuse %u\n", stats.udp6);
        fprintf(f, "UDPLITE6: inuse 0\n");
        fprintf(f, "RAW6: inuse %u\n", stats.raw6);
        fprintf(f, "FRAG6: inuse 0 memory 0\n");
    }
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetSnmp(const char *path) {
    if (!path) {
        return;
    }
    ProcSocketStats stats;
    pathTruncateCollectSocketStats(&stats);
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "Ip: Forwarding DefaultTTL InReceives InDelivers OutRequests OutDiscards OutNoRoutes\n");
    fprintf(f, "Ip: 1 64 0 0 0 0 0\n");
    fprintf(f, "Icmp: InMsgs InErrors OutMsgs OutErrors\n");
    fprintf(f, "Icmp: 0 0 0 0\n");
    fprintf(f, "Tcp: RtoAlgorithm RtoMin RtoMax MaxConn ActiveOpens PassiveOpens AttemptFails EstabResets CurrEstab InSegs OutSegs RetransSegs InErrs OutRsts\n");
    fprintf(f, "Tcp: 1 200 120000 -1 0 0 0 0 %u 0 0 0 0 0\n", stats.tcp4 + stats.tcp6);
    fprintf(f, "Udp: InDatagrams NoPorts InErrors OutDatagrams RcvbufErrors SndbufErrors\n");
    fprintf(f, "Udp: 0 0 0 0 0 0\n");
    fprintf(f, "UdpLite: InDatagrams NoPorts InErrors OutDatagrams RcvbufErrors SndbufErrors\n");
    fprintf(f, "UdpLite: 0 0 0 0 0 0\n");
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetSnmp6(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "Ip6InReceives 0\n"
                    "Ip6InHdrErrors 0\n"
                    "Ip6InAddrErrors 0\n"
                    "Ip6InDiscards 0\n"
                    "Ip6OutRequests 0\n"
                    "Ip6OutDiscards 0\n"
                    "Icmp6InMsgs 0\n"
                    "Icmp6OutMsgs 0\n"
                    "Udp6InDatagrams 0\n"
                    "Udp6OutDatagrams 0\n");
}

static void pathTruncateWriteProcNetNetstat(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "TcpExt: SyncookiesSent SyncookiesRecv SyncookiesFailed EmbryonicRsts PruneCalled RcvPruned OfoPruned OutOfWindowIcmps LockDroppedIcmps\n"
                    "TcpExt: 0 0 0 0 0 0 0 0 0 0\n"
                    "IpExt: InNoRoutes InTruncatedPkts InMcastPkts OutMcastPkts InBcastPkts OutBcastPkts\n"
                    "IpExt: 0 0 0 0 0 0\n");
}

static void pathTruncateWriteProcNetPacket(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path, "sk               RefCnt Type Proto  Iface R Rmem   User   Inode\n");
}

static void pathTruncateWriteProcNetProtocols(const char *path) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f,
            "protocol  size sockets  memory press maxhdr  slab module     cl co di ac io in de sh ss gs se re sp bi br ha uh gp em\n");
    fprintf(f,
            "TCP       1352      0       0   no     0      0 kernel      yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes\n");
    fprintf(f,
            "UDP       1152      0       0   no     0      0 kernel      yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes\n");
    fprintf(f,
            "RAW       1024      0       0   no     0      0 kernel      yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes\n");
    fprintf(f,
            "UNIX      1088      0       0   no     0      0 kernel      yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes yes\n");
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetWireless(const char *path) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "Inter-| sta-|   Quality        |   Discarded packets               | Missed | WE\n");
    fprintf(f, " face | tus | link level noise |  nwid  crypt   frag  retry   misc | beacon | 22\n");

    struct ifaddrs *ifaddr = NULL;
    bool wrote_any = false;
    if (getifaddrs(&ifaddr) == 0 && ifaddr) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || ifa->ifa_name[0] == '\0') {
                continue;
            }
            const char *ifname = strcmp(ifa->ifa_name, "lo0") == 0 ? "lo" : ifa->ifa_name;
            fprintf(f,
                    "%6s: 0000   0.    0.    0.        0      0      0      0      0        0\n",
                    ifname);
            wrote_any = true;
        }
        freeifaddrs(ifaddr);
    }
    if (!wrote_any) {
        fprintf(f, "%6s: 0000   0.    0.    0.        0      0      0      0      0        0\n", "lo");
    }
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetSoftnetStat(const char *path, int ncpu) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    if (ncpu <= 0) {
        ncpu = 1;
    }
    for (int i = 0; i < ncpu; ++i) {
        fprintf(f, "00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000 00000000\n");
    }
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetDevMcast(const char *path) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    struct ifaddrs *ifaddr = NULL;
    bool wrote_any = false;
    if (getifaddrs(&ifaddr) == 0 && ifaddr) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || ifa->ifa_name[0] == '\0') {
                continue;
            }
            unsigned ifindex = if_nametoindex(ifa->ifa_name);
            if (ifindex == 0) {
                continue;
            }
            const char *ifname = strcmp(ifa->ifa_name, "lo0") == 0 ? "lo" : ifa->ifa_name;
            /* all-nodes IPv6 multicast group ff02::1 */
            fprintf(f, "%4u %-15s %5u %5u %s\n",
                    ifindex,
                    ifname,
                    1u,
                    0u,
                    "333300000001");
            wrote_any = true;
        }
        freeifaddrs(ifaddr);
    }
    if (!wrote_any) {
        fprintf(f, "%4u %-15s %5u %5u %s\n", 1u, "lo", 1u, 0u, "333300000001");
    }
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetIgmp(const char *path) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "Idx\tDevice    : Count Querier\tGroup    Users Timer\tReporter\n");
    struct ifaddrs *ifaddr = NULL;
    bool wrote_any = false;
    if (getifaddrs(&ifaddr) == 0 && ifaddr) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || ifa->ifa_name[0] == '\0') {
                continue;
            }
            unsigned ifindex = if_nametoindex(ifa->ifa_name);
            if (ifindex == 0) {
                continue;
            }
            const char *ifname = strcmp(ifa->ifa_name, "lo0") == 0 ? "lo" : ifa->ifa_name;
            fprintf(f, "%u\t%-10s: %5u %-8s\n", ifindex, ifname, 1u, "V3");
            /* 224.0.0.1 in hex in little-endian proc formatting. */
            fprintf(f, "\t\t\t\t010000E0 %5u 0:00000000\t\t0\n", 1u);
            wrote_any = true;
        }
        freeifaddrs(ifaddr);
    }
    if (!wrote_any) {
        fprintf(f, "%u\t%-10s: %5u %-8s\n", 1u, "lo", 1u, "V3");
        fprintf(f, "\t\t\t\t010000E0 %5u 0:00000000\t\t0\n", 1u);
    }
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcNetIgmp6(const char *path) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    struct ifaddrs *ifaddr = NULL;
    bool wrote_any = false;
    if (getifaddrs(&ifaddr) == 0 && ifaddr) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || ifa->ifa_name[0] == '\0') {
                continue;
            }
            unsigned ifindex = if_nametoindex(ifa->ifa_name);
            if (ifindex == 0) {
                continue;
            }
            const char *ifname = strcmp(ifa->ifa_name, "lo0") == 0 ? "lo" : ifa->ifa_name;
            fprintf(f, "%u %-8s %s %5u %08x %u\n",
                    ifindex,
                    ifname,
                    "ff020000000000000000000000000001",
                    1u,
                    0x00000004u,
                    0u);
            wrote_any = true;
        }
        freeifaddrs(ifaddr);
    }
    if (!wrote_any) {
        fprintf(f, "%u %-8s %s %5u %08x %u\n",
                1u,
                "lo",
                "ff020000000000000000000000000001",
                1u,
                0x00000004u,
                0u);
    }
    pathTruncateTextEnd(&whole, f, path);
}


static void pathTruncateWriteProcNetRt6Stats(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path, "0001 0001 0001 0001 0000 0000 0000\n");
}

static void pathTruncateWriteProcNetFibTrie(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "Main:\n"
                    "  +-- 0.0.0.0/0 3 0 5\n"
                    "     +-- 127.0.0.0/8 2 0 2\n"
                    "        |-- 127.0.0.0\n"
                    "           /8 host LOCAL\n"
                    "        |-- 127.0.0.1\n"
                    "           /32 host LOCAL\n"
                    "Local:\n"
                    "  +-- 127.0.0.0/8 2 0 2\n"
                    "     |-- 127.0.0.1\n"
                    "        /32 host LOCAL\n");
}

static void pathTruncateWriteProcNetFibTrieStat(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "Basic info: size 1 depth 2 leaves 2 prefixes 2\n"
                    "Counters: gets 0 backtracks 0 semantic_match_passed 0 semantic_match_miss 0\n");
}

static void pathTruncateWriteProcNetNetlink(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "sk               Eth Pid        Groups   Rmem     Wmem     Dump  Locks    Drops    Inode\n"
                    "0000000000000000 0   0          00000000 0        0        0     0        0        0\n");
}

static void pathTruncateWriteProcNetPtype(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "Type Device      Function\n"
                    "0800 lo          ip_rcv\n"
                    "86dd lo          ipv6_rcv\n");
}

static void pathTruncateWriteProcNetPsched(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path, "000003e8 00000040 000f4240 3b9aca00\n");
}

static void pathTruncateWriteProcNetXfrmStat(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "XfrmInError              0\n"
                    "XfrmInBufferError        0\n"
                    "XfrmInHdrError           0\n"
                    "XfrmInNoStates           0\n"
                    "XfrmOutError             0\n");
}

static void pathTruncateWriteProcNetStatTable(const char *path, const char *header, const char *row) {
    if (!path || !header || !row) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "%s\n", header);
    fprintf(f, "%s\n", row);
    pathTruncateTextEnd(&whole, f, path);
}

static void pathTruncateWriteProcBuddyinfo(const char *path, int ncpu) {
    (void)ncpu;
    if (!path) {
        return;
    }
    write_text_file(path,
                    "Node 0, zone      DMA      1      1      1      1      1      1      1      1      1      1      1\n"
                    "Node 0, zone   Normal    128     64     32     16      8      4      2      1      1      1      1\n");
}

static void pathTruncateWriteProcZoneinfo(const char *path, uint64_t mem_total_kb) {
    if (!path) {
        return;
    }
    unsigned long long managed = (unsigned long long)(mem_total_kb / 4ull);
    unsigned long long present = (unsigned long long)(mem_total_kb / 4ull);
    char buf[2048];
    snprintf(buf,
             sizeof(buf),
             "Node 0, zone      DMA\n"
             "  pages free     16\n"
             "        min      4\n"
             "        low      8\n"
             "        high     12\n"
             "        managed  64\n"
             "Node 0, zone   Normal\n"
             "  pages free     %llu\n"
             "        min      %llu\n"
             "        low      %llu\n"
             "        high     %llu\n"
             "        present  %llu\n"
             "        managed  %llu\n",
             managed / 8ull,
             managed / 64ull,
             managed / 48ull,
             managed / 32ull,
             present,
             managed);
    write_text_file(path, buf);
}

static void pathTruncateWriteProcPagetypeinfo(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "Page block order: 9\n"
                    "Pages per block:  512\n"
                    "\n"
                    "Free pages count per migrate type at order       0      1      2      3      4      5\n"
                    "Node    0, zone   Normal, type    Unmovable    16      8      4      2      1      0\n"
                    "Node    0, zone   Normal, type      Movable    32     16      8      4      2      1\n");
}

static void pathTruncateWriteProcSlabinfo(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "slabinfo - version: 2.1\n"
                    "# name            <active_objs> <num_objs> <objsize> <objperslab> <pagesperslab>\n"
                    "kmalloc-64               64         64        64           64              1\n"
                    "kmalloc-128              32         32       128           32              1\n");
}

static void pathTruncateWriteProcPartitions(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "major minor  #blocks  name\n"
                    "\n"
                    "   1        0   1048576 vda\n");
}

static void pathTruncateWriteProcLocks(const char *path) {
    if (!path) {
        return;
    }
    write_text_file(path,
                    "1: POSIX  ADVISORY  WRITE 1 00:00:0 0 EOF\n");
}

static void pathTruncateWriteProcSysvipcTable(const char *path, const char *header) {
    if (!path || !header) {
        return;
    }
    write_text_file(path, header);
}

static void pathTruncateWriteProcNetUnix(const char *path, const char *prefix) {
    if (!path) {
        return;
    }
    PathTruncateText whole;
    FILE *f = pathTruncateTextBegin(&whole);
    if (!f) {
        return;
    }
    fprintf(f, "Num       RefCount Protocol Flags    Type St Inode Path\n");

    long open_max = sysconf(_SC_OPEN_MAX);
    if (open_max <= 0 || open_max > 1024) {
        open_max = 256;
    }
    unsigned long long row = 0;
    for (long fd = 0; fd < open_max; ++fd) {
        if (fcntl((int)fd, F_GETFD) < 0) {
            continue;
        }
        struct sockaddr_storage local;
        socklen_t llen = sizeof(local);
        if (getsockname((int)fd, (struct sockaddr *)&local, &llen) != 0 || local.ss_family != AF_UNIX) {
            continue;
        }
        int type = 0;
        socklen_t type_len = sizeof(type);
        if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &type_len) != 0) {
            continue;
        }
        struct stat st;
        unsigned long long inode = 0;
        if (fstat((int)fd, &st) == 0) {
            inode = (unsigned long long)st.st_ino;
        }

        const struct sockaddr_un *sun = (const struct sockaddr_un *)&local;
        char visible_path[PATH_MAX];
        visible_path[0] = '\0';
        if (sun->sun_path[0] != '\0') {
            pathTruncateProcStripContainerPrefix(prefix, sun->sun_path, visible_path, sizeof(visible_path));
        }

        fprintf(f,
                "%016llX: %08X %08X %04X %02X %llu %s\n",
                0x100000000ull + row++,
                1u,
                0u,
                (unsigned)(type & 0xffff),
                1u,
                inode,
                visible_path);
    }
    pathTruncateTextEnd(&whole, f, path);
}

static double pathTruncateTimespecToSeconds(struct timespec ts) {
    return (double)ts.tv_sec + ((double)ts.tv_nsec / 1000000000.0);
}

static double pathTruncateThreadCpuSeconds(const ThreadMetrics *metrics) {
    if (!metrics || !metrics->start.valid || !metrics->end.valid) {
        return 0.0;
    }
    double start = pathTruncateTimespecToSeconds(metrics->start.cpuTime);
    double end = pathTruncateTimespecToSeconds(metrics->end.cpuTime);
    if (end < start) {
        return 0.0;
    }
    return end - start;
}

static int pathTruncateCompareVmSnapshotByAddress(const void *lhs, const void *rhs) {
    const VMProcSnapshot *a = (const VMProcSnapshot *)lhs;
    const VMProcSnapshot *b = (const VMProcSnapshot *)rhs;
    if (a->vm_address < b->vm_address) {
        return -1;
    }
    if (a->vm_address > b->vm_address) {
        return 1;
    }
    return 0;
}

static void pathTruncatePruneProcVmDirs(const char *vm_by_addr_dir,
                                        const VMProcSnapshot *snapshots,
                                        size_t snapshot_count) {
    (void)vm_by_addr_dir;
    (void)snapshots;
    (void)snapshot_count;
    /* Intentionally keep historic /proc/vm/by-address entries so dynamic
     * refreshes never invalidate a caller's current working directory. */
}

static size_t pathTruncateSnapshotProcVmState(VMProcSnapshot *out, size_t capacity) {
    typedef size_t (*SnapshotFn)(VMProcSnapshot *, size_t);
    static _Atomic(SnapshotFn) found = NULL;
    SnapshotFn snapshot_fn = atomic_load(&found);
    if (!snapshot_fn) {
        snapshot_fn = (SnapshotFn)dlsym(RTLD_DEFAULT, "vmSnapshotProcState");
        atomic_store(&found, snapshot_fn);
    }
    if (!snapshot_fn) {
        return 0;
    }
    return snapshot_fn(out, capacity);
}

static size_t pathTruncateSnapshotProcVmWorkers(uintptr_t vm_address,
                                                VMProcWorkerSnapshot *out,
                                                size_t capacity) {
    typedef size_t (*WorkersFn)(uintptr_t, VMProcWorkerSnapshot *, size_t);
    static _Atomic(WorkersFn) found = NULL;
    WorkersFn workers_fn = atomic_load(&found);
    if (!workers_fn) {
        workers_fn = (WorkersFn)dlsym(RTLD_DEFAULT, "vmSnapshotProcWorkers");
        atomic_store(&found, workers_fn);
    }
    if (!workers_fn) {
        return 0;
    }
    return workers_fn(vm_address, out, capacity);
}

typedef struct {
    int pid;
    pthread_t tid;
    int parent_pid;
    int pgid;
    int sid;
    int tty_pty_num;
    bool exited;
    bool stopped;
    bool continued;
    bool zombie;
    int exit_signal;
    int status;
    int stop_signo;
    bool sigchld_pending;
    int rusage_utime;
    int rusage_stime;
    int fg_pgid;
    int job_id;
    char comm[16];
    char command[64];
    uint64_t start_mono_ns;
} PathTruncateVProcSnapshot;

typedef struct {
    int pid;
    int ppid;
    char name[64];
} PathTruncateDeviceProcSnapshot;

static size_t pathTruncateSnapshotVProcState(PathTruncateVProcSnapshot *out, size_t capacity) {
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    if (!out || capacity == 0) {
        return vprocSnapshot(NULL, 0);
    }

    VProcSnapshot *snapshots = (VProcSnapshot *)calloc(capacity, sizeof(VProcSnapshot));
    if (!snapshots) {
        return 0;
    }

    size_t count = vprocSnapshot(snapshots, capacity);
    size_t copy_count = count < capacity ? count : capacity;
    for (size_t i = 0; i < copy_count; ++i) {
        out[i].pid = snapshots[i].pid;
        out[i].tid = snapshots[i].tid;
        out[i].parent_pid = snapshots[i].parent_pid;
        out[i].pgid = snapshots[i].pgid;
        out[i].sid = snapshots[i].sid;
        out[i].tty_pty_num = snapshots[i].tty_pty_num;
        out[i].start_mono_ns = snapshots[i].start_mono_ns;
        out[i].exited = snapshots[i].exited;
        out[i].stopped = snapshots[i].stopped;
        out[i].continued = snapshots[i].continued;
        out[i].zombie = snapshots[i].zombie;
        out[i].exit_signal = snapshots[i].exit_signal;
        out[i].status = snapshots[i].status;
        out[i].stop_signo = snapshots[i].stop_signo;
        out[i].sigchld_pending = snapshots[i].sigchld_pending;
        out[i].rusage_utime = snapshots[i].rusage_utime;
        out[i].rusage_stime = snapshots[i].rusage_stime;
        out[i].fg_pgid = snapshots[i].fg_pgid;
        out[i].job_id = snapshots[i].job_id;
        snprintf(out[i].comm, sizeof(out[i].comm), "%s", snapshots[i].comm);
        snprintf(out[i].command, sizeof(out[i].command), "%s", snapshots[i].command);
    }

    free(snapshots);
    return copy_count;
#else
    typedef size_t (*SnapshotFn)(PathTruncateVProcSnapshot *, size_t);
    static _Atomic(SnapshotFn) found = NULL;
    SnapshotFn snapshot_fn = atomic_load(&found);
    if (!snapshot_fn) {
        snapshot_fn = (SnapshotFn)dlsym(RTLD_DEFAULT, "vprocSnapshot");
        atomic_store(&found, snapshot_fn);
    }
    if (!snapshot_fn) {
        return 0;
    }
    return snapshot_fn(out, capacity);
#endif
}

static int pathTruncateCurrentVProcPid(void) {
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    pid_t pid = vprocGetPidShim();
    if (pid <= 0) {
        return -1;
    }
    return (int)pid;
#else
    typedef pid_t (*GetPidFn)(void);
    static _Atomic(GetPidFn) found = NULL;
    GetPidFn getpid_fn = atomic_load(&found);
    if (!getpid_fn) {
        getpid_fn = (GetPidFn)dlsym(RTLD_DEFAULT, "vprocGetPidShim");
        atomic_store(&found, getpid_fn);
    }
    if (!getpid_fn) {
        return -1;
    }
    pid_t pid = getpid_fn();
    if (pid <= 0) {
        return -1;
    }
    return (int)pid;
#endif
}

static size_t pathTruncateSnapshotDeviceProcesses(PathTruncateDeviceProcSnapshot *out,
                                                  size_t capacity) {
    if (!out || capacity == 0) {
        return 0;
    }
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (bytes <= 0) {
        return 0;
    }
    size_t pid_count = (size_t)bytes / sizeof(int);
    int *pid_list = (int *)calloc(pid_count, sizeof(int));
    if (!pid_list) {
        return 0;
    }
    bytes = proc_listpids(PROC_ALL_PIDS, 0, pid_list, (int)(pid_count * sizeof(int)));
    if (bytes <= 0) {
        free(pid_list);
        return 0;
    }
    pid_count = (size_t)bytes / sizeof(int);

    size_t out_count = 0;
    for (size_t i = 0; i < pid_count && out_count < capacity; ++i) {
        int pid = pid_list[i];
        if (pid <= 0) {
            continue;
        }
        struct proc_bsdinfo bsdinfo;
        int info_bytes = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsdinfo, (int)sizeof(bsdinfo));
        if (info_bytes <= 0) {
            continue;
        }
        PathTruncateDeviceProcSnapshot *entry = &out[out_count++];
        entry->pid = pid;
        entry->ppid = (int)bsdinfo.pbi_ppid;
        entry->name[0] = '\0';
        int name_len = proc_name(pid, entry->name, (uint32_t)sizeof(entry->name));
        if (name_len <= 0 || entry->name[0] == '\0') {
            snprintf(entry->name, sizeof(entry->name), "pid-%d", pid);
        }
    }
    free(pid_list);
    return out_count;
#else
    (void)out;
    (void)capacity;
    return 0;
#endif
}

static void pathTruncateWriteProcDevicePidEntry(const char *device_dir,
                                                pid_t pid,
                                                pid_t ppid,
                                                const char *name,
                                                uint64_t mem_total_kb,
                                                double uptime_secs) {
    if (!device_dir || !name || pid <= 0) {
        return;
    }
    char pid_dir[PATH_MAX];
    if (snprintf(pid_dir, sizeof(pid_dir), "%s/%d", device_dir, (int)pid) <= 0) {
        return;
    }
    pathTruncateEnsureDir(pid_dir);

    char pathbuf[PATH_MAX];
    if (snprintf(pathbuf, sizeof(pathbuf), "%s/comm", pid_dir) > 0) {
        char line[128];
        snprintf(line, sizeof(line), "%s\n", name);
        write_text_file(pathbuf, line);
    }
    if (snprintf(pathbuf, sizeof(pathbuf), "%s/cmdline", pid_dir) > 0) {
        char cmdline[128];
        size_t n = (size_t)snprintf(cmdline, sizeof(cmdline), "%s", name);
        if (n + 1 < sizeof(cmdline)) {
            cmdline[n] = '\0';
            pathTruncateWriteBinaryFile(pathbuf, cmdline, n + 1);
        } else {
            write_text_file(pathbuf, name);
        }
    }
    if (snprintf(pathbuf, sizeof(pathbuf), "%s/status", pid_dir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            uid_t uid = getuid();
            gid_t gid = getgid();
            fprintf(f, "Name:\t%s\n", name);
            fprintf(f, "State:\tR (running)\n");
            fprintf(f, "Tgid:\t%d\n", (int)pid);
            fprintf(f, "Pid:\t%d\n", (int)pid);
            fprintf(f, "PPid:\t%d\n", (int)ppid);
            fprintf(f, "Uid:\t%u\t%u\t%u\t%u\n", (unsigned)uid, (unsigned)uid, (unsigned)uid, (unsigned)uid);
            fprintf(f, "Gid:\t%u\t%u\t%u\t%u\n", (unsigned)gid, (unsigned)gid, (unsigned)gid, (unsigned)gid);
            fprintf(f, "Threads:\t1\n");
            fprintf(f, "VmSize:\t%llu kB\n", (unsigned long long)(mem_total_kb / 8ull));
            fprintf(f, "VmRSS:\t%llu kB\n", (unsigned long long)(mem_total_kb / 16ull));
            pathTruncateTextEnd(&whole, f, pathbuf);
        }
    }
    if (snprintf(pathbuf, sizeof(pathbuf), "%s/stat", pid_dir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            long hz = sysconf(_SC_CLK_TCK);
            if (hz <= 0) {
                hz = 100;
            }
            /* Nothing about another program on the device is measured. These were shares of
             * the time since boot, so each showed CPU time that grew with the clock. */
            (void)uptime_secs;
            (void)hz;
            unsigned long long start_ticks = 0;
            unsigned long long utime = 0;
            unsigned long long stime = 0;
            unsigned long long vsize = (unsigned long long)(mem_total_kb * 1024ull / 8ull);
            long rss = (long)(mem_total_kb / 16ull);
            fprintf(f,
                    "%d (%s) R %d %d %d 0 -1 4194304 0 0 0 0 %llu %llu 0 0 20 0 1 0 %llu %llu %ld 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                    (int)pid,
                    name,
                    (int)ppid,
                    (int)pid,
                    (int)pid,
                    utime,
                    stime,
                    start_ticks,
                    vsize,
                    rss);
            pathTruncateTextEnd(&whole, f, pathbuf);
        }
    }
    if (snprintf(pathbuf, sizeof(pathbuf), "%s/io", pid_dir) > 0) {
        write_text_file(pathbuf,
                        "rchar: 0\n"
                        "wchar: 0\n"
                        "syscr: 0\n"
                        "syscw: 0\n"
                        "read_bytes: 0\n"
                        "write_bytes: 0\n"
                        "cancelled_write_bytes: 0\n");
    }
}

static void pathTruncateWriteProcVm(const char *procdir) {
    if (!procdir || procdir[0] == '\0') {
        return;
    }

    char vm_dir[PATH_MAX];
    if (snprintf(vm_dir, sizeof(vm_dir), "%s/vm", procdir) <= 0) {
        return;
    }
    pathTruncateEnsureDir(vm_dir);

    VMProcSnapshot snapshots[256];
    size_t snapshot_count = pathTruncateSnapshotProcVmState(
        snapshots,
        sizeof(snapshots) / sizeof(snapshots[0]));
    if (snapshot_count > 1) {
        qsort(snapshots, snapshot_count, sizeof(snapshots[0]), pathTruncateCompareVmSnapshotByAddress);
    }

    size_t root_count = 0;
    size_t total_worker_slots = 0;
    size_t max_stack_depth = 0;
    size_t max_frames = 0;
    size_t aborting = 0;
    size_t exiting = 0;
    size_t suspended = 0;
    for (size_t i = 0; i < snapshot_count; ++i) {
        const VMProcSnapshot *snapshot = &snapshots[i];
        if (snapshot->is_root_vm) {
            root_count++;
            if (snapshot->worker_count > 0) {
                total_worker_slots += (size_t)snapshot->worker_count;
            }
        }
        if (snapshot->stack_depth > max_stack_depth) {
            max_stack_depth = snapshot->stack_depth;
        }
        if ((size_t)snapshot->frame_count > max_frames) {
            max_frames = (size_t)snapshot->frame_count;
        }
        if (snapshot->abort_requested) {
            aborting++;
        }
        if (snapshot->exit_requested) {
            exiting++;
        }
        if (snapshot->suspend_unwind_requested) {
            suspended++;
        }
    }

    char summary_path[PATH_MAX];
    if (snprintf(summary_path, sizeof(summary_path), "%s/summary", vm_dir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "vm_count %zu\n", snapshot_count);
            fprintf(f, "root_vm_count %zu\n", root_count);
            fprintf(f, "worker_slot_count %zu\n", total_worker_slots);
            fprintf(f, "max_stack_depth %zu\n", max_stack_depth);
            fprintf(f, "max_frame_count %zu\n", max_frames);
            fprintf(f, "abort_requested %zu\n", aborting);
            fprintf(f, "exit_requested %zu\n", exiting);
            fprintf(f, "suspend_unwind_requested %zu\n", suspended);
            pathTruncateTextEnd(&whole, f, summary_path);
        }
    }

    char list_path[PATH_MAX];
    if (snprintf(list_path, sizeof(list_path), "%s/list", vm_dir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f,
                    "idx vm_addr owner_addr root thread_id thread_count worker_count avail_workers "
                    "stack_depth frames chunk_bytes globals const_globals procedures shell_indexing\n");
            for (size_t i = 0; i < snapshot_count; ++i) {
                const VMProcSnapshot *snapshot = &snapshots[i];
                fprintf(f,
                        "%zu 0x%016" PRIxPTR " 0x%016" PRIxPTR " %d %d %d %d %d %zu %d %d %zu %zu %zu %d\n",
                        i,
                        snapshot->vm_address,
                        snapshot->thread_owner_address,
                        snapshot->is_root_vm ? 1 : 0,
                        snapshot->thread_id,
                        snapshot->thread_count,
                        snapshot->worker_count,
                        snapshot->available_workers,
                        snapshot->stack_depth,
                        snapshot->frame_count,
                        snapshot->chunk_bytecode_count,
                        snapshot->global_symbol_count,
                        snapshot->const_symbol_count,
                        snapshot->procedure_symbol_count,
                        snapshot->shell_indexing ? 1 : 0);
            }
            pathTruncateTextEnd(&whole, f, list_path);
        }
    }

    char by_addr_dir[PATH_MAX];
    if (snprintf(by_addr_dir, sizeof(by_addr_dir), "%s/by-address", vm_dir) <= 0) {
        return;
    }
    pathTruncateEnsureDir(by_addr_dir);
    pathTruncatePruneProcVmDirs(by_addr_dir, snapshots, snapshot_count);

    for (size_t i = 0; i < snapshot_count; ++i) {
        const VMProcSnapshot *snapshot = &snapshots[i];

        char vm_key[32];
        snprintf(vm_key, sizeof(vm_key), "%016" PRIxPTR, snapshot->vm_address);

        char vm_entry_dir[PATH_MAX];
        if (snprintf(vm_entry_dir, sizeof(vm_entry_dir), "%s/%s", by_addr_dir, vm_key) <= 0) {
            continue;
        }
        pathTruncateEnsureDir(vm_entry_dir);

        char info_path[PATH_MAX];
        if (snprintf(info_path, sizeof(info_path), "%s/info", vm_entry_dir) > 0) {
            PathTruncateText whole;
            FILE *f = pathTruncateTextBegin(&whole);
            if (f) {
                fprintf(f, "vm_address 0x%016" PRIxPTR "\n", snapshot->vm_address);
                fprintf(f, "thread_owner_address 0x%016" PRIxPTR "\n", snapshot->thread_owner_address);
                fprintf(f, "frontend_context_address 0x%016" PRIxPTR "\n", snapshot->frontend_context_address);
                fprintf(f, "chunk_address 0x%016" PRIxPTR "\n", snapshot->chunk_address);
                fprintf(f, "globals_address 0x%016" PRIxPTR "\n", snapshot->globals_address);
                fprintf(f, "const_globals_address 0x%016" PRIxPTR "\n", snapshot->const_globals_address);
                fprintf(f, "procedures_address 0x%016" PRIxPTR "\n", snapshot->procedures_address);
                fprintf(f, "mutex_owner_address 0x%016" PRIxPTR "\n", snapshot->mutex_owner_address);
                fprintf(f, "thread_id %d\n", snapshot->thread_id);
                fprintf(f, "thread_count %d\n", snapshot->thread_count);
                fprintf(f, "worker_count %d\n", snapshot->worker_count);
                fprintf(f, "available_workers %d\n", snapshot->available_workers);
                fprintf(f, "mutex_count %d\n", snapshot->mutex_count);
                fprintf(f, "frame_count %d\n", snapshot->frame_count);
                fprintf(f, "trace_head_instructions %d\n", snapshot->trace_head_instructions);
                fprintf(f, "trace_executed %d\n", snapshot->trace_executed);
                fprintf(f, "chunk_bytecode_count %d\n", snapshot->chunk_bytecode_count);
                fprintf(f, "stack_depth %zu\n", snapshot->stack_depth);
                fprintf(f, "global_symbol_count %zu\n", snapshot->global_symbol_count);
                fprintf(f, "const_symbol_count %zu\n", snapshot->const_symbol_count);
                fprintf(f, "procedure_symbol_count %zu\n", snapshot->procedure_symbol_count);
                fprintf(f, "is_root_vm %d\n", snapshot->is_root_vm ? 1 : 0);
                fprintf(f, "has_job_queue %d\n", snapshot->has_job_queue ? 1 : 0);
                fprintf(f, "shell_indexing %d\n", snapshot->shell_indexing ? 1 : 0);
                fprintf(f, "exit_requested %d\n", snapshot->exit_requested ? 1 : 0);
                fprintf(f, "abort_requested %d\n", snapshot->abort_requested ? 1 : 0);
                fprintf(f, "suspend_unwind_requested %d\n", snapshot->suspend_unwind_requested ? 1 : 0);
                pathTruncateTextEnd(&whole, f, info_path);
            }
        }

        char workers_path[PATH_MAX];
        if (snprintf(workers_path, sizeof(workers_path), "%s/workers", vm_entry_dir) <= 0) {
            continue;
        }
        PathTruncateText workers_file_whole;
        FILE *workers_file = pathTruncateTextBegin(&workers_file_whole);
        if (!workers_file) {
            continue;
        }
        if (!snapshot->is_root_vm) {
            fprintf(workers_file,
                    "worker vm; inspect owner 0x%016" PRIxPTR " for shared pool state\n",
                    snapshot->thread_owner_address);
            pathTruncateTextEnd(&workers_file_whole, workers_file, workers_path);
            continue;
        }

        // VM 2.0 Phase 5a checkpoint 5a-ii: VM_MAX_THREADS is now a growable
        // ceiling (default 4096, env-overridable), not a small fixed count
        // -- a `VMProcWorkerSnapshot workers[VM_MAX_THREADS]` stack array
        // would risk a stack overflow. This debug dump is inherently
        // best-effort (a representative snapshot, not an exhaustive one),
        // so it uses its own fixed, generous cap instead of coupling to the
        // VM's actual (possibly much larger) thread ceiling.
        enum { kWorkerSnapshotCap = 1024 };
        VMProcWorkerSnapshot *workers = (VMProcWorkerSnapshot *)malloc(
            sizeof(VMProcWorkerSnapshot) * kWorkerSnapshotCap);
        if (!workers) {
            pathTruncateTextEnd(&workers_file_whole, workers_file, workers_path);
            continue;
        }
        size_t worker_count = pathTruncateSnapshotProcVmWorkers(
            snapshot->vm_address,
            workers,
            kWorkerSnapshotCap);
        fprintf(workers_file,
                "slot vm_addr in_pool active idle paused cancel kill owns_vm pool_worker "
                "awaiting_reuse ready_for_reuse status_ready result_ready generation "
                "queued_at started_at finished_at cpu_seconds rss_start rss_end name\n");
        for (size_t w = 0; w < worker_count; ++w) {
            const VMProcWorkerSnapshot *worker = &workers[w];
            double cpu_seconds = pathTruncateThreadCpuSeconds(&worker->metrics);
            unsigned long long rss_start = (unsigned long long)worker->metrics.start.rssBytes;
            unsigned long long rss_end = (unsigned long long)worker->metrics.end.rssBytes;
            fprintf(workers_file,
                    "%d 0x%016" PRIxPTR " %d %d %d %d %d %d %d %d %d %d %d %d %d "
                    "%.6f %.6f %.6f %.6f %llu %llu %s\n",
                    worker->slot_id,
                    worker->vm_address,
                    worker->in_pool ? 1 : 0,
                    worker->active ? 1 : 0,
                    worker->idle ? 1 : 0,
                    worker->paused ? 1 : 0,
                    worker->cancel_requested ? 1 : 0,
                    worker->kill_requested ? 1 : 0,
                    worker->owns_vm ? 1 : 0,
                    worker->pool_worker ? 1 : 0,
                    worker->awaiting_reuse ? 1 : 0,
                    worker->ready_for_reuse ? 1 : 0,
                    worker->status_ready ? 1 : 0,
                    worker->result_ready ? 1 : 0,
                    worker->pool_generation,
                    pathTruncateTimespecToSeconds(worker->queued_at),
                    pathTruncateTimespecToSeconds(worker->started_at),
                    pathTruncateTimespecToSeconds(worker->finished_at),
                    cpu_seconds,
                    rss_start,
                    rss_end,
                    worker->name[0] ? worker->name : "-");
        }
        free(workers);
        pathTruncateTextEnd(&workers_file_whole, workers_file, workers_path);
    }
}

static void pathTruncateEnsureProcBootIdentity(void) {
    pathTruncateNoteBoot();
    if (g_procBootTime == 0) {
        g_procBootTime = time(NULL);
    }
    if (g_procBootId[0] == '\0') {
        uint64_t a = (uint64_t)time(NULL);
        uint64_t b = (uint64_t)getpid() ^ (uint64_t)(uintptr_t)&a;
        uint32_t p0 = (uint32_t)(a & 0xffffffffu);
        uint16_t p1 = (uint16_t)((a >> 32) & 0xffffu);
        uint16_t p2 = (uint16_t)((a >> 48) & 0xffffu);
        uint16_t p3 = (uint16_t)(b & 0xffffu);
        uint16_t p4a = (uint16_t)((b >> 16) & 0xffffu);
        uint16_t p4b = (uint16_t)((b >> 32) & 0xffffu);
        uint16_t p4c = (uint16_t)((b >> 48) & 0xffffu);
        snprintf(g_procBootId,
                 sizeof(g_procBootId),
                 "%08x-%04x-%04x-%04x-%04x%04x%04x",
                 p0, p1, p2, p3, p4a, p4b, p4c);
    }
}

static void pathTruncateResolveExePath(const char *prefix, char *out, size_t out_size) {
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';
    char host_path[PATH_MAX];
    host_path[0] = '\0';
#if defined(__APPLE__)
    uint32_t size = (uint32_t)sizeof(host_path);
    if (_NSGetExecutablePath(host_path, &size) == 0) {
        char resolved[PATH_MAX];
        if (realpath(host_path, resolved)) {
            snprintf(host_path, sizeof(host_path), "%s", resolved);
        }
    }
#endif
    if (host_path[0] == '\0') {
        snprintf(out, out_size, "/bin/exsh");
        return;
    }
    pathTruncateProcStripContainerPrefix(prefix, host_path, out, out_size);
}

static void pathTruncateEnsureProcPidDir(const char *procdir, int pid) {
    if (!procdir || pid <= 0) {
        return;
    }
    char pid_dir[PATH_MAX];
    if (snprintf(pid_dir, sizeof(pid_dir), "%s/%d", procdir, pid) <= 0) {
        return;
    }
    struct stat st;
    if (stat(pid_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        return;
    }
    pathTruncateEnsureDir(pid_dir);
}

/* What /proc/<pid>/fd lists. A vproc's numbers are slots in its table, which is all a
 * program there knows of. Only the app itself, which no vproc stands for, has the
 * host's, and *host_table says which it was. A pid with neither has nothing to show. */
/* The open descriptors of a task from `first` on and below `end`. */
static size_t pathTruncateCollectProcFds(pid_t pid, size_t first, size_t end, VProcFdSnapshot *out, bool *host_table) {
    *host_table = false;
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    ssize_t slots = end == first + 1 ? vprocSnapshotFd((int)pid, (int)first, out)
                                     : vprocSnapshotFds((int)pid, out, end);
    if (slots >= 0) {
        return (size_t)slots;
    }
    if (pid != getpid()) {
        return 0;
    }
#endif
    *host_table = true;
    size_t count = 0;
    for (size_t fd = first; fd < end; ++fd) {
        if (fcntl((int)fd, F_GETFD) < 0) {
            continue;
        }
        off_t pos = lseek((int)fd, 0, SEEK_CUR);
        int open_flags = fcntl((int)fd, F_GETFL);
        out[count].fd = (int)fd;
        out[count].open_flags = open_flags < 0 ? 0 : open_flags;
        out[count].pos = pos < 0 ? 0 : pos;
        count++;
    }
    return count;
}

static bool pathTruncateVprocFdTarget(pid_t pid, int fd, char *out, size_t size) {
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    return vprocFdLinkTarget((int)pid, fd, out, size);
#else
    (void)pid; (void)fd; (void)out; (void)size;
    return false;
#endif
}

/* How many descriptors the task's table has room for: every number it has is below this. */
static long pathTruncateTaskFdRoom(pid_t pid) {
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    ssize_t slots = vprocSnapshotFds((int)pid, NULL, 0);
    if (slots > 0) {
        return (long)slots;
    }
#else
    (void)pid;
#endif
    long open_max = sysconf(_SC_OPEN_MAX);
    return open_max > 0 && open_max < 1024 ? open_max : 1024;
}

/* The entry of one descriptor in /proc/<pid>/fd and in fdinfo. */
static void pathTruncateWriteProcPidFd(const char *prefix,
                                       const char *fd_dir,
                                       const char *fdinfo_dir,
                                       pid_t pid,
                                       const VProcFdSnapshot *row,
                                       bool host_table) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%d", fd_dir, row->fd) > 0) {
        char host_ref[64];
        char host_target[PATH_MAX];
        snprintf(host_ref, sizeof(host_ref), "/dev/fd/%d", row->fd);
        ssize_t n = host_table ? readlink(host_ref, host_target, sizeof(host_target) - 1) : -1;
        if (n >= 0) {
            host_target[n] = '\0';
        } else if (host_table || !pathTruncateVprocFdTarget(pid, row->fd, host_target, sizeof(host_target))) {
            snprintf(host_target, sizeof(host_target), "%s", host_ref);
        }
        char virtual_target[PATH_MAX];
        if (host_target[0] == '/') {
            pathTruncateProcStripContainerPrefix(prefix, host_target, virtual_target, sizeof(virtual_target));
        } else {
            snprintf(virtual_target, sizeof(virtual_target), "%s", host_target);
        }
        pathTruncateEnsureSymlink(path, virtual_target[0] ? virtual_target : "/dev/null");
    }
    if (snprintf(path, sizeof(path), "%s/%d", fdinfo_dir, row->fd) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "pos:\t%lld\n", (long long)row->pos);
            fprintf(f, "flags:\t0%o\n", row->open_flags);
            fprintf(f, "mnt_id:\t0\n");
            pathTruncateTextEnd(&whole, f, path);
        }
    }
}

/* /proc/<pid>/fd and fdinfo, from the task's table as it is now. With `only` not negative the
 * entries of that descriptor alone: ls looks at each of them, and wrote all for each. */
static void pathTruncateWriteProcPidFds(const char *prefix, const char *pid_dir, pid_t pid, long only) {
    char fd_dir[PATH_MAX];
    char fdinfo_dir[PATH_MAX];
    snprintf(fd_dir, sizeof(fd_dir), "%s/fd", pid_dir);
    snprintf(fdinfo_dir, sizeof(fdinfo_dir), "%s/fdinfo", pid_dir);
    pathTruncateEnsureDir(fd_dir);
    pathTruncateEnsureDir(fdinfo_dir);

    bool host_table = false;
    if (only >= 0) {
        VProcFdSnapshot row;
        if (pathTruncateCollectProcFds(pid, (size_t)only, (size_t)only + 1, &row, &host_table) == 1) {
            pathTruncateWriteProcPidFd(prefix, fd_dir, fdinfo_dir, pid, &row, host_table);
            return;
        }
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%ld", fd_dir, only) > 0) {
            unlink(path);
        }
        if (snprintf(path, sizeof(path), "%s/%ld", fdinfo_dir, only) > 0) {
            unlink(path);
        }
        return;
    }

    long open_max = pathTruncateTaskFdRoom(pid);
    bool *fd_keep = (bool *)calloc((size_t)open_max, sizeof(bool));
    VProcFdSnapshot *fd_table = (VProcFdSnapshot *)calloc((size_t)open_max, sizeof(VProcFdSnapshot));
    size_t fd_count = fd_table ? pathTruncateCollectProcFds(pid, 0, (size_t)open_max, fd_table, &host_table) : 0;
    for (size_t row = 0; row < fd_count; ++row) {
        if (fd_keep) {
            fd_keep[fd_table[row].fd] = true;
        }
        pathTruncateWriteProcPidFd(prefix, fd_dir, fdinfo_dir, pid, &fd_table[row], host_table);
    }
    free(fd_table);
    if (fd_keep) {
        pathTruncatePruneNumericDirectoryChildren(fd_dir, fd_keep, open_max);
        pathTruncatePruneNumericDirectoryChildren(fdinfo_dir, fd_keep, open_max);
        free(fd_keep);
    }
}

/* The numbers of /proc/<pid>/stat that come from the task: what Linux puts there. */
typedef struct {
    char state;
    int pgrp;
    int session;
    unsigned long tty_nr;
    int tpgid;
    unsigned long long utime;
    unsigned long long stime;
    unsigned long long start_ticks;
} PathTruncateProcStatFields;

/* task is the process's row, or NULL for one the table doesn't hold, which has used no CPU
 * time that was measured and is taken to have started now. The times were shares of the time
 * since boot, 2% and 1%: a shell a second old showed minutes of CPU time, and w's JCPU and
 * PCPU were those. tty_nr was 0 and the group and session the pid, so w found no process on
 * any terminal. */
static PathTruncateProcStatFields pathTruncateProcStatFields(pid_t pid,
                                                             const PathTruncateVProcSnapshot *task,
                                                             double uptime_secs,
                                                             long hz) {
    PathTruncateProcStatFields fields;
    fields.state = 'R';
    fields.pgrp = (int)pid;
    fields.session = (int)pid;
    fields.tty_nr = 0;
    fields.tpgid = -1;
    fields.utime = 0;
    fields.stime = 0;
    fields.start_ticks = (unsigned long long)(uptime_secs * (double)hz);
    if (!task) {
        return fields;
    }
    if (task->zombie || task->exited) {
        fields.state = 'Z';
    } else if (task->stopped) {
        fields.state = 'T';
    }
    if (task->pgid > 0) {
        fields.pgrp = task->pgid;
    }
    if (task->sid > 0) {
        fields.session = task->sid;
    }
    if (task->tty_pty_num >= 0) {
        /* Linux's new_encode_dev of pts/N, which is device 136:N. */
        unsigned minor = (unsigned)task->tty_pty_num;
        fields.tty_nr = (minor & 0xffu) | (136u << 8) | ((unsigned long)(minor & ~0xffu) << 12);
        if (task->fg_pgid > 0) {
            fields.tpgid = task->fg_pgid;
        }
    }
    /* The task's times are hundredths of a second. */
    if (task->rusage_utime > 0) {
        fields.utime = (unsigned long long)task->rusage_utime * (unsigned long long)hz / 100ull;
    }
    if (task->rusage_stime > 0) {
        fields.stime = (unsigned long long)task->rusage_stime * (unsigned long long)hz / 100ull;
    }
    if (task->start_mono_ns > 0) {
        uint64_t since_boot_ns =
            task->start_mono_ns > g_procBootMonoNs ? task->start_mono_ns - g_procBootMonoNs : 0;
        fields.start_ticks = (unsigned long long)(((double)since_boot_ns / 1e9) * (double)hz);
    }
    return fields;
}

/* Takes the next name off `rest`, or gives NULL when there is none. */
static const char *pathTruncateNextName(const char **rest, char *name, size_t size) {
    while (**rest == '/') {
        (*rest)++;
    }
    size_t length = strcspn(*rest, "/");
    snprintf(name, size, "%.*s", (int)(length < size ? length : size), *rest);
    *rest += length;
    return length > 0 ? name : NULL;
}

/* The path of `name` in `dir` if it is to be written: `only` is the name asked for, NULL for all. */
static bool pathTruncateEntryPath(char path[PATH_MAX], const char *dir, const char *name, const char *only) {
    return (!only || strcmp(name, only) == 0) && snprintf(path, PATH_MAX, "%s/%s", dir, name) < PATH_MAX;
}

/* proc_name is its command line. Its `comm`, which stat and status repeat, is the program's name
 * alone, as on Linux: scripts split /proc/<pid>/stat at blanks. `rest` is what is asked for, a path in
 * the task's directory, and "" is everything: `ls -R /proc` looks at each name, and writing all of them
 * for each took seconds. */
static void pathTruncateWriteProcPidEntries(const char *procdir,
                                            const char *prefix,
                                            pid_t pid,
                                            pid_t ppid,
                                            const char *proc_name,
                                            const PathTruncateVProcSnapshot *task,
                                            uint64_t mem_total_kb,
                                            double uptime_secs,
                                            const char *rest) {
    if (!procdir || !proc_name) {
        return;
    }
    char first[64];
    char second[64];
    char third[64];
    const char *only = pathTruncateNextName(&rest, first, sizeof(first));
    const char *inner = pathTruncateNextName(&rest, second, sizeof(second));
    if (only && strcmp(only, "task") == 0) {
        inner = pathTruncateNextName(&rest, third, sizeof(third));
    }
    const char *comm = task && task->comm[0] ? task->comm : proc_name;

    char pid_dir[PATH_MAX];
    if (snprintf(pid_dir, sizeof(pid_dir), "%s/%d", procdir, (int)pid) <= 0) {
        return;
    }
    pathTruncateEnsureDir(pid_dir);

    char comm_path[PATH_MAX];
    if (pathTruncateEntryPath(comm_path, pid_dir, "comm", only)) {
        char line[128];
        snprintf(line, sizeof(line), "%s\n", comm);
        write_text_file(comm_path, line);
    }

    char cmdline_path[PATH_MAX];
    if (pathTruncateEntryPath(cmdline_path, pid_dir, "cmdline", only)) {
        char cmdline[128];
        size_t n = (size_t)snprintf(cmdline, sizeof(cmdline), "%s", proc_name);
        if (n + 1 < sizeof(cmdline)) {
            cmdline[n] = '\0';
            pathTruncateWriteBinaryFile(cmdline_path, cmdline, n + 1);
        } else {
            write_text_file(cmdline_path, "exsh");
        }
    }
    char environ_path[PATH_MAX];
    if (pathTruncateEntryPath(environ_path, pid_dir, "environ", only)) {
        pathTruncateWriteProcEnviron(environ_path);
    }

    char status_path[PATH_MAX];
    if (pathTruncateEntryPath(status_path, pid_dir, "status", only)) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            uid_t uid = getuid();
            gid_t gid = getgid();
            long open_max = pathTruncateTaskFdRoom(pid);
            fprintf(f, "Name:\t%s\n", comm);
            fprintf(f, "State:\tR (running)\n");
            fprintf(f, "Tgid:\t%d\n", (int)pid);
            fprintf(f, "Pid:\t%d\n", (int)pid);
            fprintf(f, "PPid:\t%d\n", (int)ppid);
            fprintf(f, "Uid:\t%u\t%u\t%u\t%u\n", (unsigned)uid, (unsigned)uid, (unsigned)uid, (unsigned)uid);
            fprintf(f, "Gid:\t%u\t%u\t%u\t%u\n", (unsigned)gid, (unsigned)gid, (unsigned)gid, (unsigned)gid);
            fprintf(f, "FDSize:\t%ld\n", open_max);
            fprintf(f, "Threads:\t1\n");
            fprintf(f, "VmSize:\t%llu kB\n", (unsigned long long)(mem_total_kb / 8));
            fprintf(f, "VmRSS:\t%llu kB\n", (unsigned long long)(mem_total_kb / 16));
            pathTruncateTextEnd(&whole, f, status_path);
        }
    }
    char statm_path[PATH_MAX];
    if (pathTruncateEntryPath(statm_path, pid_dir, "statm", only)) {
        long page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0) {
            page_size = 4096;
        }
        unsigned long long size_pages = (mem_total_kb * 1024ull / 8ull) / (unsigned long long)page_size;
        unsigned long long rss_pages = (mem_total_kb * 1024ull / 16ull) / (unsigned long long)page_size;
        char buf[128];
        snprintf(buf, sizeof(buf), "%llu %llu 0 0 0 0 0\n", size_pages, rss_pages);
        write_text_file(statm_path, buf);
    }

    char stat_path[PATH_MAX];
    if (pathTruncateEntryPath(stat_path, pid_dir, "stat", only)) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            long hz = sysconf(_SC_CLK_TCK);
            if (hz <= 0) {
                hz = 100;
            }
            PathTruncateProcStatFields fields = pathTruncateProcStatFields(pid, task, uptime_secs, hz);
            unsigned long long vsize = (unsigned long long)(mem_total_kb * 1024ull / 8ull);
            long rss = (long)(mem_total_kb / 16ull);
            fprintf(f,
                    "%d (%s) %c %d %d %d %lu %d 4194304 0 0 0 0 %llu %llu 0 0 20 0 1 0 %llu %llu %ld 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                    (int)pid,
                    comm,
                    fields.state,
                    (int)ppid,
                    fields.pgrp,
                    fields.session,
                    fields.tty_nr,
                    fields.tpgid,
                    fields.utime,
                    fields.stime,
                    fields.start_ticks,
                    vsize,
                    rss);
            pathTruncateTextEnd(&whole, f, stat_path);
        }
    }
    char io_path[PATH_MAX];
    if (pathTruncateEntryPath(io_path, pid_dir, "io", only)) {
        write_text_file(io_path,
                        "rchar: 0\n"
                        "wchar: 0\n"
                        "syscr: 0\n"
                        "syscw: 0\n"
                        "read_bytes: 0\n"
                        "write_bytes: 0\n"
                        "cancelled_write_bytes: 0\n");
    }
    char cgroup_path[PATH_MAX];
    if (pathTruncateEntryPath(cgroup_path, pid_dir, "cgroup", only)) {
        write_text_file(cgroup_path, "0::/\n");
    }
    char limits_path[PATH_MAX];
    if (pathTruncateEntryPath(limits_path, pid_dir, "limits", only)) {
        pathTruncateWriteProcLimits(limits_path, pid);
    }
    char wchan_path[PATH_MAX];
    if (pathTruncateEntryPath(wchan_path, pid_dir, "wchan", only)) {
        write_text_file(wchan_path, "0\n");
    }
    char sched_path[PATH_MAX];
    if (pathTruncateEntryPath(sched_path, pid_dir, "sched", only)) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "%s (%d, #threads: 1)\n", comm, (int)pid);
            fprintf(f, "se.exec_start                                : 0.000000\n");
            fprintf(f, "se.vruntime                                  : 0.000000\n");
            fprintf(f, "se.sum_exec_runtime                          : 0.000000\n");
            fprintf(f, "nr_switches                                  : 0\n");
            fprintf(f, "nr_voluntary_switches                        : 0\n");
            fprintf(f, "nr_involuntary_switches                      : 0\n");
            pathTruncateTextEnd(&whole, f, sched_path);
        }
    }
    char schedstat_path[PATH_MAX];
    if (pathTruncateEntryPath(schedstat_path, pid_dir, "schedstat", only)) {
        write_text_file(schedstat_path, "0 0 0\n");
    }
    char stack_path[PATH_MAX];
    if (pathTruncateEntryPath(stack_path, pid_dir, "stack", only)) {
        write_text_file(stack_path, "[<0>] userspace\n");
    }
    char cpuset_path[PATH_MAX];
    if (pathTruncateEntryPath(cpuset_path, pid_dir, "cpuset", only)) {
        write_text_file(cpuset_path, "/\n");
    }
    char oom_score_path[PATH_MAX];
    if (pathTruncateEntryPath(oom_score_path, pid_dir, "oom_score", only)) {
        write_text_file(oom_score_path, "0\n");
    }
    char oom_adj_path[PATH_MAX];
    if (pathTruncateEntryPath(oom_adj_path, pid_dir, "oom_score_adj", only)) {
        write_text_file(oom_adj_path, "0\n");
    }
    char personality_path[PATH_MAX];
    if (pathTruncateEntryPath(personality_path, pid_dir, "personality", only)) {
        write_text_file(personality_path, "00000000\n");
    }
    char loginuid_path[PATH_MAX];
    if (pathTruncateEntryPath(loginuid_path, pid_dir, "loginuid", only)) {
        /* Linux sets this at login and every process started from that login keeps it;
         * what no login started has it unset. Every process here but the first comes
         * from a tab's login. `last` reads it to tell a live login from one that left
         * no logout record, and called every live one gone. */
        char loginuid_text[32];
        if (pid > 1 && ppid > 0) {
            snprintf(loginuid_text, sizeof(loginuid_text), "%u\n", (unsigned)getuid());
        } else {
            snprintf(loginuid_text, sizeof(loginuid_text), "4294967295\n");
        }
        write_text_file(loginuid_path, loginuid_text);
    }
    char sessionid_path[PATH_MAX];
    if (pathTruncateEntryPath(sessionid_path, pid_dir, "sessionid", only)) {
        write_text_file(sessionid_path, "0\n");
    }
    char attr_dir[PATH_MAX];
    if (pathTruncateEntryPath(attr_dir, pid_dir, "attr", only)) {
        pathTruncateEnsureDir(attr_dir);
        char pathbuf[PATH_MAX];
        if (pathTruncateEntryPath(pathbuf, attr_dir, "current", inner)) {
            write_text_file(pathbuf, "unconfined\n");
        }
        if (pathTruncateEntryPath(pathbuf, attr_dir, "prev", inner)) {
            write_text_file(pathbuf, "unconfined\n");
        }
        if (pathTruncateEntryPath(pathbuf, attr_dir, "exec", inner)) {
            write_text_file(pathbuf, "unconfined\n");
        }
        if (pathTruncateEntryPath(pathbuf, attr_dir, "fscreate", inner)) {
            write_text_file(pathbuf, "unconfined\n");
        }
        if (pathTruncateEntryPath(pathbuf, attr_dir, "keycreate", inner)) {
            write_text_file(pathbuf, "unconfined\n");
        }
        if (pathTruncateEntryPath(pathbuf, attr_dir, "sockcreate", inner)) {
            write_text_file(pathbuf, "unconfined\n");
        }
    }
    char mounts_path[PATH_MAX];
    if (pathTruncateEntryPath(mounts_path, pid_dir, "mounts", only)) {
        pathTruncateEnsureSymlink(mounts_path, "../mounts");
    }
    char net_path[PATH_MAX];
    if (pathTruncateEntryPath(net_path, pid_dir, "net", only)) {
        pathTruncateEnsureSymlink(net_path, "../net");
    }
    char mountinfo_path[PATH_MAX];
    if (pathTruncateEntryPath(mountinfo_path, pid_dir, "mountinfo", only)) {
        pathTruncateEnsureSymlink(mountinfo_path, "../mountinfo");
    }
    char task_dir[PATH_MAX];
    if (pathTruncateEntryPath(task_dir, pid_dir, "task", only)) {
        pathTruncateEnsureDir(task_dir);
        char task_tid_dir[PATH_MAX];
        if (snprintf(task_tid_dir, sizeof(task_tid_dir), "%s/%d", task_dir, (int)pid) > 0) {
            struct stat task_st;
            if (lstat(task_tid_dir, &task_st) == 0 && S_ISLNK(task_st.st_mode)) {
                unlink(task_tid_dir);
            }
            pathTruncateEnsureDir(task_tid_dir);

            char pathbuf[PATH_MAX];
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "comm", inner)) {
                char line[128];
                snprintf(line, sizeof(line), "%s\n", comm);
                write_text_file(pathbuf, line);
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "status", inner)) {
                PathTruncateText whole;
                FILE *f = pathTruncateTextBegin(&whole);
                if (f) {
                    uid_t uid = getuid();
                    gid_t gid = getgid();
                    fprintf(f, "Name:\t%s\n", comm);
                    fprintf(f, "State:\tR (running)\n");
                    fprintf(f, "Tgid:\t%d\n", (int)pid);
                    fprintf(f, "Pid:\t%d\n", (int)pid);
                    fprintf(f, "PPid:\t%d\n", (int)ppid);
                    fprintf(f, "Uid:\t%u\t%u\t%u\t%u\n",
                            (unsigned)uid, (unsigned)uid, (unsigned)uid, (unsigned)uid);
                    fprintf(f, "Gid:\t%u\t%u\t%u\t%u\n",
                            (unsigned)gid, (unsigned)gid, (unsigned)gid, (unsigned)gid);
                    fprintf(f, "Threads:\t1\n");
                    pathTruncateTextEnd(&whole, f, pathbuf);
                }
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "stat", inner)) {
                PathTruncateText whole;
                FILE *f = pathTruncateTextBegin(&whole);
                if (f) {
                    long hz = sysconf(_SC_CLK_TCK);
                    if (hz <= 0) {
                        hz = 100;
                    }
                    PathTruncateProcStatFields fields =
                        pathTruncateProcStatFields(pid, task, uptime_secs, hz);
                    fprintf(f,
                            "%d (%s) %c %d %d %d %lu %d 4194304 0 0 0 0 %llu %llu 0 0 20 0 1 0 %llu 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                            (int)pid,
                            comm,
                            fields.state,
                            (int)ppid,
                            fields.pgrp,
                            fields.session,
                            fields.tty_nr,
                            fields.tpgid,
                            fields.utime,
                            fields.stime,
                            fields.start_ticks);
                    pathTruncateTextEnd(&whole, f, pathbuf);
                }
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "sched", inner)) {
                PathTruncateText whole;
                FILE *f = pathTruncateTextBegin(&whole);
                if (f) {
                    fprintf(f, "%s (%d, #threads: 1)\n", comm, (int)pid);
                    fprintf(f, "se.exec_start                                : 0.000000\n");
                    fprintf(f, "se.vruntime                                  : 0.000000\n");
                    fprintf(f, "se.sum_exec_runtime                          : 0.000000\n");
                    fprintf(f, "nr_switches                                  : 0\n");
                    fprintf(f, "nr_voluntary_switches                        : 0\n");
                    fprintf(f, "nr_involuntary_switches                      : 0\n");
                    pathTruncateTextEnd(&whole, f, pathbuf);
                }
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "schedstat", inner)) {
                write_text_file(pathbuf, "0 0 0\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "stack", inner)) {
                write_text_file(pathbuf, "[<0>] userspace\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "wchan", inner)) {
                write_text_file(pathbuf, "0\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "cgroup", inner)) {
                write_text_file(pathbuf, "0::/\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "io", inner)) {
                write_text_file(pathbuf,
                                "rchar: 0\n"
                                "wchar: 0\n"
                                "syscr: 0\n"
                                "syscw: 0\n"
                                "read_bytes: 0\n"
                                "write_bytes: 0\n"
                                "cancelled_write_bytes: 0\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "cpuset", inner)) {
                write_text_file(pathbuf, "/\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "personality", inner)) {
                write_text_file(pathbuf, "00000000\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "children", inner)) {
                write_text_file(pathbuf, "\n");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "cwd", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../cwd");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "exe", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../exe");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "root", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../root");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "fd", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../fd");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "fdinfo", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../fdinfo");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "mounts", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../mounts");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "mountinfo", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../mountinfo");
            }
            if (pathTruncateEntryPath(pathbuf, task_tid_dir, "net", inner)) {
                pathTruncateEnsureSymlink(pathbuf, "../../net");
            }
        }
    }

    char cwd_path[PATH_MAX];
    if (pathTruncateEntryPath(cwd_path, pid_dir, "cwd", only)) {
        char cwd_virtual[PATH_MAX];
        cwd_virtual[0] = '\0';
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
        /* A task's directory is its own: the host process stays in one. */
        (void)vprocTaskCwd((int)pid, cwd_virtual, sizeof(cwd_virtual));
#endif
        if (!cwd_virtual[0]) {
            char cwd_host[PATH_MAX];
            if (!getcwd(cwd_host, sizeof(cwd_host))) {
                snprintf(cwd_host, sizeof(cwd_host), "/");
            }
            pathTruncateProcStripContainerPrefix(prefix, cwd_host, cwd_virtual, sizeof(cwd_virtual));
        }
        pathTruncateEnsureSymlink(cwd_path, cwd_virtual[0] ? cwd_virtual : "/");
    }

    char exe_path[PATH_MAX];
    if (pathTruncateEntryPath(exe_path, pid_dir, "exe", only)) {
        char exe_virtual[PATH_MAX];
        pathTruncateResolveExePath(prefix, exe_virtual, sizeof(exe_virtual));
        pathTruncateEnsureSymlink(exe_path, exe_virtual[0] ? exe_virtual : "/bin/exsh");
    }
    char root_path[PATH_MAX];
    if (pathTruncateEntryPath(root_path, pid_dir, "root", only)) {
        pathTruncateEnsureSymlink(root_path, "/");
    }

    if (!only) {
        pathTruncateWriteProcPidFds(prefix, pid_dir, pid, -1);
    }
}

static uint64_t pathTruncateMemTotalKb(void) {
    uint64_t mem_bytes = 0;
#if defined(__APPLE__)
    size_t size = sizeof(mem_bytes);
    if (sysctlbyname("hw.memsize", &mem_bytes, &size, NULL, 0) != 0) {
        mem_bytes = 0;
    }
#endif
    return mem_bytes >= 1024ull ? mem_bytes / 1024ull : 1024ull * 1024ull;
}

/* Every task's row, for the caller to free. */
static PathTruncateVProcSnapshot *pathTruncateAllTasks(size_t *count) {
    size_t room = pathTruncateSnapshotVProcState(NULL, 0) + 32;
    PathTruncateVProcSnapshot *rows = (PathTruncateVProcSnapshot *)calloc(room, sizeof(*rows));
    *count = rows ? pathTruncateSnapshotVProcState(rows, room) : 0;
    return rows;
}

/* /proc's `self` is one link for all tasks, so it says the last one that looked. Only the link itself
 * is read as one: see pathTruncateOwnProcPath. */
static void pathTruncateLinkSelf(const char *procdir, int pid) {
    char link_path[PATH_MAX];
    char target[64];
    if (snprintf(link_path, sizeof(link_path), "%s/self", procdir) > 0) {
        snprintf(target, sizeof(target), "%d", pid);
        pathTruncateEnsureSymlink(link_path, target);
    }
    if (snprintf(link_path, sizeof(link_path), "%s/thread-self", procdir) > 0) {
        snprintf(target, sizeof(target), "%d/task/%d", pid, pid);
        pathTruncateEnsureSymlink(link_path, target);
    }
}

static int pathTruncateOwnProcPid(void) {
    int pid = pathTruncateCurrentVProcPid();
    return pid > 0 ? pid : (int)getpid();
}

/* A name under /proc/self or /proc/thread-self with the task's number in it. Through the link it
 * could be another task's, one that looked between this lookup and the open. */
static const char *pathTruncateOwnProcPath(const char *path, char *buf, size_t size) {
    const char *names = path;
    if (strncmp(names, "/private/proc/", 14) == 0) {
        names += 8;
    }
    int root = (int)(names + 5 - path);
    int written = 0;
    if (strncmp(names, "/proc/self/", 11) == 0) {
        written = snprintf(buf, size, "%.*s/%d/%s", root, path, pathTruncateOwnProcPid(), names + 11);
    } else if (strncmp(names, "/proc/thread-self/", 18) == 0) {
        int pid = pathTruncateOwnProcPid();
        written = snprintf(buf, size, "%.*s/%d/task/%d/%s", root, path, pid, pid, names + 18);
    }
    return written > 0 && (size_t)written < size ? buf : path;
}

/* Whether one of the names in `path` is `name`. */
static bool pathTruncatePathHasName(const char *path, const char *name) {
    size_t length = strlen(name);
    for (const char *at = path; *at;) {
        const char *end = strchr(at, '/');
        size_t here = end ? (size_t)(end - at) : strlen(at);
        if (here == length && strncmp(at, name, length) == 0) {
            return true;
        }
        at += here;
        while (*at == '/') {
            at++;
        }
    }
    return false;
}

/* Directories of tasks that are gone. A few at a time, unless every one has to go. */
static void pathTruncatePruneTasks(const char *procdir,
                                   const PathTruncateVProcSnapshot *rows,
                                   size_t count,
                                   int also,
                                   bool all) {
    uint64_t now_ms = pathTruncateMonotonicMs();
    uint64_t interval_ms = g_procPrunePending ? 250 : 2000;
    if (!all && now_ms != 0 && g_procRefreshLastPruneMs != 0 && now_ms > g_procRefreshLastPruneMs &&
        now_ms - g_procRefreshLastPruneMs < interval_ms) {
        return;
    }
    int *keep = (int *)calloc(count + 1, sizeof(int));
    if (!keep) {
        return;
    }
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
        if (rows[i].pid > 0) {
            keep[kept++] = rows[i].pid;
        }
    }
    if (also > 0) {
        keep[kept++] = also;
    }
    g_procPrunePending = pathTruncatePruneNumericDirectoryChildrenByPidList(procdir, keep, kept, all ? 0 : 64);
    free(keep);
    if (now_ms != 0) {
        g_procRefreshLastPruneMs = now_ms;
    }
}

/* Writes what a name in /proc/<pid> needs, `rest` being the part behind the number. */
static void pathTruncateWriteTask(const char *procdir,
                                  const char *prefix,
                                  int pid,
                                  const char *rest,
                                  const PathTruncateVProcSnapshot *task) {
    char pid_dir[PATH_MAX];
    if (snprintf(pid_dir, sizeof(pid_dir), "%s/%d", procdir, pid) <= 0) {
        return;
    }
    if (pathTruncateProcPrefixMatch(rest, "fd") || pathTruncateProcPrefixMatch(rest, "fdinfo")) {
        pathTruncateEnsureDir(pid_dir);
        const char *number = strchr(rest, '/');
        char *end = NULL;
        long only = number && isdigit((unsigned char)number[1]) ? strtol(number + 1, &end, 10) : -1;
        if (only > INT_MAX - 1 || (end && *end != '\0' && *end != '/')) {
            only = -1;
        }
        pathTruncateWriteProcPidFds(prefix, pid_dir, (pid_t)pid, only);
        return;
    }
    pid_t parent = 0;
    const char *name = "proc";
    if (task) {
        parent = task->parent_pid > 0 ? (pid_t)task->parent_pid : 0;
        name = task->command[0] ? task->command : (task->comm[0] ? task->comm : "vproc");
    } else if (pid == (int)getpid()) {
        parent = getppid() > 0 ? getppid() : 0;
    }
    /* `root` is made last, so its directory has every name. */
    struct stat st;
    char last[PATH_MAX];
    bool whole = pathTruncateEntryPath(last, pid_dir, "root", NULL) && lstat(last, &st) == 0;
    if (!whole || *rest) {
        pathTruncateWriteProcPidEntries(procdir,
                                        prefix,
                                        (pid_t)pid,
                                        parent,
                                        name,
                                        task,
                                        pathTruncateMemTotalKb(),
                                        pathTruncateProcUptimeSecs(),
                                        whole ? rest : "");
    }
}

/* A directory for every task and for no other, and the links. With `rest`, the part of a pattern behind
 * the numbers, also the names in them that it may match. */
static void pathTruncateListTasks(const char *procdir, const char *prefix, const char *rest) {
    size_t count = 0;
    PathTruncateVProcSnapshot *rows = pathTruncateAllTasks(&count);
    int own = pathTruncateOwnProcPid();
    bool listed = false;
    for (size_t i = 0; i < count; ++i) {
        pathTruncateEnsureProcPidDir(procdir, rows[i].pid);
        if (*rest && rows[i].pid > 0) {
            pathTruncateWriteTask(procdir, prefix, rows[i].pid, rest, &rows[i]);
        }
        listed = listed || rows[i].pid == own;
    }
    /* The process itself is no task, unless there are none. */
    int also = !listed && (count == 0 || own != (int)getpid()) ? own : 0;
    pathTruncateEnsureProcPidDir(procdir, also);
    pathTruncateLinkSelf(procdir, own);
    pathTruncatePruneTasks(procdir, rows, count, also, true);
    free(rows);
}

/* The same for one task: its files and no other's. `cat <(...)` opens /dev/fd/N, and writing every
 * task's files for each of those made the work grow with the square of their number. No such task, no
 * directory: `while [ -d /proc/$pid ]` has to end. */
static void pathTruncateRefreshTask(const char *procdir, const char *prefix, int pid, const char *rest) {
    char pid_dir[PATH_MAX];
    if (snprintf(pid_dir, sizeof(pid_dir), "%s/%d", procdir, pid) <= 0) {
        return;
    }
    size_t count = 0;
    PathTruncateVProcSnapshot *rows = pathTruncateAllTasks(&count);
    const PathTruncateVProcSnapshot *task = NULL;
    for (size_t i = 0; i < count && !task; ++i) {
        if (rows[i].pid == pid) {
            task = &rows[i];
        }
    }
    int own = pathTruncateOwnProcPid();
    if (!task && pid != own) {
        pathTruncateRemoveTree(pid_dir);
    } else {
        pathTruncateWriteTask(procdir, prefix, pid, rest, task);
    }
    pathTruncatePruneTasks(procdir, rows, count, own, false);
    free(rows);
}

static void pathTruncateRefreshProc(const char *prefix, const char *request_path) {
    if (request_path && !pathTruncateIsProcRequestPath(request_path)) {
        return;
    }
    if (!pathTruncateMayProvision(prefix)) {
        return;
    }
    bool new_root = strcmp(g_procRefreshRoot, prefix) != 0;
    if (new_root) {
        snprintf(g_procRefreshRoot, sizeof(g_procRefreshRoot), "%s", prefix);
        g_procRefreshLastFullMs = g_procRefreshLastNetMs = g_procRefreshLastDeviceMs = g_procRefreshLastVmMs = 0;
        g_procRefreshLastDevicePruneMs = 0;
    }
    bool request_net = request_path &&
        (pathTruncateProcPrefixMatch(request_path, "/proc/net") ||
         pathTruncateProcPrefixMatch(request_path, "/private/proc/net"));
    bool request_device = request_path &&
        (pathTruncateProcPrefixMatch(request_path, "/proc/device") ||
         pathTruncateProcPrefixMatch(request_path, "/private/proc/device"));
    bool request_vm = request_path &&
        (pathTruncateProcPrefixMatch(request_path, "/proc/vm") ||
         pathTruncateProcPrefixMatch(request_path, "/private/proc/vm"));
    bool request_proc_root = request_path &&
        (strcmp(request_path, "/proc") == 0 ||
         strcmp(request_path, "/proc/") == 0 ||
         strcmp(request_path, "/private/proc") == 0 ||
         strcmp(request_path, "/private/proc/") == 0);
    int request_proc_pid = -1;
    bool request_proc_self = false;
    const char *request_proc_rest = "";
    bool request_proc_pid_path = pathTruncateParseProcPidRequest(request_path,
                                                                 &request_proc_pid,
                                                                 &request_proc_self,
                                                                 &request_proc_rest);

    char procdir[PATH_MAX];
    if (snprintf(procdir, sizeof(procdir), "%s/proc", prefix) <= 0) {
        return;
    }
    pathTruncateEnsureDir(procdir);
    if (new_root) {
        /* What an earlier run of the app has left. */
        pathTruncatePruneTasks(procdir, NULL, 0, 0, true);
    }

    pid_t host_pid = getpid();
    if (host_pid <= 0) {
        host_pid = 1;
    }

    if (request_path && (strcmp(request_path, "/proc/thread-self") == 0 ||
                         strcmp(request_path, "/private/proc/thread-self") == 0)) {
        int pid = pathTruncateOwnProcPid();
        pathTruncateLinkSelf(procdir, pid);
        pathTruncateRefreshTask(procdir, prefix, pid, "");
        return;
    }
    if (request_proc_pid_path) {
        int pid = request_proc_self ? pathTruncateOwnProcPid() : request_proc_pid;
        if (request_proc_self) {
            pathTruncateLinkSelf(procdir, pid);
        }
        pathTruncateRefreshTask(procdir, prefix, pid, request_proc_rest);
        /* These three are links to what all tasks share. */
        if (pathTruncatePathHasName(request_proc_rest, "net")) {
            request_net = true;
        } else if (!pathTruncatePathHasName(request_proc_rest, "mounts") &&
                   !pathTruncatePathHasName(request_proc_rest, "mountinfo")) {
            return;
        }
    }

    if (request_proc_root) {
        pathTruncateListTasks(procdir, prefix, "");
    } else if (request_path && pathTruncateProcPatternOfTasks(request_path)) {
        pathTruncateListTasks(procdir, prefix, request_proc_rest);
    }

    uint64_t now_ms = pathTruncateMonotonicMs();
    uint64_t *bucket = &g_procRefreshLastFullMs;
    uint64_t min_interval_ms = 250;
    if (request_net) {
        bucket = &g_procRefreshLastNetMs;
        min_interval_ms = 200;
    } else if (request_device) {
        bucket = &g_procRefreshLastDeviceMs;
        min_interval_ms = 300;
    } else if (request_vm) {
        bucket = &g_procRefreshLastVmMs;
        min_interval_ms = 200;
    }
    char cpuinfo_sentinel[PATH_MAX];
    bool has_cpuinfo = false;
    if (snprintf(cpuinfo_sentinel, sizeof(cpuinfo_sentinel), "%s/cpuinfo", procdir) > 0) {
        has_cpuinfo = (access(cpuinfo_sentinel, F_OK) == 0);
    }
    bool seed_needed = !g_procBaseSeeded || !has_cpuinfo;

    if (now_ms != 0 && *bucket != 0 && now_ms > *bucket &&
        (now_ms - *bucket) < min_interval_ms && !seed_needed) {
        return;
    }
    if (now_ms != 0) {
        *bucket = now_ms;
    }

    bool refresh_pid_entries = true;
    if (request_net) {
        refresh_pid_entries = false;
    }
    bool refresh_device_entries = refresh_pid_entries;
    if (!request_device) {
        refresh_device_entries = false;
    }

    double uptime_secs = pathTruncateProcUptimeSecs();

    pathTruncateEnsureProcBootIdentity();
    time_t now = time(NULL);
    if (g_procBootTime == 0 || g_procBootTime > now) {
        g_procBootTime = now;
    }

    int ncpu = 1;
    uint64_t freq = 0;
    char machine[128] = {0};
    char model[128] = {0};
#if defined(__APPLE__)
    size_t sz = sizeof(ncpu);
    sysctlbyname("hw.ncpu", &ncpu, &sz, NULL, 0);
    sz = sizeof(freq);
    sysctlbyname("hw.cpufrequency", &freq, &sz, NULL, 0);
    sz = sizeof(machine);
    sysctlbyname("hw.machine", machine, &sz, NULL, 0);
    sz = sizeof(model);
    sysctlbyname("hw.model", model, &sz, NULL, 0);
#endif
    if (ncpu <= 0) {
        ncpu = 1;
    }
    uint64_t mem_total_kb = pathTruncateMemTotalKb();

    char cpuinfo_path[PATH_MAX];
    if (snprintf(cpuinfo_path, sizeof(cpuinfo_path), "%s/cpuinfo", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            for (int i = 0; i < ncpu; ++i) {
                fprintf(f, "processor\t: %d\n", i);
                fprintf(f, "model name\t: PSCAL virtual CPU\n");
                if (freq > 0) {
                    fprintf(f, "cpu MHz\t\t: %.0f\n", (double)freq / 1e6);
                }
                fprintf(f, "Hardware\t: %s %s\n",
                        machine[0] ? machine : "arm64",
                        model[0] ? model : "");
                fprintf(f, "\n");
            }
            pathTruncateTextEnd(&whole, f, cpuinfo_path);
        }
    }

    char meminfo_path[PATH_MAX];
    if (snprintf(meminfo_path, sizeof(meminfo_path), "%s/meminfo", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "MemTotal:       %llu kB\n", (unsigned long long)mem_total_kb);
            fprintf(f, "MemFree:        %llu kB\n", (unsigned long long)(mem_total_kb / 4));
            fprintf(f, "MemAvailable:   %llu kB\n", (unsigned long long)(mem_total_kb / 2));
            fprintf(f, "Buffers:        0 kB\n");
            fprintf(f, "Cached:         0 kB\n");
            fprintf(f, "SwapCached:     0 kB\n");
            fprintf(f, "SwapTotal:      0 kB\n");
            fprintf(f, "SwapFree:       0 kB\n");
            pathTruncateTextEnd(&whole, f, meminfo_path);
        }
    }

    char uptime_path[PATH_MAX];
    if (snprintf(uptime_path, sizeof(uptime_path), "%s/uptime", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "%.2f %.2f\n", uptime_secs, uptime_secs);
            pathTruncateTextEnd(&whole, f, uptime_path);
        }
    }

    char version_path[PATH_MAX];
    if (snprintf(version_path, sizeof(version_path), "%s/version", procdir) > 0) {
        struct utsname un;
        uname(&un);
        char buf[256];
        snprintf(buf, sizeof(buf), "PSCALI %s %s %s\n", un.sysname, un.release, un.version);
        write_text_file(version_path, buf);
    }

    char cmdline_path[PATH_MAX];
    if (snprintf(cmdline_path, sizeof(cmdline_path), "%s/cmdline", procdir) > 0) {
        static const char kCmdline[] = "pscal sandbox";
        pathTruncateWriteBinaryFile(cmdline_path, kCmdline, sizeof(kCmdline));
    }

    char stat_path[PATH_MAX];
    if (snprintf(stat_path, sizeof(stat_path), "%s/stat", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            long hz = sysconf(_SC_CLK_TCK);
            if (hz <= 0) {
                hz = 100;
            }
            unsigned long long total_ticks = (unsigned long long)(uptime_secs * (double)hz);
            unsigned long long user_ticks = total_ticks / 6ull;
            unsigned long long system_ticks = total_ticks / 10ull;
            unsigned long long idle_ticks = total_ticks > (user_ticks + system_ticks)
                ? (total_ticks - user_ticks - system_ticks)
                : total_ticks;
            fprintf(f, "cpu  %llu 0 %llu %llu 0 0 0 0 0 0\n",
                    user_ticks, system_ticks, idle_ticks);
            fprintf(f, "intr 0\n");
            fprintf(f, "ctxt %llu\n", total_ticks / 3ull);
            fprintf(f, "btime %ld\n", (long)g_procBootTime);
            fprintf(f, "processes 1\n");
            fprintf(f, "procs_running 1\n");
            fprintf(f, "procs_blocked 0\n");
            pathTruncateTextEnd(&whole, f, stat_path);
        }
    }

    char loadavg_path[PATH_MAX];
    if (snprintf(loadavg_path, sizeof(loadavg_path), "%s/loadavg", procdir) > 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "0.00 0.00 0.00 1/1 %d\n", pathTruncateOwnProcPid());
        write_text_file(loadavg_path, buf);
    }

    char interrupts_path[PATH_MAX];
    if (snprintf(interrupts_path, sizeof(interrupts_path), "%s/interrupts", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "            ");
            for (int i = 0; i < ncpu; ++i) {
                fprintf(f, "CPU%-8d", i);
            }
            fprintf(f, "\n");
            fprintf(f, "  0:");
            for (int i = 0; i < ncpu; ++i) {
                fprintf(f, " %10u", 0u);
            }
            fprintf(f, "  PSCAL-virt-timer\n");
            fprintf(f, "  1:");
            for (int i = 0; i < ncpu; ++i) {
                fprintf(f, " %10u", 0u);
            }
            fprintf(f, "  PSCAL-virt-io\n");
            pathTruncateTextEnd(&whole, f, interrupts_path);
        }
    }

    char softirqs_path[PATH_MAX];
    if (snprintf(softirqs_path, sizeof(softirqs_path), "%s/softirqs", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            fprintf(f, "                    ");
            for (int i = 0; i < ncpu; ++i) {
                fprintf(f, "CPU%-8d", i);
            }
            fprintf(f, "\n");
            const char *rows[] = { "HI", "TIMER", "NET_TX", "NET_RX", "BLOCK", "IRQ_POLL", "TASKLET", "SCHED", "HRTIMER", "RCU" };
            for (size_t r = 0; r < sizeof(rows) / sizeof(rows[0]); ++r) {
                fprintf(f, "%-10s:", rows[r]);
                for (int i = 0; i < ncpu; ++i) {
                    fprintf(f, " %10u", 0u);
                }
                fprintf(f, "\n");
            }
            pathTruncateTextEnd(&whole, f, softirqs_path);
        }
    }

    char modules_path[PATH_MAX];
    if (snprintf(modules_path, sizeof(modules_path), "%s/modules", procdir) > 0) {
        write_text_file(modules_path, "vproc 16384 0 - Live 0x0000000000000000\n");
    }

    char vmstat_path[PATH_MAX];
    if (snprintf(vmstat_path, sizeof(vmstat_path), "%s/vmstat", procdir) > 0) {
        write_text_file(vmstat_path,
                        "pgpgin 0\npgpgout 0\npswpin 0\npswpout 0\npgfault 0\npgmajfault 0\n");
    }
    char buddyinfo_path[PATH_MAX];
    if (snprintf(buddyinfo_path, sizeof(buddyinfo_path), "%s/buddyinfo", procdir) > 0) {
        pathTruncateWriteProcBuddyinfo(buddyinfo_path, ncpu);
    }
    char zoneinfo_path[PATH_MAX];
    if (snprintf(zoneinfo_path, sizeof(zoneinfo_path), "%s/zoneinfo", procdir) > 0) {
        pathTruncateWriteProcZoneinfo(zoneinfo_path, mem_total_kb);
    }
    char pagetypeinfo_path[PATH_MAX];
    if (snprintf(pagetypeinfo_path, sizeof(pagetypeinfo_path), "%s/pagetypeinfo", procdir) > 0) {
        pathTruncateWriteProcPagetypeinfo(pagetypeinfo_path);
    }
    char slabinfo_path[PATH_MAX];
    if (snprintf(slabinfo_path, sizeof(slabinfo_path), "%s/slabinfo", procdir) > 0) {
        pathTruncateWriteProcSlabinfo(slabinfo_path);
    }

    char diskstats_path[PATH_MAX];
    if (snprintf(diskstats_path, sizeof(diskstats_path), "%s/diskstats", procdir) > 0) {
        write_text_file(diskstats_path, "   1       0 vda 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
    }
    char partitions_path[PATH_MAX];
    if (snprintf(partitions_path, sizeof(partitions_path), "%s/partitions", procdir) > 0) {
        pathTruncateWriteProcPartitions(partitions_path);
    }
    char locks_path[PATH_MAX];
    if (snprintf(locks_path, sizeof(locks_path), "%s/locks", procdir) > 0) {
        pathTruncateWriteProcLocks(locks_path);
    }

    char swaps_path[PATH_MAX];
    if (snprintf(swaps_path, sizeof(swaps_path), "%s/swaps", procdir) > 0) {
        write_text_file(swaps_path, "Filename\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    }

    char filesystems_path[PATH_MAX];
    if (snprintf(filesystems_path, sizeof(filesystems_path), "%s/filesystems", procdir) > 0) {
        write_text_file(filesystems_path, "nodev\tsysfs\nnodev\tproc\nnodev\ttmpfs\n\text4\n");
    }

    char mounts_path[PATH_MAX];
    char mountinfo_path[PATH_MAX];
    /* Each entry is two PATH_MAX buffers: too many for a thread's stack. */
    const size_t table_capacity = PATH_TRUNCATE_MAX_MOUNTS + PATH_TRUNCATE_FIXED_MOUNTS;
    PathTruncateMountEntry *table = calloc(table_capacity, sizeof(*table));
    size_t table_count = table ? pathTruncateMountTableLocked(table, table_capacity) : 0;
    if (table_count > table_capacity) {
        table_count = table_capacity;
    }
    if (snprintf(mounts_path, sizeof(mounts_path), "%s/mounts", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            for (size_t i = 0; i < table_count; ++i) {
                fprintf(f, "%s %s %s %s 0 0\n",
                        table[i].source, table[i].target, table[i].type, table[i].options);
            }
            pathTruncateTextEnd(&whole, f, mounts_path);
        }
    }
    if (snprintf(mountinfo_path, sizeof(mountinfo_path), "%s/mountinfo", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            /* Mount 1 is the root, every other one is mounted on it. */
            for (size_t i = 0; i < table_count; ++i) {
                unsigned long mount_id = (unsigned long)(i + 1);
                fprintf(f,
                        "%lu %lu 0:%lu / %s %s - %s %s %s\n",
                        mount_id,
                        i == 0 ? 0ul : 1ul,
                        mount_id,
                        table[i].target,
                        table[i].options,
                        table[i].type,
                        table[i].source,
                        table[i].options);
            }
            pathTruncateTextEnd(&whole, f, mountinfo_path);
        }
    }
    free(table);

    char sys_kernel_dir[PATH_MAX];
    if (snprintf(sys_kernel_dir, sizeof(sys_kernel_dir), "%s/sys/kernel", procdir) > 0) {
        pathTruncateEnsureDir(sys_kernel_dir);
        char hostbuf[260] = "pscal";
#if defined(PSCAL_TARGET_IOS)
        /* The kernel's name, as gethostname gives it. */
        if (vprocGethostnameShim(hostbuf, sizeof(hostbuf) - 1) == 0) {
            strlcat(hostbuf, "\n", sizeof(hostbuf));
        }
#endif
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/hostname", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, hostbuf);
        }
        struct utsname un;
        uname(&un);
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/osrelease", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, un.release);
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/ostype", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, un.sysname);
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/version", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, un.version);
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/pid_max", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, "4194304\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/threads-max", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, "65535\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/sched_child_runs_first", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, "0\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/panic", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, "0\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/core_pattern", sys_kernel_dir) > 0) {
            write_text_file(pathbuf, "core\n");
        }
        char random_dir[PATH_MAX];
        if (snprintf(random_dir, sizeof(random_dir), "%s/random", sys_kernel_dir) > 0) {
            pathTruncateEnsureDir(random_dir);
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/boot_id", random_dir) > 0) {
                char boot_line[64];
                snprintf(boot_line, sizeof(boot_line), "%s\n", g_procBootId);
                write_text_file(pathbuf, boot_line);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/uuid", random_dir) > 0) {
                char uuid_line[64];
                snprintf(uuid_line, sizeof(uuid_line), "%s\n", g_procBootId);
                write_text_file(pathbuf, uuid_line);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/entropy_avail", random_dir) > 0) {
                write_text_file(pathbuf, "256\n");
            }
        }
    }

    char sys_vm_dir[PATH_MAX];
    if (snprintf(sys_vm_dir, sizeof(sys_vm_dir), "%s/sys/vm", procdir) > 0) {
        pathTruncateEnsureDir(sys_vm_dir);
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/swappiness", sys_vm_dir) > 0) {
            write_text_file(pathbuf, "60\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/overcommit_memory", sys_vm_dir) > 0) {
            write_text_file(pathbuf, "0\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/overcommit_ratio", sys_vm_dir) > 0) {
            write_text_file(pathbuf, "50\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/max_map_count", sys_vm_dir) > 0) {
            write_text_file(pathbuf, "65530\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/dirty_background_ratio", sys_vm_dir) > 0) {
            write_text_file(pathbuf, "10\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/dirty_ratio", sys_vm_dir) > 0) {
            write_text_file(pathbuf, "20\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/min_free_kbytes", sys_vm_dir) > 0) {
            char min_free[64];
            unsigned long long min_kb = mem_total_kb / 200ull;
            if (min_kb < 1024ull) {
                min_kb = 1024ull;
            }
            snprintf(min_free, sizeof(min_free), "%llu\n", min_kb);
            write_text_file(pathbuf, min_free);
        }
    }

    char sys_fs_dir[PATH_MAX];
    if (snprintf(sys_fs_dir, sizeof(sys_fs_dir), "%s/sys/fs", procdir) > 0) {
        pathTruncateEnsureDir(sys_fs_dir);
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/file-max", sys_fs_dir) > 0) {
            write_text_file(pathbuf, "1048576\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/inode-nr", sys_fs_dir) > 0) {
            write_text_file(pathbuf, "16384\t0\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/inode-state", sys_fs_dir) > 0) {
            write_text_file(pathbuf, "16384\t0\t0\t0\t0\t0\t0\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/aio-max-nr", sys_fs_dir) > 0) {
            write_text_file(pathbuf, "65536\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/aio-nr", sys_fs_dir) > 0) {
            write_text_file(pathbuf, "0\n");
        }
    }

    char sys_net_core_dir[PATH_MAX];
    if (snprintf(sys_net_core_dir, sizeof(sys_net_core_dir), "%s/sys/net/core", procdir) > 0) {
        pathTruncateEnsureDir(sys_net_core_dir);
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/somaxconn", sys_net_core_dir) > 0) {
            write_text_file(pathbuf, "4096\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/rmem_default", sys_net_core_dir) > 0) {
            write_text_file(pathbuf, "212992\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/wmem_default", sys_net_core_dir) > 0) {
            write_text_file(pathbuf, "212992\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/rmem_max", sys_net_core_dir) > 0) {
            write_text_file(pathbuf, "212992\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/wmem_max", sys_net_core_dir) > 0) {
            write_text_file(pathbuf, "212992\n");
        }
    }

    char sys_net_ipv4_dir[PATH_MAX];
    if (snprintf(sys_net_ipv4_dir, sizeof(sys_net_ipv4_dir), "%s/sys/net/ipv4", procdir) > 0) {
        pathTruncateEnsureDir(sys_net_ipv4_dir);
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/ip_forward", sys_net_ipv4_dir) > 0) {
            write_text_file(pathbuf, "0\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/tcp_syncookies", sys_net_ipv4_dir) > 0) {
            write_text_file(pathbuf, "1\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/tcp_fin_timeout", sys_net_ipv4_dir) > 0) {
            write_text_file(pathbuf, "60\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/tcp_keepalive_time", sys_net_ipv4_dir) > 0) {
            write_text_file(pathbuf, "7200\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/ip_local_port_range", sys_net_ipv4_dir) > 0) {
            write_text_file(pathbuf, "32768\t60999\n");
        }
    }

    char sys_net_ipv6_all_dir[PATH_MAX];
    if (snprintf(sys_net_ipv6_all_dir, sizeof(sys_net_ipv6_all_dir), "%s/sys/net/ipv6/conf/all", procdir) > 0) {
        pathTruncateEnsureDir(sys_net_ipv6_all_dir);
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/forwarding", sys_net_ipv6_all_dir) > 0) {
            write_text_file(pathbuf, "0\n");
        }
    }

    char dtree_dir[PATH_MAX];
    if (snprintf(dtree_dir, sizeof(dtree_dir), "%s/device-tree", procdir) > 0) {
        pathTruncateEnsureDir(dtree_dir);
        char model_path[PATH_MAX];
        if (snprintf(model_path, sizeof(model_path), "%s/model", dtree_dir) > 0) {
            write_text_file(model_path, model[0] ? model : "pscal");
        }
    }

    char info_path[PATH_MAX];
    if (snprintf(info_path, sizeof(info_path), "%s/pscal_env", procdir) > 0) {
        PathTruncateText whole;
        FILE *f = pathTruncateTextBegin(&whole);
        if (f) {
            const char *pth = getenv("PATH_TRUNCATE");
            const char *home = getenv("HOME");
            fprintf(f, "PATH_TRUNCATE=%s\n", pth ? pth : "");
            fprintf(f, "HOME=%s\n", home ? home : "");
            pathTruncateTextEnd(&whole, f, info_path);
        }
    }

    char net_dir[PATH_MAX];
    if (snprintf(net_dir, sizeof(net_dir), "%s/net", procdir) > 0) {
        pathTruncateEnsureDir(net_dir);
        if (request_net) {
            char pathbuf[PATH_MAX];
            PscalNetSnapshot net_snap;
            pscalNetSnapshotTake(&net_snap);
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/dev", net_dir) > 0) {
                pathTruncateWriteProcNetFromSnapshot(pathbuf, &net_snap, pscalNetWriteProcDev);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/arp", net_dir) > 0) {
                pathTruncateWriteProcNetArp(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/if_inet6", net_dir) > 0) {
                pathTruncateWriteProcNetFromSnapshot(pathbuf, &net_snap, pscalNetWriteProcIfInet6);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/route", net_dir) > 0) {
                pathTruncateWriteProcNetFromSnapshot(pathbuf, &net_snap, pscalNetWriteProcRoute);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/raw", net_dir) > 0) {
                pathTruncateWriteProcNetInet(pathbuf, SOCK_RAW, false);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/raw6", net_dir) > 0) {
                pathTruncateWriteProcNetInet(pathbuf, SOCK_RAW, true);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/tcp", net_dir) > 0) {
                pathTruncateWriteProcNetInet(pathbuf, SOCK_STREAM, false);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/udp", net_dir) > 0) {
                pathTruncateWriteProcNetInet(pathbuf, SOCK_DGRAM, false);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/tcp6", net_dir) > 0) {
                pathTruncateWriteProcNetInet(pathbuf, SOCK_STREAM, true);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/udp6", net_dir) > 0) {
                pathTruncateWriteProcNetInet(pathbuf, SOCK_DGRAM, true);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/unix", net_dir) > 0) {
                pathTruncateWriteProcNetUnix(pathbuf, prefix);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/packet", net_dir) > 0) {
                pathTruncateWriteProcNetPacket(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/sockstat", net_dir) > 0) {
                pathTruncateWriteProcNetSockstat(pathbuf, false);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/sockstat6", net_dir) > 0) {
                pathTruncateWriteProcNetSockstat(pathbuf, true);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/snmp", net_dir) > 0) {
                pathTruncateWriteProcNetSnmp(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/snmp6", net_dir) > 0) {
                pathTruncateWriteProcNetSnmp6(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/netstat", net_dir) > 0) {
                pathTruncateWriteProcNetNetstat(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/protocols", net_dir) > 0) {
                pathTruncateWriteProcNetProtocols(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/wireless", net_dir) > 0) {
                pathTruncateWriteProcNetWireless(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/softnet_stat", net_dir) > 0) {
                pathTruncateWriteProcNetSoftnetStat(pathbuf, ncpu);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/dev_mcast", net_dir) > 0) {
                pathTruncateWriteProcNetDevMcast(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/igmp", net_dir) > 0) {
                pathTruncateWriteProcNetIgmp(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/igmp6", net_dir) > 0) {
                pathTruncateWriteProcNetIgmp6(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/ipv6_route", net_dir) > 0) {
                pathTruncateWriteProcNetFromSnapshot(pathbuf, &net_snap, pscalNetWriteProcIpv6Route);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/rt6_stats", net_dir) > 0) {
                pathTruncateWriteProcNetRt6Stats(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/fib_trie", net_dir) > 0) {
                pathTruncateWriteProcNetFibTrie(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/fib_triestat", net_dir) > 0) {
                pathTruncateWriteProcNetFibTrieStat(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/netlink", net_dir) > 0) {
                pathTruncateWriteProcNetNetlink(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/ptype", net_dir) > 0) {
                pathTruncateWriteProcNetPtype(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/psched", net_dir) > 0) {
                pathTruncateWriteProcNetPsched(pathbuf);
            }
            if (snprintf(pathbuf, sizeof(pathbuf), "%s/xfrm_stat", net_dir) > 0) {
                pathTruncateWriteProcNetXfrmStat(pathbuf);
            }
            pscalNetSnapshotFree(&net_snap);
            char stat_dir[PATH_MAX];
            if (snprintf(stat_dir, sizeof(stat_dir), "%s/stat", net_dir) > 0) {
                pathTruncateEnsureDir(stat_dir);
                if (snprintf(pathbuf, sizeof(pathbuf), "%s/rt_cache", stat_dir) > 0) {
                    pathTruncateWriteProcNetStatTable(
                        pathbuf,
                        "entries in_hit in_slow_tot in_slow_mc in_no_route in_brd in_martian_dst in_martian_src out_hit out_slow_tot out_slow_mc gc_total gc_ignored gc_goal_miss gc_dst_overflow in_hlist_search out_hlist_search",
                        "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0");
                }
                if (snprintf(pathbuf, sizeof(pathbuf), "%s/arp_cache", stat_dir) > 0) {
                    pathTruncateWriteProcNetStatTable(
                        pathbuf,
                        "entries allocs destroys hash_grows lookups hits res_failed rcv_probes_mcast rcv_probes_ucast periodic_gc_runs forced_gc_runs unresolved_discards",
                        "0 0 0 0 0 0 0 0 0 0 0 0");
                }
                if (snprintf(pathbuf, sizeof(pathbuf), "%s/ndisc_cache", stat_dir) > 0) {
                    pathTruncateWriteProcNetStatTable(
                        pathbuf,
                        "entries allocs destroys hash_grows lookups hits res_failed rcv_probes_mcast rcv_probes_ucast periodic_gc_runs forced_gc_runs unresolved_discards",
                        "0 0 0 0 0 0 0 0 0 0 0");
                }
            }
        }
    }

    if (request_vm) {
        pathTruncateWriteProcVm(procdir);
    } else {
        char vm_dir[PATH_MAX];
        if (snprintf(vm_dir, sizeof(vm_dir), "%s/vm", procdir) > 0) {
            pathTruncateEnsureDir(vm_dir);
        }
    }

    char pressure_dir[PATH_MAX];
    if (snprintf(pressure_dir, sizeof(pressure_dir), "%s/pressure", procdir) > 0) {
        pathTruncateEnsureDir(pressure_dir);
        char pathbuf[PATH_MAX];
        const char *psi_line = "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/cpu", pressure_dir) > 0) {
            write_text_file(pathbuf, psi_line);
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/memory", pressure_dir) > 0) {
            write_text_file(pathbuf, psi_line);
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/io", pressure_dir) > 0) {
            write_text_file(pathbuf, psi_line);
        }
    }

    char sysvipc_dir[PATH_MAX];
    if (snprintf(sysvipc_dir, sizeof(sysvipc_dir), "%s/sysvipc", procdir) > 0) {
        pathTruncateEnsureDir(sysvipc_dir);
        char pathbuf[PATH_MAX];
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/msg", sysvipc_dir) > 0) {
            pathTruncateWriteProcSysvipcTable(pathbuf,
                                              "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/sem", sysvipc_dir) > 0) {
            pathTruncateWriteProcSysvipcTable(pathbuf,
                                              "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n");
        }
        if (snprintf(pathbuf, sizeof(pathbuf), "%s/shm", sysvipc_dir) > 0) {
            pathTruncateWriteProcSysvipcTable(pathbuf,
                                              "       key      shmid perms      size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime\n");
        }
    }

    if (refresh_pid_entries) {
        pid_t host_ppid = getppid();
        if (host_ppid < 0) {
            host_ppid = 0;
        }

        char device_dir[PATH_MAX];
        if (snprintf(device_dir, sizeof(device_dir), "%s/device", procdir) > 0) {
            pathTruncateEnsureDir(device_dir);
            if (refresh_device_entries) {
                PathTruncateDeviceProcSnapshot device_snapshots[256];
                size_t device_capacity = sizeof(device_snapshots) / sizeof(device_snapshots[0]);
                size_t device_count = pathTruncateSnapshotDeviceProcesses(device_snapshots, device_capacity);
                bool host_present = false;
                for (size_t i = 0; i < device_count; ++i) {
                    if (device_snapshots[i].pid == (int)host_pid) {
                        host_present = true;
                        break;
                    }
                }
                if (!host_present) {
                    /* A full snapshot holds the newest processes, which can leave out
                     * this one, and /proc/device/self still points here: it takes the
                     * last slot. */
                    PathTruncateDeviceProcSnapshot *entry = device_count < device_capacity
                                                                ? &device_snapshots[device_count++]
                                                                : &device_snapshots[device_capacity - 1];
                    entry->pid = (int)host_pid;
                    entry->ppid = (int)host_ppid;
                    snprintf(entry->name, sizeof(entry->name), "%s", "pscal-host");
                }
                int device_keep_pids[256];
                size_t device_keep_count = 0;
                for (size_t i = 0; i < device_count; ++i) {
                    const PathTruncateDeviceProcSnapshot *snapshot = &device_snapshots[i];
                    if (snapshot->pid <= 0) {
                        continue;
                    }
                    pathTruncateWriteProcDevicePidEntry(device_dir,
                                                        (pid_t)snapshot->pid,
                                                        (pid_t)snapshot->ppid,
                                                        snapshot->name[0] ? snapshot->name : "proc",
                                                        mem_total_kb,
                                                        uptime_secs);
                    if (device_keep_count < (sizeof(device_keep_pids) / sizeof(device_keep_pids[0]))) {
                        device_keep_pids[device_keep_count++] = snapshot->pid;
                    }
                }
                bool allow_device_prune = true;
                uint64_t device_prune_interval_ms = g_procDevicePrunePending ? 250 : 2000;
                if (now_ms != 0 && g_procRefreshLastDevicePruneMs != 0 && now_ms > g_procRefreshLastDevicePruneMs) {
                    allow_device_prune = (now_ms - g_procRefreshLastDevicePruneMs) >= device_prune_interval_ms;
                }
                if (allow_device_prune) {
                    g_procDevicePrunePending =
                        pathTruncatePruneNumericDirectoryChildrenByPidList(device_dir,
                                                                           device_keep_pids,
                                                                           device_keep_count,
                                                                           64);
                    if (now_ms != 0) {
                        g_procRefreshLastDevicePruneMs = now_ms;
                    }
                }
            }
            char device_self_path[PATH_MAX];
            if (snprintf(device_self_path, sizeof(device_self_path), "%s/self", device_dir) > 0) {
                char pid_link[32];
                snprintf(pid_link, sizeof(pid_link), "%d", (int)host_pid);
                pathTruncateEnsureSymlink(device_self_path, pid_link);
            }
        }
    }
    g_procBaseSeeded = true;
}

static void pathTruncateResetCaches(void) {
    g_pathTruncatePrimary[0] = '\0';
    g_pathTruncatePrimaryLen = 0;
    g_pathTruncateAlias[0] = '\0';
    g_pathTruncateAliasLen = 0;
    g_procRefreshLastFullMs = 0;
    g_procRefreshLastNetMs = 0;
    g_procRefreshLastDeviceMs = 0;
    g_procRefreshLastVmMs = 0;
    g_procRefreshLastPruneMs = 0;
    g_procRefreshLastDevicePruneMs = 0;
    g_procBaseSeeded = false;
    g_procPrunePending = false;
    g_procDevicePrunePending = false;
}

static void pathTruncateEnsureDir(const char *path) {
    if (!path || *path == '\0') {
        return;
    }
    char buf[PATH_MAX];
    size_t len = strlen(path);
    if (len + 1 > sizeof(buf)) {
        return;
    }
    memcpy(buf, path, len + 1);
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0777);
            *p = '/';
        }
    }
    mkdir(buf, 0777);
}

#if defined(VPROC_ENABLE_STUBS_FOR_TESTS)
static void (*g_pathTruncateProvisionHook)(const char *prefix) = NULL;

void pathTruncateSetProvisionHookForTests(void (*hook)(const char *prefix)) {
    g_pathTruncateProvisionHook = hook;
}
#endif

/* Everything that makes, replaces or prunes files for a prefix asks here first. Under the root it
 * would make directories, prune /proc and rename links over /usr/bin on the real system. */
static bool pathTruncateMayProvision(const char *prefix) {
    if (!prefix || prefix[0] != '/' || pathTruncatePrefixIsRoot(prefix)) {
        return false;
    }
#if defined(VPROC_ENABLE_STUBS_FOR_TESTS)
    if (g_pathTruncateProvisionHook) {
        g_pathTruncateProvisionHook(prefix);
        return false;
    }
#endif
    return true;
}

static bool pathTruncateNormalizeAbsolute(const char *input, char *out, size_t out_size) {
    if (!input || !out || out_size < 2) {
        errno = EINVAL;
        return false;
    }
    if (input[0] != '/') {
        errno = EINVAL;
        return false;
    }

    size_t anchors[PATH_MAX / 2];
    size_t depth = 0;
    size_t length = 1;
    out[0] = '/';
    out[1] = '\0';

    const char *cursor = input;
    while (*cursor == '/') {
        cursor++;
    }
    while (*cursor != '\0') {
        const char *segment_start = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            cursor++;
        }
        size_t segment_len = (size_t)(cursor - segment_start);
        while (*cursor == '/') {
            cursor++;
        }
        if (segment_len == 0) {
            continue;
        }
        if (segment_len == 1 && segment_start[0] == '.') {
            continue;
        }
        if (segment_len == 2 && segment_start[0] == '.' && segment_start[1] == '.') {
            if (depth > 0) {
                depth--;
                length = anchors[depth];
                out[length] = '\0';
            }
            continue;
        }
        if (depth >= sizeof(anchors) / sizeof(anchors[0])) {
            errno = ENAMETOOLONG;
            return false;
        }
        if (length > 1) {
            if (length + 1 >= out_size) {
                errno = ENAMETOOLONG;
                return false;
            }
            out[length++] = '/';
        }
        size_t segment_start_pos = length;
        if (length + segment_len >= out_size) {
            errno = ENAMETOOLONG;
            return false;
        }
        memcpy(out + length, segment_start, segment_len);
        length += segment_len;
        out[length] = '\0';

        size_t anchor = (segment_start_pos > 1) ? (segment_start_pos - 1) : 1;
        anchors[depth++] = anchor;
    }
    return true;
}

static void pathTruncateStorePrefix(const char *source, size_t length) {
    if (length >= sizeof(g_pathTruncatePrimary)) {
        length = sizeof(g_pathTruncatePrimary) - 1;
    }
    memcpy(g_pathTruncatePrimary, source, length);
    g_pathTruncatePrimary[length] = '\0';
    g_pathTruncatePrimaryLen = length;

    g_pathTruncateAliasLen = 0;
    g_pathTruncateAlias[0] = '\0';
    const char prefix_private[] = "/private";
    size_t private_len = sizeof(prefix_private) - 1;
    if (length > private_len && strncmp(g_pathTruncatePrimary, prefix_private, private_len) == 0) {
        size_t alias_len = length - private_len;
        if (alias_len < sizeof(g_pathTruncateAlias)) {
            memcpy(g_pathTruncateAlias, g_pathTruncatePrimary + private_len, alias_len);
            g_pathTruncateAlias[alias_len] = '\0';
            g_pathTruncateAliasLen = alias_len;
        }
        return;
    }
    const char prefix_var[] = "/var";
    size_t var_len = sizeof(prefix_var) - 1;
    if (length >= var_len &&
        strncmp(g_pathTruncatePrimary, prefix_var, var_len) == 0 &&
        (length == var_len || g_pathTruncatePrimary[var_len] == '/')) {
        size_t alias_len = private_len + length;
        if (alias_len < sizeof(g_pathTruncateAlias)) {
            memcpy(g_pathTruncateAlias, prefix_private, private_len);
            memcpy(g_pathTruncateAlias + private_len, g_pathTruncatePrimary, length);
            g_pathTruncateAlias[alias_len] = '\0';
            g_pathTruncateAliasLen = alias_len;
        }
    }
}

static bool pathTruncateFetchPrefix(const char **out_prefix, size_t *out_length) {
    if (!out_prefix || !out_length) {
        return false;
    }
    const char *disabled = getenv("PSCALI_PATH_TRUNCATE_DISABLED");
    if (disabled && disabled[0] != '\0') {
        return false;
    }
    const char *env = getenv("PATH_TRUNCATE");
    if (!env || env[0] == '\0') {
        env = getenv("PSCALI_CONTAINER_ROOT");
    }
    if (!env || env[0] == '\0') {
        env = getenv("HOME");
    }
    if (!env || env[0] != '/') {
        return false;
    }
    while (*env == ' ' || *env == '\t') {
        env++;
    }
    if (*env == '\0' || env[0] != '/') {
        return false;
    }
    const char *source = env;
    char canonical[PATH_MAX];
    if (!g_pathTruncateResolving) {
        /* The root is asked for on every path a command opens, and realpath walks the file
         * system each time. The last answer is kept for as long as the setting reads the same. */
        static pthread_mutex_t memo_mu = PTHREAD_MUTEX_INITIALIZER;
        static char memo_env[PATH_MAX];
        static char memo_canonical[PATH_MAX];
        bool known = false;
        size_t env_len = strlen(env);
        pthread_mutex_lock(&memo_mu);
        if (memo_canonical[0] != '\0' && strcmp(memo_env, env) == 0) {
            memcpy(canonical, memo_canonical, sizeof(canonical));
            known = true;
        }
        pthread_mutex_unlock(&memo_mu);
        if (known) {
            source = canonical;
        } else {
            g_pathTruncateResolving = 1;
            if (realpath(env, canonical)) {
                source = canonical;
                if (env_len < sizeof(memo_env)) {
                    pthread_mutex_lock(&memo_mu);
                    memcpy(memo_env, env, env_len + 1);
                    memcpy(memo_canonical, canonical, sizeof(memo_canonical));
                    pthread_mutex_unlock(&memo_mu);
                }
            }
            g_pathTruncateResolving = 0;
        }
    }
    size_t length = strlen(source);
    while (length > 1 && source[length - 1] == '/') {
        length--;
    }
    if (length == 0) {
        return false;
    }
    pathTruncateStorePrefix(source, length);
    if (g_pathTruncatePrimaryLen == 1 && g_pathTruncatePrimary[0] == '/') {
        /* A PATH_TRUNCATE of "/" is not useful; fall back to the sandbox home. */
        const char *home = getenv("HOME");
        if (home && home[0] == '/') {
            size_t home_len = strlen(home);
            while (home_len > 1 && home[home_len - 1] == '/') {
                home_len--;
            }
            if (home_len > 0) {
                pathTruncateStorePrefix(home, home_len);
            }
        }
    }
    *out_prefix = g_pathTruncatePrimary;
    *out_length = g_pathTruncatePrimaryLen;
    return true;
}

bool pathTruncatePrefixIsRoot(const char *prefix) {
    if (!prefix || prefix[0] != '/') {
        return false;
    }
    char normalized[PATH_MAX];
    if (pathTruncateNormalizeAbsolute(prefix, normalized, sizeof(normalized)) &&
        strcmp(normalized, "/") == 0) {
        return true;
    }
    /* A symlink can reach it too, and `..` after one reads wrong from the spelling alone. */
    bool is_root = false;
    if (!g_pathTruncateResolving) {
        char canonical[PATH_MAX];
        g_pathTruncateResolving = 1;
        is_root = realpath(prefix, canonical) && strcmp(canonical, "/") == 0;
        g_pathTruncateResolving = 0;
    }
    return is_root;
}

static bool pathTruncateMatchesStoredPrefix(const char *path,
                                            size_t path_len,
                                            const char **matched_prefix,
                                            size_t *matched_len) {
    if (!path || path_len == 0 || g_pathTruncatePrimaryLen == 0) {
        return false;
    }
    if (path_len >= g_pathTruncatePrimaryLen &&
        strncmp(path, g_pathTruncatePrimary, g_pathTruncatePrimaryLen) == 0 &&
        (path[g_pathTruncatePrimaryLen] == '\0' || path[g_pathTruncatePrimaryLen] == '/')) {
        if (matched_prefix) {
            *matched_prefix = g_pathTruncatePrimary;
        }
        if (matched_len) {
            *matched_len = g_pathTruncatePrimaryLen;
        }
        return true;
    }
    if (g_pathTruncateAliasLen > 0 &&
        path_len >= g_pathTruncateAliasLen &&
        strncmp(path, g_pathTruncateAlias, g_pathTruncateAliasLen) == 0 &&
        (path[g_pathTruncateAliasLen] == '\0' || path[g_pathTruncateAliasLen] == '/')) {
        if (matched_prefix) {
            *matched_prefix = g_pathTruncateAlias;
        }
        if (matched_len) {
            *matched_len = g_pathTruncateAliasLen;
        }
        return true;
    }
    return false;
}

bool pathTruncateEnabled(void) {
    pathTruncateLock();
    const char *prefix = NULL;
    size_t length = 0;
    bool enabled = pathTruncateFetchPrefix(&prefix, &length);
    pathTruncateUnlock();
    return enabled;
}

static bool pathTruncateCopyString(const char *input, char *out, size_t out_size) {
    if (!out || out_size == 0) {
        errno = EINVAL;
        return false;
    }
    const char *source = input ? input : "";
    size_t length = strlen(source);
    if (length >= out_size) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(out, source, length + 1);
    return true;
}

/* By the option rather than the flags: fstab and mount(8) each number those themselves. */
static bool pathTruncateMountHasReadOnly(const PathTruncateMountEntry *entry) {
    bool read_only = false;
    for (const char *p = entry->options; *p;) {
        size_t len = strcspn(p, ",");
        if (len == 2 && p[0] == 'r' && (p[1] == 'o' || p[1] == 'w')) {
            read_only = p[1] == 'o'; /* The last one counts. */
        }
        p += len;
        p += *p == ',';
    }
    return read_only;
}

static void pathTruncateCountReadOnlyLocked(void) {
    size_t count = 0;
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        count += pathTruncateMountHasReadOnly(&g_pathTruncateMounts[i]);
    }
    atomic_store(&g_pathTruncateReadOnlyMounts, count);
}

bool pathTruncateMountsReadOnly(void) {
    return atomic_load(&g_pathTruncateReadOnlyMounts) != 0;
}

bool pathTruncateMountIsReadOnly(const char *canonical_host_path) {
    if (!pathTruncateMountsReadOnly() || !canonical_host_path) {
        return false;
    }
    pathTruncateLock();
    size_t best_len = 0;
    bool read_only = false;
    (void)pathTruncateMatchesStoredPrefix(canonical_host_path, strlen(canonical_host_path), NULL, &best_len);
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        const PathTruncateMountEntry *entry = &g_pathTruncateMounts[i];
        size_t len = strlen(entry->source);
        if (len < best_len || !pathTruncatePrefixMatch(canonical_host_path, entry->source, len) ||
            pathTruncateMatchesStoredPrefix(entry->source, len, NULL, NULL)) {
            continue;
        }
        /* Mounted twice, once ro: refused, since which one was used isn't known. */
        read_only = pathTruncateMountHasReadOnly(entry) || (len == best_len && read_only);
        best_len = len;
    }
    pathTruncateUnlock();
    return read_only;
}

bool pathTruncateMountAdd(const char *source_path,
                          const char *target_path,
                          const char *type,
                          const char *options,
                          unsigned long flags) {
#if defined(PSCAL_MAC_APP)
    if (source_path && !pscalMacMayMount(source_path)) {
        errno = EPERM;
        return false;
    }
#endif
    pathTruncateLock();
    char normalized_source[PATH_MAX];
    char normalized_target[PATH_MAX];
    if (!source_path || source_path[0] != '/' ||
        !target_path || target_path[0] != '/') {
        pathTruncateUnlock();
        errno = EINVAL;
        return false;
    }
    if (!pathTruncateNormalizeAbsolute(source_path,
                                       normalized_source,
                                       sizeof(normalized_source)) ||
        !pathTruncateNormalizeAbsolute(target_path,
                                       normalized_target,
                                       sizeof(normalized_target))) {
        pathTruncateUnlock();
        return false;
    }

    const char *entry_type = (type && *type) ? type : "auto";
    const char *entry_options = (options && *options) ? options : "rw";

    size_t slot = g_pathTruncateMountCount;
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        if (strcmp(g_pathTruncateMounts[i].target, normalized_target) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == g_pathTruncateMountCount) {
        if (g_pathTruncateMountCount >= PATH_TRUNCATE_MAX_MOUNTS) {
            pathTruncateUnlock();
            errno = ENOSPC;
            return false;
        }
        g_pathTruncateMountCount++;
    }

    PathTruncateMountEntry *entry = &g_pathTruncateMounts[slot];
    int written = snprintf(entry->source, sizeof(entry->source), "%s", normalized_source);
    if (written < 0 || (size_t)written >= sizeof(entry->source)) {
        pathTruncateUnlock();
        errno = ENAMETOOLONG;
        return false;
    }
    written = snprintf(entry->target, sizeof(entry->target), "%s", normalized_target);
    if (written < 0 || (size_t)written >= sizeof(entry->target)) {
        pathTruncateUnlock();
        errno = ENAMETOOLONG;
        return false;
    }
    written = snprintf(entry->type, sizeof(entry->type), "%s", entry_type);
    if (written < 0 || (size_t)written >= sizeof(entry->type)) {
        pathTruncateUnlock();
        errno = ENAMETOOLONG;
        return false;
    }
    written = snprintf(entry->options, sizeof(entry->options), "%s", entry_options);
    if (written < 0 || (size_t)written >= sizeof(entry->options)) {
        pathTruncateUnlock();
        errno = ENAMETOOLONG;
        return false;
    }
    entry->flags = flags;

    pathTruncateCountReadOnlyLocked();
    pathTruncateMountSortLocked();
    g_procRefreshLastFullMs = 0;

    pathTruncateUnlock();
    return true;
}

bool pathTruncateMountRemove(const char *target_path) {
    pathTruncateLock();
    if (!target_path || target_path[0] != '/') {
        pathTruncateUnlock();
        errno = EINVAL;
        return false;
    }

    char normalized_target[PATH_MAX];
    if (!pathTruncateNormalizeAbsolute(target_path,
                                       normalized_target,
                                       sizeof(normalized_target))) {
        pathTruncateUnlock();
        return false;
    }

    size_t slot = g_pathTruncateMountCount;
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        if (strcmp(g_pathTruncateMounts[i].target, normalized_target) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == g_pathTruncateMountCount) {
        pathTruncateUnlock();
        errno = ENOENT;
        return false;
    }

    if (slot + 1 < g_pathTruncateMountCount) {
        memmove(&g_pathTruncateMounts[slot],
                &g_pathTruncateMounts[slot + 1],
                (g_pathTruncateMountCount - slot - 1) * sizeof(g_pathTruncateMounts[0]));
    }
    g_pathTruncateMountCount--;
    memset(&g_pathTruncateMounts[g_pathTruncateMountCount], 0, sizeof(g_pathTruncateMounts[0]));
    pathTruncateCountReadOnlyLocked();
    g_procRefreshLastFullMs = 0;

    pathTruncateUnlock();
    return true;
}

size_t pathTruncateMountSnapshot(PathTruncateMountEntry *out, size_t out_capacity) {
    pathTruncateLock();
    size_t count = g_pathTruncateMountCount;
    if (out && out_capacity > 0) {
        size_t copy_count = (count < out_capacity) ? count : out_capacity;
        memcpy(out, g_pathTruncateMounts, copy_count * sizeof(g_pathTruncateMounts[0]));
    }
    pathTruncateUnlock();
    return count;
}

/* One row of the app's table. Fails, leaving the row unset, when a field does not fit. */
static bool pathTruncateMountTableRow(PathTruncateMountEntry *row,
                                      const char *source,
                                      const char *target,
                                      const char *type,
                                      const char *options,
                                      unsigned long flags) {
    memset(row, 0, sizeof(*row));
    if (snprintf(row->source, sizeof(row->source), "%s", source) >= (int)sizeof(row->source) ||
        snprintf(row->target, sizeof(row->target), "%s", target) >= (int)sizeof(row->target) ||
        snprintf(row->type, sizeof(row->type), "%s", type) >= (int)sizeof(row->type) ||
        snprintf(row->options, sizeof(row->options), "%s", options) >= (int)sizeof(row->options)) {
        memset(row, 0, sizeof(*row));
        return false;
    }
    row->flags = flags;
    return true;
}

/* The app's filesystems as its processes see them. The container is one ext4
 * root, which is what /proc/filesystems offers; /proc is generated, so it is a
 * proc mount. A virtual mount names its source the way Linux names a bind's:
 * by the filesystem it lives on, so a directory in the container is rootfs and
 * one outside it (a folder the picker gave) is "external", never a host path. */
static size_t pathTruncateMountTableLocked(PathTruncateMountEntry *out, size_t out_capacity) {
    size_t total = PATH_TRUNCATE_FIXED_MOUNTS + g_pathTruncateMountCount;
    if (!out || out_capacity == 0) {
        return total;
    }
    size_t n = 0;
    if (n < out_capacity) {
        pathTruncateMountTableRow(&out[n++], "rootfs", "/", "ext4", "rw,relatime", 0);
    }
    if (n < out_capacity) {
        pathTruncateMountTableRow(&out[n++], "proc", "/proc", "proc",
                                  "rw,nosuid,nodev,noexec,relatime", 0);
    }
    /* g_pathTruncateMounts is longest target first, for lookups; list in mount order instead,
     * shortest first, so a mount on top of another follows it as it would in /proc/mounts. */
    for (size_t k = g_pathTruncateMountCount; k > 0 && n < out_capacity; --k) {
        const PathTruncateMountEntry *entry = &g_pathTruncateMounts[k - 1];
        const char *source_path = entry->source;
        bool inside = pathTruncateMatchesStoredPrefix(source_path, strlen(source_path), NULL, NULL);
        const char *type = entry->type[0] ? entry->type : "auto";
        if (strcmp(type, "bind") == 0 || strcmp(type, "auto") == 0) {
            type = inside ? "ext4" : "fuse";
        }
        const char *options = entry->options[0] ? entry->options : "rw";
        if (pathTruncateMountTableRow(&out[n], inside ? "rootfs" : "external", entry->target,
                                      type, options, entry->flags)) {
            n++;
        }
    }
    return total;
}

size_t pathTruncateMountTable(PathTruncateMountEntry *out, size_t out_capacity) {
    pathTruncateLock();
    size_t total = pathTruncateMountTableLocked(out, out_capacity);
    pathTruncateUnlock();
    return total;
}

bool pathTruncateMountForHostPath(const char *host_path, PathTruncateMountEntry *out) {
    if (!host_path || !out) {
        errno = EINVAL;
        return false;
    }
    char virtual_path[PATH_MAX];
    if (!pathTruncateStrip(host_path, virtual_path, sizeof(virtual_path))) {
        return false;
    }
    pathTruncateLock();
    const size_t capacity = PATH_TRUNCATE_MAX_MOUNTS + PATH_TRUNCATE_FIXED_MOUNTS;
    PathTruncateMountEntry *table = calloc(capacity, sizeof(*table));
    if (!table) {
        pathTruncateUnlock();
        errno = ENOMEM;
        return false;
    }
    size_t count = pathTruncateMountTableLocked(table, capacity);
    pathTruncateUnlock();
    if (count > capacity) {
        count = capacity;
    }
    /* A path outside the container and every mount still lies on /, as everything does. */
    size_t best = 0;
    size_t best_len = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t len = strlen(table[i].target);
        bool holds = (len == 1 && table[i].target[0] == '/') ||
                     pathTruncatePrefixMatch(virtual_path, table[i].target, len);
        if (holds && len >= best_len) {
            best = i;
            best_len = len;
        }
    }
    *out = table[best];
    free(table);
    return true;
}

void pathTruncateMountClearAll(void) {
    pathTruncateLock();
    g_pathTruncateMountCount = 0;
    memset(g_pathTruncateMounts, 0, sizeof(g_pathTruncateMounts));
    pathTruncateCountReadOnlyLocked();
    g_procRefreshLastFullMs = 0;
    pathTruncateUnlock();
}

bool pathTruncateStrip(const char *absolute_path, char *out, size_t out_size) {
    pathTruncateLock();
    if (!out || out_size == 0) {
        pathTruncateUnlock();
        errno = EINVAL;
        return false;
    }
    if (!absolute_path) {
        bool res = pathTruncateCopyString("", out, out_size);
        pathTruncateUnlock();
        return res;
    }
    const char *source_path = absolute_path;
    char normalized[PATH_MAX];
    if (absolute_path[0] == '/' &&
        pathTruncateNormalizeAbsolute(absolute_path, normalized, sizeof(normalized))) {
        source_path = normalized;
    }

    if (pathTruncateStripMountedPathLocked(source_path, out, out_size)) {
        pathTruncateUnlock();
        return true;
    }

    const char *prefix = NULL;
    size_t prefix_len = 0;
    if (!pathTruncateFetchPrefix(&prefix, &prefix_len)) {
        bool res = pathTruncateCopyString(source_path, out, out_size);
        pathTruncateUnlock();
        return res;
    }

    size_t source_len = strlen(source_path);
    const char *matched_prefix = NULL;
    size_t matched_len = 0;
    if (!pathTruncateMatchesStoredPrefix(source_path, source_len, &matched_prefix, &matched_len)) {
        bool res = pathTruncateCopyString(source_path, out, out_size);
        pathTruncateUnlock();
        return res;
    }

    const char *remainder = source_path + matched_len;
    while (*remainder == '/') {
        remainder++;
    }
    if (*remainder == '\0') {
        bool res = pathTruncateCopyString("/", out, out_size);
        pathTruncateUnlock();
        return res;
    }
    int written = snprintf(out, out_size, "/%s", remainder);
    if (written < 0 || (size_t)written >= out_size) {
        errno = ENAMETOOLONG;
        pathTruncateUnlock();
        return false;
    }
    pathTruncateUnlock();
    return true;
}

void pathTruncateApplyEnvironment(const char *prefix) {
    pathTruncateLock();
    if (pathTruncatePrefixIsRoot(prefix)) {
        /* Not useful as a prefix, as pathTruncateFetchPrefix says: the home stands in. */
        const char *home = getenv("HOME");
        prefix = (home && home[0] == '/' && !pathTruncatePrefixIsRoot(home)) ? home : NULL;
    }
    if (prefix && prefix[0] == '/') {
        setenv("PATH_TRUNCATE", prefix, 1);
        if (pathTruncateMayProvision(prefix)) {
            /* Seed common root directories so path virtualization has writable parents. */
            char tmpbuf[PATH_MAX];
            int written = snprintf(tmpbuf, sizeof(tmpbuf), "%s/tmp", prefix);
            if (written > 0 && (size_t)written < sizeof(tmpbuf)) {
                pathTruncateEnsureDir(tmpbuf);
            }
            written = snprintf(tmpbuf, sizeof(tmpbuf), "%s/var/tmp", prefix);
            if (written > 0 && (size_t)written < sizeof(tmpbuf)) {
                pathTruncateEnsureDir(tmpbuf);
            }
            written = snprintf(tmpbuf, sizeof(tmpbuf), "%s/var/log", prefix);
            if (written > 0 && (size_t)written < sizeof(tmpbuf)) {
                pathTruncateEnsureDir(tmpbuf);
            }
            written = snprintf(tmpbuf, sizeof(tmpbuf), "%s/var/local", prefix);
            if (written > 0 && (size_t)written < sizeof(tmpbuf)) {
                pathTruncateEnsureDir(tmpbuf);
            }
            /* Seed emulated /dev with symlinks to system devices. */
            pathTruncateProvisionDev(prefix);
            /* Seed a minimal /proc tree with cpuinfo. */
            pathTruncateProvisionProc(prefix);
            /* Seed a virtual /usr/bin catalog for frontends and smallclue applets. */
            pathTruncateProvisionUsrBin(prefix);
        }
    } else {
        unsetenv("PATH_TRUNCATE");
    }
    pathTruncateResetCaches();
    pathTruncateUnlock();
}

void pathTruncateProvisionDev(const char *prefix) {
    if (!pathTruncateMayProvision(prefix)) {
        return;
    }
    char devdir[PATH_MAX];
    int written = snprintf(devdir, sizeof(devdir), "%s/dev", prefix);
    if (written <= 0 || (size_t)written >= sizeof(devdir)) {
        return;
    }
    pathTruncateEnsureDir(devdir);
    const struct {
        const char *name;
        const char *target;
    } links[] = {
        { "null", "/dev/null" },
        { "zero", "/dev/zero" },
        { "random", "/dev/random" },
        { "urandom", "/dev/urandom" },
        { "ptmx", "/dev/null" },
        /* As on Linux. An open goes to the descriptor by name (vprocPathNamedFd), so these
         * are what readlink and a directory listing see. */
        { "fd", "/proc/self/fd" },
        { "stdin", "/proc/self/fd/0" },
        { "stdout", "/proc/self/fd/1" },
        { "stderr", "/proc/self/fd/2" }
    };
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); ++i) {
        char link_path[PATH_MAX];
        if (snprintf(link_path, sizeof(link_path), "%s/%s", devdir, links[i].name) >= (int)sizeof(link_path)) {
            continue;
        }
        struct stat st;
        if (lstat(link_path, &st) == 0) {
            continue; // already exists
        }
        symlink(links[i].target, link_path);
    }

    char ptsdir[PATH_MAX];
    if (snprintf(ptsdir, sizeof(ptsdir), "%s/pts", devdir) > 0 &&
        (size_t)strlen(ptsdir) < sizeof(ptsdir)) {
        pathTruncateEnsureDir(ptsdir);
    }
}

void pathTruncateProvisionProc(const char *prefix) {
    pathTruncateRefreshProc(prefix, "/proc");
}

static const char *pathTruncateSkipLeadingSlashes(const char *input) {
    const char *cursor = input;
    while (*cursor == '/') {
        cursor++;
    }
    return cursor;
}

static int pathTruncateMountCompareByTargetLength(const void *lhs, const void *rhs) {
    const PathTruncateMountEntry *a = (const PathTruncateMountEntry *)lhs;
    const PathTruncateMountEntry *b = (const PathTruncateMountEntry *)rhs;
    size_t a_len = strlen(a->target);
    size_t b_len = strlen(b->target);
    if (a_len == b_len) {
        return strcmp(a->target, b->target);
    }
    return (a_len < b_len) ? 1 : -1;
}

static void pathTruncateMountSortLocked(void) {
    if (g_pathTruncateMountCount <= 1) {
        return;
    }
    qsort(g_pathTruncateMounts,
          g_pathTruncateMountCount,
          sizeof(g_pathTruncateMounts[0]),
          pathTruncateMountCompareByTargetLength);
}

static bool pathTruncateResolveMountedPathLocked(const char *virtual_path,
                                                 char *out,
                                                 size_t out_size) {
    if (!virtual_path || !out || out_size == 0) {
        return false;
    }
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        const PathTruncateMountEntry *entry = &g_pathTruncateMounts[i];
        size_t target_len = strlen(entry->target);
        if (!pathTruncatePrefixMatch(virtual_path, entry->target, target_len)) {
            continue;
        }
        const char *suffix = virtual_path + target_len;
        if (entry->source[0] == '/' && entry->source[1] == '\0') {
            if (*suffix == '\0') {
                if (snprintf(out, out_size, "/") >= (int)out_size) {
                    errno = ENAMETOOLONG;
                    return false;
                }
                return true;
            }
            if (snprintf(out, out_size, "%s", suffix) >= (int)out_size) {
                errno = ENAMETOOLONG;
                return false;
            }
            return true;
        }
        if (*suffix == '\0') {
            if (snprintf(out, out_size, "%s", entry->source) >= (int)out_size) {
                errno = ENAMETOOLONG;
                return false;
            }
            return true;
        }
        int written = snprintf(out, out_size, "%s%s", entry->source, suffix);
        if (written < 0 || (size_t)written >= out_size) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    return false;
}

/* True for the host's path of something in a mounted folder from outside the container. A command
 * expands a path and opens the result, which is expanded again: that leaves a path in the
 * container as it is, and has to leave this one. Unless the tree has that place itself, which a
 * program that names it means. */
static bool pathTruncateIsMountedHostPathLocked(const char *path, const char *prefix) {
    bool mounted = false;
    for (size_t i = 0; i < g_pathTruncateMountCount && !mounted; ++i) {
        const char *source = g_pathTruncateMounts[i].source;
        size_t len = strlen(source);
        mounted = pathTruncatePrefixMatch(path, source, len) &&
                  !pathTruncateMatchesStoredPrefix(source, len, NULL, NULL);
    }
    if (!mounted || pathTruncateMatchesStoredPrefix(path, strlen(path), NULL, NULL)) {
        return mounted;
    }
    char here[PATH_MAX];
    int written = snprintf(here, sizeof(here), "%s%s", prefix, path);
    if (written < 0 || (size_t)written >= sizeof(here)) {
        return true;
    }
    struct stat st;
    if (lstat(here, &st) == 0) {
        return false;
    }
    char *slash = strrchr(here, '/');
    *slash = '\0';
    return strlen(here) <= strlen(prefix) || lstat(here, &st) != 0;
}

static bool pathTruncateStripMountedPathLocked(const char *host_path,
                                               char *out,
                                               size_t out_size) {
    if (!host_path || !out || out_size == 0) {
        return false;
    }
    size_t best_index = SIZE_MAX;
    size_t best_len = 0;
    /* A mounted folder can hold the container itself: what's in that keeps its own name. */
    (void)pathTruncateMatchesStoredPrefix(host_path, strlen(host_path), NULL, &best_len);
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        const PathTruncateMountEntry *entry = &g_pathTruncateMounts[i];
        size_t source_len = strlen(entry->source);
        if (!pathTruncatePrefixMatch(host_path, entry->source, source_len)) {
            continue;
        }
        if (source_len > best_len) {
            best_len = source_len;
            best_index = i;
        }
    }
    if (best_index == SIZE_MAX) {
        return false;
    }

    const PathTruncateMountEntry *entry = &g_pathTruncateMounts[best_index];
    size_t target_len = strlen(entry->target);
    const char *suffix = host_path + best_len;
    if (entry->target[0] == '/' && entry->target[1] == '\0') {
        if (*suffix == '\0') {
            if (snprintf(out, out_size, "/") >= (int)out_size) {
                errno = ENAMETOOLONG;
                return false;
            }
            return true;
        }
        if (snprintf(out, out_size, "%s", suffix) >= (int)out_size) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    if (*suffix == '\0') {
        if (snprintf(out, out_size, "%s", entry->target) >= (int)out_size) {
            errno = ENAMETOOLONG;
            return false;
        }
        return true;
    }
    if (target_len + strlen(suffix) + 1 > out_size) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(out, entry->target, target_len);
    strcpy(out + target_len, suffix);
    return true;
}

static bool pathTruncatePrefixMatch(const char *path, const char *prefix, size_t prefix_len) {
    if (!path || !prefix || prefix_len == 0) {
        return false;
    }
    return strncmp(path, prefix, prefix_len) == 0 &&
           (path[prefix_len] == '\0' || path[prefix_len] == '/');
}

static bool pathTruncateMatchesEnvRoot(const char *path, const char *env_name) {
    const char *root = getenv(env_name);
    if (!root || root[0] != '/') {
        return false;
    }
    size_t len = strlen(root);
    while (len > 1 && root[len - 1] == '/') {
        len--;
    }
    if (len == 0) {
        return false;
    }
    if (pathTruncatePrefixMatch(path, root, len)) {
        return true;
    }
    const char *private_prefix = "/private";
    size_t private_len = strlen(private_prefix);
    if (len > private_len && strncmp(root, private_prefix, private_len) == 0) {
        if (pathTruncatePrefixMatch(path, root + private_len, len - private_len)) {
            return true;
        }
    } else if (strncmp(path, private_prefix, private_len) == 0) {
        if (pathTruncatePrefixMatch(path + private_len, root, len)) {
            return true;
        }
    }
    return false;
}

static bool pathTruncateIsSystemPath(const char *path) {
    if (!path || path[0] != '/') {
        return false;
    }
    if (pathTruncatePathIsUsrBinTree(path)) {
        return false;
    }
    const char *prefixes[] = PATH_TRUNCATE_SYSTEM_PREFIXES;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        const char *prefix = prefixes[i];
        size_t len = strlen(prefix);
        if (strncmp(path, prefix, len) != 0) {
            continue;
        }
        if (path[len] == '\0' || path[len] == '/') {
            return true;
        }
    }
    const char *env_roots[] = {
        "PSCALI_INSTALL_ROOT",
        "PSCAL_INSTALL_ROOT",
        "PSCAL_INSTALL_ROOT_RESOLVED",
        "PASCAL_LIB_DIR",
        "CLIKE_LIB_DIR",
        "REA_LIB_DIR",
        "PSCALI_ETC_ROOT",
        "PSCALI_DOCS_ROOT",
        "PSCAL_EXAMPLES_ROOT",
        "PSCALI_SYSFILES_ROOT"
    };
    for (size_t i = 0; i < sizeof(env_roots) / sizeof(env_roots[0]); ++i) {
        if (pathTruncateMatchesEnvRoot(path, env_roots[i])) {
            return true;
        }
    }
    return false;
}

const char *pathTruncateLinkTarget(const char *target, const char *host_link, char *buf, size_t buf_size) {
    if (!target || target[0] == '\0' || !host_link || !pathTruncateEnabled()) {
        return target;
    }
    if (pathTruncateIsProcRequestPath(target)) {
        /* `/proc/self` is whoever follows the link, not the one that makes it. */
        const char *prefix = NULL;
        size_t length = 0;
        pathTruncateLock();
        const bool fits = pathTruncateFetchPrefix(&prefix, &length) &&
                          !pathTruncatePrefixMatch(target, prefix, length) &&
                          (size_t)snprintf(buf, buf_size, "%s%s", prefix, target) < buf_size;
        pathTruncateUnlock();
        return fits ? buf : target;
    }
    if (target[0] == '/') {
        return pathTruncateExpand(target, buf, buf_size) ? buf : target;
    }
    char link[PATH_MAX];
    char absolute[PATH_MAX];
    if (host_link[0] != '/' || !pathTruncateStrip(host_link, link, sizeof(link))) {
        return target;
    }
    /* In a mounted folder the kernel climbs from the real one, so its top is where the mount is. */
    size_t top = 0;
    pathTruncateLock();
    for (size_t i = 0; i < g_pathTruncateMountCount; ++i) {
        size_t len = strlen(g_pathTruncateMounts[i].target);
        if (len > top && len > 1 && pathTruncatePrefixMatch(link, g_pathTruncateMounts[i].target, len)) {
            top = len;
        }
    }
    pathTruncateUnlock();
    int depth = -1; /* The link's own name is not a directory to climb. */
    for (const char *p = link + top; *p; ++p) {
        depth += (p[0] == '/' && p[1] != '\0' && p[1] != '/');
    }
    bool climbs_out = false;
    for (const char *p = target; *p;) {
        size_t len = strcspn(p, "/");
        if (len == 2 && p[0] == '.' && p[1] == '.') {
            climbs_out = climbs_out || --depth < 0;
        } else if (len > 0 && !(len == 1 && p[0] == '.')) {
            depth++;
        }
        p += len;
        p += strspn(p, "/");
    }
    if (!climbs_out) {
        return target;
    }
    char *slash = strrchr(link, '/');
    int written = snprintf(absolute, sizeof(absolute), "%.*s/%s", (int)(slash - link), link, target);
    if (written < 0 || (size_t)written >= sizeof(absolute)) {
        return target;
    }
    return pathTruncateExpand(absolute, buf, buf_size) ? buf : target;
}

/* The app's own number in the path of its folder: 36 characters between two slashes, as
 * /var/mobile/Containers/Data/Application/0F2C.../Documents. NULL when there is none. */
static const char *pathTruncateContainerId(const char *path) {
    for (const char *p = path; (p = strchr(p, '/')) != NULL;) {
        p++;
        size_t length = strcspn(p, "/");
        if (length == 36 && strspn(p, "0123456789abcdefABCDEF-") >= length && p[8] == '-' && p[13] == '-') {
            return p;
        }
    }
    return NULL;
}

/* Where a link of the app's tree should lead by now: into the tree at `prefix`, when it was stored for
 * the place that tree had before. */
static const char *pathTruncateLinkTargetNow(const char *prefix, const char *stored, const char *link, char *buf, size_t size) {
    static const char kPrivate[] = "/private";
    const char *here = strncmp(prefix, kPrivate, sizeof(kPrivate) - 1) == 0 ? prefix + sizeof(kPrivate) - 1 : prefix;
    const char *there = strncmp(stored, kPrivate, sizeof(kPrivate) - 1) == 0 ? stored + sizeof(kPrivate) - 1 : stored;
    const char *id = pathTruncateContainerId(here);
    if (id && strncmp(here, there, (size_t)(id - here)) == 0 && pathTruncateContainerId(there) == there + (id - here)) {
        const char *rest = there + (id - here) + 36;
        const char *inside = id + 36; /* "/Documents" */
        size_t inside_length = strlen(inside);
        if (strncmp(rest, inside, inside_length) == 0 && (rest[inside_length] == '\0' || rest[inside_length] == '/')) {
            return (size_t)snprintf(buf, size, "%s%s", prefix, rest + inside_length) < size ? buf : stored;
        }
    }
    return pathTruncateLinkTarget(stored, link, buf, size);
}

#ifndef FTS_NOSTAT_TYPE
#define FTS_NOSTAT_TYPE 0
#endif

size_t pathTruncateRenewLinks(void) {
    char prefix[PATH_MAX];
    const char *found = NULL;
    size_t length = 0;
    pathTruncateLock();
    const bool known = pathTruncateFetchPrefix(&found, &length) && length < sizeof(prefix);
    if (known) {
        memcpy(prefix, found, length + 1);
    }
    pathTruncateUnlock();
    if (!known || pathTruncatePrefixIsRoot(prefix)) {
        return 0;
    }
    char *roots[] = { prefix, NULL };
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR | FTS_NOSTAT_TYPE | FTS_XDEV, NULL);
    if (!tree) {
        return 0;
    }
    size_t renewed = 0;
    for (FTSENT *entry; (entry = fts_read(tree)) != NULL;) {
        if (entry->fts_info == FTS_D && entry->fts_level == 1 &&
            (strcmp(entry->fts_name, "proc") == 0 || strcmp(entry->fts_name, "dev") == 0)) {
            fts_set(tree, entry, FTS_SKIP); /* Made anew by whatever asks for them. */
            continue;
        }
        if (entry->fts_info != FTS_SL && entry->fts_info != FTS_SLNONE) {
            continue;
        }
        char stored[PATH_MAX];
        ssize_t n = readlink(entry->fts_path, stored, sizeof(stored) - 1);
        if (n <= 0 || stored[0] != '/') {
            continue;
        }
        stored[n] = '\0';
        if (strncmp(entry->fts_path + length, "/usr/bin/", 9) == 0 && strncmp(stored, "/bin/", 5) == 0) {
            continue; /* The commands' own (pathTruncateProvisionUsrBin). */
        }
        char buf[PATH_MAX];
        const char *now = pathTruncateLinkTargetNow(prefix, stored, entry->fts_path, buf, sizeof(buf));
        char beside[PATH_MAX];
        if (strcmp(now, stored) == 0 ||
            (size_t)snprintf(beside, sizeof(beside), "%s.%d~", entry->fts_path, (int)getpid()) >= sizeof(beside)) {
            continue;
        }
        if (symlink(now, beside) == 0) {
            if (rename(beside, entry->fts_path) == 0) {
                renewed++;
            } else {
                (void)unlink(beside);
            }
        }
    }
    fts_close(tree);
    return renewed;
}

bool pathTruncateExpand(const char *input_path, char *out, size_t out_size) {
    pathTruncateLock();
    if (!out || out_size == 0) {
        pathTruncateUnlock();
        errno = EINVAL;
        return false;
    }
    if (!input_path) {
        bool res = pathTruncateCopyString("", out, out_size);
        pathTruncateUnlock();
        return res;
    }
    const char *prefix = NULL;
    size_t prefix_len = 0;
    if (!pathTruncateFetchPrefix(&prefix, &prefix_len) || input_path[0] != '/') {
        bool res = pathTruncateCopyString(input_path, out, out_size);
        pathTruncateUnlock();
        return res;
    }
#if defined(PSCAL_MAC_APP)
    /* Before any path passes as it is: /usr/../Users would leave the tree. */
    char mac_normalized[PATH_MAX];
    if (!pathTruncateNormalizeAbsolute(input_path, mac_normalized, sizeof(mac_normalized))) {
        pathTruncateUnlock();
        errno = ENAMETOOLONG;
        return false;
    }
    input_path = mac_normalized;
#endif
    if ((strncmp(input_path, "/etc", 4) == 0 &&
         (input_path[4] == '\0' || input_path[4] == '/')) ||
        (strncmp(input_path, "/private/etc", 12) == 0 &&
         (input_path[12] == '\0' || input_path[12] == '/'))) {
        const char *etc_root = getenv("PSCALI_ETC_ROOT");
        if (!etc_root || etc_root[0] != '/') {
            bool res = pathTruncateCopyString(input_path, out, out_size);
            pathTruncateUnlock();
            return res;
        }
    }
    if (pathTruncateIsSystemPath(input_path)) {
        bool res = pathTruncateCopyString(input_path, out, out_size);
        pathTruncateUnlock();
        return res;
    }
    /* Device nodes: leave untouched so they resolve to the real device. */
    if (strcmp(input_path, "/dev/null") == 0 ||
        strcmp(input_path, "/dev/zero") == 0 ||
        strcmp(input_path, "/dev/random") == 0 ||
        strcmp(input_path, "/dev/urandom") == 0) {
        bool res = pathTruncateCopyString(input_path, out, out_size);
        pathTruncateUnlock();
        return res;
    }

    const char *source_path = input_path;
    char normalized[PATH_MAX];
    if (input_path[0] == '/' &&
        pathTruncateNormalizeAbsolute(input_path, normalized, sizeof(normalized))) {
        source_path = normalized;
    }
    /* /dev/fd is /proc/self/fd, as on Linux. */
    char proc_fd[PATH_MAX];
    if (strncmp(source_path, "/dev/fd", 7) == 0 && (source_path[7] == '\0' || source_path[7] == '/')) {
        snprintf(proc_fd, sizeof(proc_fd), "/proc/self/fd%s", source_path + 7);
        source_path = proc_fd;
    }
    char own_proc[PATH_MAX];
    if (pathTruncateIsProcRequestPath(source_path)) {
        source_path = pathTruncateOwnProcPath(source_path, own_proc, sizeof(own_proc));
        pathTruncateRefreshProc(prefix, source_path);
    }

    /* Map /etc and /private/etc to the sandbox etc root when provided. This
     * keeps dictionary and passwd/group lookups inside the app container even
     * when PATH_TRUNCATE would otherwise prepend the container root directly. */
    const char *etc_root = getenv("PSCALI_ETC_ROOT");
    if (etc_root && etc_root[0] == '/') {
        const char *etc_suffix = NULL;
        if (strncmp(source_path, "/etc", 4) == 0 &&
            (source_path[4] == '/' || source_path[4] == '\0')) {
            etc_suffix = source_path + 4; /* keep leading slash after /etc */
        } else if (strncmp(source_path, "/private/etc", 12) == 0 &&
                   (source_path[12] == '/' || source_path[12] == '\0')) {
            etc_suffix = source_path + 12;
        }
        if (etc_suffix) {
            size_t root_len = strlen(etc_root);
            size_t suffix_len = strlen(etc_suffix);
            if (root_len + suffix_len + 1 <= out_size) {
                memcpy(out, etc_root, root_len);
                memcpy(out + root_len, etc_suffix, suffix_len);
                out[root_len + suffix_len] = '\0';
                pathTruncateUnlock();
                return true;
            }
            errno = ENAMETOOLONG;
            pathTruncateUnlock();
            return false;
        }
    }

    if (pathTruncateResolveMountedPathLocked(source_path, out, out_size)) {
        pathTruncateUnlock();
        return true;
    }
    if (pathTruncateIsMountedHostPathLocked(source_path, prefix)) {
        bool res = pathTruncateCopyString(source_path, out, out_size);
        pathTruncateUnlock();
        return res;
    }

    size_t source_len = strlen(source_path);
    const char *matched_prefix = NULL;
    size_t matched_len = 0;
    if (pathTruncateMatchesStoredPrefix(source_path, source_len, &matched_prefix, &matched_len)) {
        if (matched_prefix == g_pathTruncatePrimary) {
            bool res = pathTruncateCopyString(source_path, out, out_size);
            pathTruncateUnlock();
            return res;
        }
        size_t suffix_len = source_len - matched_len;
        if (g_pathTruncatePrimaryLen + suffix_len + 1 > out_size) {
            errno = ENAMETOOLONG;
            pathTruncateUnlock();
            return false;
        }
        memcpy(out, g_pathTruncatePrimary, g_pathTruncatePrimaryLen);
        memcpy(out + g_pathTruncatePrimaryLen, source_path + matched_len, suffix_len);
        out[g_pathTruncatePrimaryLen + suffix_len] = '\0';
        pathTruncateUnlock();
        return true;
    }

    const char *trimmed = pathTruncateSkipLeadingSlashes(source_path);
    if (*trimmed == '\0') {
        if (g_pathTruncatePrimaryLen >= out_size) {
            errno = ENAMETOOLONG;
            pathTruncateUnlock();
            return false;
        }
        memcpy(out, g_pathTruncatePrimary, g_pathTruncatePrimaryLen);
        out[g_pathTruncatePrimaryLen] = '\0';
        pathTruncateUnlock();
        return true;
    }
    int written = snprintf(out, out_size, "%.*s/%s", (int)g_pathTruncatePrimaryLen, g_pathTruncatePrimary, trimmed);
    if (written < 0 || (size_t)written >= out_size) {
        errno = ENAMETOOLONG;
        pathTruncateUnlock();
        return false;
    }
    pathTruncateUnlock();
    return true;
}
