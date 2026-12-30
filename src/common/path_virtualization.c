#define PATH_VIRTUALIZATION_NO_MACROS 1
#include "common/path_virtualization.h"
#undef PATH_VIRTUALIZATION_NO_MACROS

#if defined(PSCAL_TARGET_IOS)
extern void pscalRuntimeDebugLog(const char *message);
#define LOG_EXPANSION(op, original, resolved)                       \
    do {                                                            \
        if (&pscalRuntimeDebugLog != NULL) {                        \
            char logbuf[PATH_MAX * 2];                              \
            snprintf(logbuf, sizeof(logbuf),                        \
                     "[pathvirt] %s original=%s resolved=%s",       \
                     op,                                            \
                     (original) ? (original) : "(null)",            \
                     (resolved) ? (resolved) : "(null)");           \
            pscalRuntimeDebugLog(logbuf);                           \
        }                                                           \
    } while (0)
#else
#define LOG_EXPANSION(op, original, resolved) ((void)0)
#endif

#if defined(PSCAL_TARGET_IOS)
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include "common/path_truncate.h"
#include "runtime/vproc/vproc.h"
#include "runtime/vproc/tty/pscal_fd.h"

#if defined(PSCAL_TARGET_IOS)
__attribute__((weak)) int pscalHostOpenRaw(const char *path, int flags, mode_t mode);
#endif

#if defined(PSCAL_TARGET_IOS)
static bool pathVirtualizationExplicit(void) {
    const char *env = getenv("PATH_TRUNCATE");
    if (env && env[0] != '\0') {
        return true;
    }
    env = getenv("PSCALI_CONTAINER_ROOT");
    return env && env[0] == '/';
}
#endif

static bool pathVirtualizationActive(void) {
    if (!pathTruncateEnabled()) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    VProc *vp = vprocCurrent();
    if (vp != NULL) return true;
    /* Only honor explicit truncation outside vproc to avoid HOME fallback surprises. */
    return pathVirtualizationExplicit();
#endif
    return true;
}

#if defined(PSCAL_TARGET_IOS)
static bool pathVirtualizedIsVprocDevicePath(const char *path) {
    if (!path || path[0] != '/') {
        return false;
    }
    /* Allow container-prefixed device paths anywhere in the string. */
    if (strstr(path, "/dev/location") != NULL || strstr(path, "/dev/gps") != NULL) {
        return true;
    }
    const char *candidate = path;
    if (strncmp(path, "/private", 8) == 0) {
        candidate = path + 8;
    }
    if (strncmp(candidate, "/dev/", 5) != 0) {
        return false;
    }
    if (strcmp(candidate, "/dev/tty") == 0 ||
        strcmp(candidate, "/dev/console") == 0 ||
        strcmp(candidate, "/dev/ptmx") == 0 ||
        strcmp(candidate, "/dev/location") == 0 ||
        strcmp(candidate, "/dev/gps") == 0) {
        return true;
    }
    if (strncmp(candidate, "/dev/pts/", 9) == 0) {
        return true;
    }
    if (strncmp(candidate, "/dev/tty", 8) == 0) {
        const char *digits = candidate + 8;
        if (*digits == '\0') {
            return true;
        }
        while (*digits) {
            if (*digits < '0' || *digits > '9') {
                return false;
            }
            digits++;
        }
        return true;
    }
    return false;
}
#endif

#if defined(PSCAL_TARGET_IOS)
/* A stream on one of the task's slots. */
typedef struct {
    FILE *stream;
    int fd;
} SlotStream;

static int slotStreamRead(void *cookie, char *buf, int len) {
    SlotStream *slot = (SlotStream *)cookie;
    return vprocStreamRead(slot->stream, slot->fd, buf, len);
}

static int slotStreamWrite(void *cookie, const char *buf, int len) {
    SlotStream *slot = (SlotStream *)cookie;
    return vprocStreamWrite(slot->stream, slot->fd, buf, len);
}

static int slotStreamClose(void *cookie) {
    int fd = ((SlotStream *)cookie)->fd;
    free(cookie);
    return vprocCloseShim(fd);
}

static int slotStreamLeave(void *cookie) {
    free(cookie);
    return 0;
}

static fpos_t slotStreamSeek(void *cookie, fpos_t offset, int whence) {
    return (fpos_t)vprocLseekShim(((SlotStream *)cookie)->fd, (off_t)offset, whence);
}

int pscalPathVirtualized_streamSlot(FILE *stream) {
    return (stream && stream->_close == slotStreamClose) ? ((SlotStream *)stream->_cookie)->fd : -1;
}

void pscalPathVirtualized_streamLeaveSlot(FILE *stream) {
    if (stream && stream->_close == slotStreamClose) {
        stream->_close = slotStreamLeave;
    }
}

static FILE *vprocFdopenCompat(int fd, const char *mode) {
    /* With a vproc current, fd is a slot in its table, whatever the slot holds.
     * fdopen would use and later close the host descriptor with that number. */
    if (!vprocCurrent()) {
        FILE *fp = fdopen(fd, mode);
        if (!fp) {
            vprocCloseShim(fd);
        }
        return fp;
    }
    SlotStream *slot = (SlotStream *)malloc(sizeof(*slot));
    FILE *fp = slot ? funopen(slot, slotStreamRead, slotStreamWrite, slotStreamSeek, slotStreamClose) : NULL;
    if (!fp) {
        free(slot);
        vprocCloseShim(fd);
        return NULL;
    }
    *slot = (SlotStream){ fp, fd };
    vprocStreamSkipFlushAll(fp);
    return fp;
}
#endif /* PSCAL_TARGET_IOS */

static const char *pathVirtualizedExpand(const char *input, char *buffer, size_t buffer_len) {
    if (!input) {
        return NULL;
    }
    if (!pathTruncateExpand(input, buffer, buffer_len)) {
        return input;
    }
    return buffer;
}

/* A program's PWD is in its own environment: libc's is the whole app's, where a tab's cd never goes. */
static const char *pathVirtualizedPwd(void) {
#if defined(PSCAL_TARGET_IOS)
    return vprocGetenvShim("PWD");
#else
    return getenv("PWD");
#endif
}

static bool pathVirtualizedGetCwd(char *buffer, size_t size) {
    if (!buffer || size == 0) {
        return false;
    }
    buffer[0] = '\0';
#if defined(PSCAL_TARGET_IOS)
    bool prefer_vproc_cwd = false;
    VProc *vp = vprocCurrent();
    if (vp != NULL) {
        prefer_vproc_cwd = true;
    } else if (vprocSessionStdioCurrent() != NULL) {
        prefer_vproc_cwd = true;
    }
    if (prefer_vproc_cwd) {
        if (vprocGetcwdShim(buffer, size) && buffer[0] != '\0') {
            return true;
        }
    }
#endif
    const char *pwd = pathVirtualizedPwd();
    if (pwd && pwd[0] == '/') {
        int written = snprintf(buffer, size, "%s", pwd);
        if (written > 0 && (size_t)written < size) {
            return true;
        }
    }
#if defined(PSCAL_TARGET_IOS)
    if (vprocGetcwdShim(buffer, size) && buffer[0] != '\0') {
        return true;
    }
#endif
    if (getcwd(buffer, size) && buffer[0] != '\0') {
        return true;
    }
    buffer[0] = '\0';
    return false;
}

static void pathVirtualizedStripInPlace(char *buffer, size_t current_length) {
    if (!buffer) {
        return;
    }
    char stripped[PATH_MAX];
    if (!pathTruncateStrip(buffer, stripped, sizeof(stripped))) {
        return;
    }
    size_t len = strlen(stripped);
    if (len + 1 > current_length) {
        return;
    }
    memcpy(buffer, stripped, len + 1);
}

static const char *pathVirtualizedPrepare(const char *path, char expanded[PATH_MAX]);

static const char *pathVirtualizedResolveAgainstVirtualCwd(const char *path,
                                                           char *resolved,
                                                           size_t resolved_len) {
    if (!path) {
        return NULL;
    }
    /* An empty path stays empty, so the host call fails with ENOENT rather than meaning the cwd. */
    if (path[0] == '/' || path[0] == '\0' || !resolved || resolved_len == 0) {
        return path;
    }
    char cwd[PATH_MAX];
    if (!pathVirtualizedGetCwd(cwd, sizeof(cwd))) {
        return path;
    }
    size_t cwd_len = strlen(cwd);
    bool needs_slash = (cwd_len == 0 || cwd[cwd_len - 1] != '/');
    int written = snprintf(resolved,
                           resolved_len,
                           "%s%s%s",
                           cwd,
                           needs_slash ? "/" : "",
                           path);
    if (written <= 0 || (size_t)written >= resolved_len) {
        errno = ENAMETOOLONG;
        return path;
    }
    return resolved;
}

int pscalPathVirtualized_chdir(const char *path) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return vprocChdirShim(path);
    }
    if (!pathVirtualizationActive()) {
        return chdir(path);
    }
#if defined(PSCAL_TARGET_IOS)
    /*
     * Route directly through vproc chdir so per-session virtual cwd updates
     * still work even when dyld interposition is temporarily bypassed.
     */
    return vprocChdirShim(path);
#else
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedExpand(path, expanded, sizeof(expanded));
    return chdir(target ? target : path);
#endif
}

char *pscalPathVirtualized_getcwd(char *buffer, size_t size) {
    if (!pathVirtualizationActive()) {
        return getcwd(buffer, size);
    }
#if defined(PSCAL_TARGET_IOS)
    /*
     * Route directly through vproc getcwd so session cwd lookup remains
     * isolated per shell/thread even if interposition is unavailable.
     */
    char *result = vprocGetcwdShim(buffer, size);
#else
    char *result = getcwd(buffer, size);
#endif
    if (!result) {
        return result;
    }
    /* result, not buffer: with a NULL buffer the shim allocated it. */
    pathVirtualizedStripInPlace(result, strlen(result) + 1);
    return result;
}

int pscalPathVirtualized_stat(const char *path, struct stat *buf) {
    if (vprocPathNamedFd(path) >= 0) {
        return vprocStatShim(path, buf);
    }
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return stat(path, buf);
    }
    if (!pathVirtualizationActive()) {
        return stat(path, buf);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    LOG_EXPANSION("stat", path, target);
    int rc = stat(target ? target : path, buf);
    if (rc == 0) {
        vprocHostPathOwner(target ? target : path, buf);
    }
    return rc;
}

int pscalPathVirtualized_lstat(const char *path, struct stat *buf) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return lstat(path, buf);
    }
    if (!pathVirtualizationActive()) {
        return lstat(path, buf);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    LOG_EXPANSION("lstat", path, target);
    int rc = lstat(target ? target : path, buf);
    if (rc == 0) {
        vprocHostPathOwner(target ? target : path, buf);
        char text[PATH_MAX];
        ssize_t length = S_ISLNK(buf->st_mode) ? pscalPathVirtualized_readlink(path, text, sizeof(text)) : -1;
        if (length >= 0) {
            buf->st_size = length; /* What readlink gives, and not what the link is stored with. */
        }
    }
    return rc;
}

/* Linux's f_type for the filesystem types the app's mount table uses. */
static uint32_t pathVirtualizedFsMagic(const char *type) {
    if (strcmp(type, "proc") == 0) return 0x9FA0;
    if (strcmp(type, "fuse") == 0) return 0x65735546;
    if (strcmp(type, "tmpfs") == 0) return 0x01021994;
    return 0xEF53; /* ext2, ext3 and ext4 share one */
}

/* Sizes are the host's for the filesystem under the path; names come from the
 * app's mount table, which is what a process here mounted. /proc holds no
 * blocks, as on Linux. */
int pscalPathVirtualized_statfs(const char *path, struct statfs *buf) {
    char expanded[PATH_MAX];
    const char *target = pscalPathVirtualized_hostPath(path, expanded);
    if (!target) {
        target = path;
    }
    LOG_EXPANSION("statfs", path, target);
    int rc = statfs(target, buf);
    if (rc != 0 || !pathVirtualizationActive()) {
        return rc;
    }
    pscalPathVirtualized_nameStatfs(target, buf);
    return rc;
}

void pscalPathVirtualized_nameStatfs(const char *host_path, struct statfs *buf) {
    PathTruncateMountEntry entry;
    if (!buf) {
        return;
    }
    /* A file with no path (a socket, an unlinked file) is still on the root. */
    if (!host_path || !pathTruncateMountForHostPath(host_path, &entry)) {
        if (!pathTruncateMountForHostPath("/", &entry)) {
            return;
        }
    }
    snprintf(buf->f_mntonname, sizeof(buf->f_mntonname), "%s", entry.target);
    snprintf(buf->f_mntfromname, sizeof(buf->f_mntfromname), "%s", entry.source);
    snprintf(buf->f_fstypename, sizeof(buf->f_fstypename), "%s", entry.type);
    buf->f_type = pathVirtualizedFsMagic(entry.type);
    buf->f_fssubtype = 0;
    if (strcmp(entry.type, "proc") == 0) {
        buf->f_blocks = buf->f_bfree = buf->f_bavail = 0;
        buf->f_files = buf->f_ffree = 0;
    }
}

int pscalPathVirtualized_statvfs(const char *path, struct statvfs *buf) {
    char expanded[PATH_MAX];
    const char *target = pscalPathVirtualized_hostPath(path, expanded);
    if (!target) {
        target = path;
    }
    LOG_EXPANSION("statvfs", path, target);
    int rc = statvfs(target, buf);
    if (rc != 0 || !pathVirtualizationActive()) {
        return rc;
    }
    PathTruncateMountEntry entry;
    if (pathTruncateMountForHostPath(target, &entry) && strcmp(entry.type, "proc") == 0) {
        buf->f_blocks = buf->f_bfree = buf->f_bavail = 0;
        buf->f_files = buf->f_ffree = buf->f_favail = 0;
    }
    return rc;
}

int pscalPathVirtualized_access(const char *path, int mode) {
    if (vprocPathNamedFd(path) >= 0) {
        return vprocAccessShim(path, mode);
    }
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return access(path, mode);
    }
    if (!pathVirtualizationActive()) {
        return access(path, mode);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    return access(target ? target : path, mode);
}

int pscalPathVirtualized_mkdir(const char *path, mode_t mode) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return mkdir(path, mode);
    }
    if (!pathVirtualizationActive()) {
        return vprocHostMkdirMasked(path, mode);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    return vprocHostMkdirMasked(target ? target : path, mode);
}

int pscalPathVirtualized_mkfifo(const char *path, mode_t mode) {
    char expanded[PATH_MAX];
    return vprocHostMkfifoMasked(pscalPathVirtualized_hostPath(path, expanded), mode);
}

int pscalPathVirtualized_mknod(const char *path, mode_t mode, dev_t dev) {
    char expanded[PATH_MAX];
    return vprocHostMknodMasked(pscalPathVirtualized_hostPath(path, expanded), mode, dev);
}

int pscalPathVirtualized_rmdir(const char *path) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return rmdir(path);
    }
    if (!pathVirtualizationActive()) {
        return rmdir(path);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    if (vprocHostPathPermit(target ? target : path, VPROC_PERM_ENTRY | VPROC_PERM_REMOVE) != 0) {
        return -1;
    }
    return rmdir(target ? target : path);
}

int pscalPathVirtualized_unlink(const char *path) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return unlink(path);
    }
    if (!pathVirtualizationActive()) {
        return unlink(path);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    if (vprocHostPathPermit(target ? target : path, VPROC_PERM_ENTRY | VPROC_PERM_REMOVE) != 0) {
        return -1;
    }
    return unlink(target ? target : path);
}

int pscalPathVirtualized_remove(const char *path) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return remove(path);
    }
    if (!pathVirtualizationActive()) {
        return remove(path);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    if (vprocHostPathPermit(target ? target : path, VPROC_PERM_ENTRY | VPROC_PERM_REMOVE) != 0) {
        return -1;
    }
    return remove(target ? target : path);
}

int pscalPathVirtualized_rename(const char *oldpath, const char *newpath) {
    if (pathVirtualizedIsVprocDevicePath(oldpath) ||
        pathVirtualizedIsVprocDevicePath(newpath)) {
        return rename(oldpath, newpath);
    }
    if (!pathVirtualizationActive()) {
        return rename(oldpath, newpath);
    }
    char expanded_old[PATH_MAX];
    char expanded_new[PATH_MAX];
    const char *old_target = pathVirtualizedPrepare(oldpath, expanded_old);
    const char *new_target = pathVirtualizedPrepare(newpath, expanded_new);
    if (vprocHostPathPermit(old_target ? old_target : oldpath, VPROC_PERM_ENTRY) != 0 ||
        vprocHostPathPermit(new_target ? new_target : newpath, VPROC_PERM_ENTRY) != 0) {
        return -1;
    }
    return rename(old_target ? old_target : oldpath,
                  new_target ? new_target : newpath);
}

DIR *pscalPathVirtualized_opendir(const char *name) {
    if (vprocEndedHere() != 0) {
        errno = EIO;
        return NULL;
    }
    if (pathVirtualizedIsVprocDevicePath(name) || !pathVirtualizationActive()) {
        return vprocDirOpened(opendir(name));
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(name, expanded);
    LOG_EXPANSION("opendir", name, target);
    return vprocDirOpened(opendir(target ? target : name));
}

struct dirent *pscalPathVirtualized_readdir(DIR *dir) {
    pthread_testcancel();
    if (vprocEndedHere() != 0) {
        errno = EIO;
        return NULL;
    }
    return readdir(dir);
}

int pscalPathVirtualized_closedir(DIR *dir) {
    vprocDirForget(dir);
    return closedir(dir);
}

/* How much of a pattern only says where to look: all in front of the first name with a special character. */
static size_t pathVirtualizedGlobFolderLength(const char *pattern) {
    size_t length = 0;
    for (size_t i = 0; pattern[i] && !strchr("*?[", pattern[i]); ++i) {
        if (pattern[i] == '/') {
            length = i + 1;
        } else if (pattern[i] == '\\' && pattern[i + 1]) {
            ++i;
        }
    }
    return length;
}

/* Only the folder is a path to translate. What the pattern says itself stays in what is found: `./` keeps a file
 * named -rf from being an option, and `dd/.` is not `dd`. */
int pscalPathVirtualized_glob(const char *pattern,
                              int flags,
                              int (*errfunc)(const char *, int),
                              glob_t *pglob) {
    if (!pattern || !*pattern || !pglob || !pathVirtualizationActive()) {
        return glob(pattern, flags, errfunc, pglob);
    }
    const size_t folder_length = pathVirtualizedGlobFolderLength(pattern);
    char folder[PATH_MAX];
    size_t length = 0;
    for (size_t i = 0; i < folder_length && length + 1 < sizeof(folder); ++i) {
        i += pattern[i] == '\\' && i + 1 < folder_length ? 1 : 0;
        folder[length++] = pattern[i];
    }
    folder[length] = '\0';

    char resolved[PATH_MAX];
    char expanded[PATH_MAX];
    const char *host = pathVirtualizedResolveAgainstVirtualCwd(length ? folder : ".", resolved, sizeof(resolved));
    host = pathVirtualizedExpand(host, expanded, sizeof(expanded));
    size_t host_length = strlen(host);
    while (host_length > 0 && host[host_length - 1] == '/') {
        host_length--;
    }
    /* /proc has a task's files from the time that a path or a pattern names them. */
    char whole[PATH_MAX];
    char ignored[PATH_MAX];
    (void)pathVirtualizedExpand(pathVirtualizedResolveAgainstVirtualCwd(pattern, whole, sizeof(whole)), ignored, sizeof(ignored));

    char *target = (char *)malloc(host_length * 2 + 1 + strlen(pattern + folder_length) + 1);
    if (!target) {
        return GLOB_NOSPACE;
    }
    char *at = target;
    for (size_t i = 0; i < host_length; ++i) {
        if (strchr("*?[\\", host[i])) {
            *at++ = '\\';
        }
        *at++ = host[i];
    }
    *at++ = '/';
    strcpy(at, pattern + folder_length);
    const int result = glob(target, flags, errfunc, pglob);
    free(target);
    for (size_t i = 0; result == 0 && i < pglob->gl_pathc; ++i) {
        const char *found = pglob->gl_pathv[i] + host_length + 1;
        char *path = (char *)malloc(length + strlen(found) + 1);
        if (!path) {
            globfree(pglob);
            return GLOB_NOSPACE;
        }
        memcpy(path, folder, length);
        strcpy(path + length, found);
        free(pglob->gl_pathv[i]);
        pglob->gl_pathv[i] = path;
    }
    return result;
}

int pscalPathVirtualized_symlink(const char *target, const char *linkpath) {
    if (pathVirtualizedIsVprocDevicePath(linkpath)) {
        return symlink(target, linkpath);
    }
    if (!pathVirtualizationActive()) {
        return symlink(target, linkpath);
    }
    char expanded_link[PATH_MAX];
    const char *link_target = pathVirtualizedPrepare(linkpath, expanded_link);
    if (vprocHostPathPermit(link_target ? link_target : linkpath, VPROC_PERM_ENTRY) != 0) {
        return -1;
    }
    char expanded_target[PATH_MAX];
    target = pathTruncateLinkTarget(target, link_target ? link_target : linkpath,
                                    expanded_target, sizeof(expanded_target));
    return symlink(target, link_target ? link_target : linkpath);
}

/* A hard link to a file a normal user can't write would let them write it by another name. */
int pscalPathVirtualized_link(const char *oldpath, const char *newpath) {
    char expanded_old[PATH_MAX];
    char expanded_new[PATH_MAX];
    const char *old_target = pscalPathVirtualized_hostPath(oldpath, expanded_old);
    const char *new_target = pscalPathVirtualized_hostPath(newpath, expanded_new);
    if (vprocHostPathPermit(old_target, VPROC_PERM_WRITE | VPROC_PERM_READ) != 0 ||
        vprocHostPathPermit(new_target, VPROC_PERM_ENTRY) != 0) {
        return -1;
    }
    return link(old_target, new_target);
}

ssize_t pscalPathVirtualized_readlink(const char *path, char *buf, size_t size) {
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return readlink(path, buf, size);
    }
    if (!pathVirtualizationActive()) {
        return readlink(path, buf, size);
    }
    /* Its expansion goes on through the link, to the directory. */
    if (path && strcmp(path, "/dev/fd") == 0) {
        static const char kProcFd[] = "/proc/self/fd";
        size_t length = strlen(kProcFd) < size ? strlen(kProcFd) : size;
        memcpy(buf, kProcFd, length);
        return (ssize_t)length;
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    ssize_t result = readlink(target ? target : path, buf, size);
    if (result >= 0 && (size_t)result < size) {
        buf[result] = '\0';
        pathVirtualizedStripInPlace(buf, size);
        result = (ssize_t)strlen(buf);
    }
    return result;
}

ssize_t pscalPathVirtualized_getxattr(const char *path, const char *name, void *value, size_t size,
                                      uint32_t position, int options) {
    char expanded[PATH_MAX];
    const char *target = pscalPathVirtualized_hostPath(path, expanded);
    if (name && strcmp(name, VPROC_OWNER_XATTR) == 0) {
        errno = ENOATTR;
        return -1;
    }
    if (vprocHostPathPermit(target, VPROC_PERM_READ) != 0) {
        return -1;
    }
    return getxattr(target, name, value, size, position, options);
}

ssize_t pscalPathVirtualized_listxattr(const char *path, char *names, size_t size, int options) {
    char expanded[PATH_MAX];
    const char *target = pscalPathVirtualized_hostPath(path, expanded);
    ssize_t all = listxattr(target, NULL, 0, options);
    if (all <= 0) {
        return all;
    }
    char *list = (char *)malloc((size_t)all);
    if (!list) {
        errno = ENOMEM;
        return -1;
    }
    all = listxattr(target, list, (size_t)all, options);
    if (all < 0) {
        int err = errno;
        free(list);
        errno = err;
        return -1;
    }
    size_t kept = 0;
    for (size_t at = 0; at < (size_t)all;) {
        size_t length = strnlen(list + at, (size_t)all - at) + 1;
        if (strcmp(list + at, VPROC_OWNER_XATTR) != 0) {
            memmove(list + kept, list + at, length);
            kept += length;
        }
        at += length;
    }
    if (names && size > 0) {
        if (kept > size) {
            free(list);
            errno = ERANGE;
            return -1;
        }
        memcpy(names, list, kept);
    }
    free(list);
    return (ssize_t)kept;
}

int pscalPathVirtualized_setxattr(const char *path, const char *name, const void *value, size_t size,
                                  uint32_t position, int options) {
    char expanded[PATH_MAX];
    const char *target = pscalPathVirtualized_hostPath(path, expanded);
    if (name && strcmp(name, VPROC_OWNER_XATTR) == 0) {
        errno = EPERM;
        return -1;
    }
    if (vprocHostPathPermit(target, VPROC_PERM_WRITE) != 0) {
        return -1;
    }
    return setxattr(target, name, value, size, position, options);
}

char *pscalPathVirtualized_realpath(const char *path, char *resolved_path) {
    if (vprocPathNamedFd(path) >= 0) {
        return vprocRealpathShim(path, resolved_path);
    }
    if (pathVirtualizedIsVprocDevicePath(path)) {
        return realpath(path, resolved_path);
    }
    if (!pathVirtualizationActive()) {
        return realpath(path, resolved_path);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    /* A mounted folder's name here can be longer than its host path, so not in realpath's buffer. */
    char real[PATH_MAX];
    if (!realpath(target ? target : path, real)) {
        return NULL;
    }
    pathVirtualizedStripInPlace(real, sizeof(real));
    return resolved_path ? strcpy(resolved_path, real) : strdup(real);
}

static const char *pathVirtualizedPrepare(const char *path, char expanded[PATH_MAX]) {
    char resolved[PATH_MAX];
    const char *resolved_path = pathVirtualizedResolveAgainstVirtualCwd(path, resolved, sizeof(resolved));
    const char *target = pathVirtualizedExpand(resolved_path, expanded, PATH_MAX);
    return target ? target : path;
}

const char *pscalPathVirtualized_hostPath(const char *path, char expanded[PATH_MAX]) {
    if (pathVirtualizedIsVprocDevicePath(path) || !pathVirtualizationActive()) {
        return path;
    }
    return pathVirtualizedPrepare(path, expanded);
}

static int pathVirtualizedOpenHost(const char *path, int oflag, mode_t mode, bool has_mode) {
#if defined(PSCAL_TARGET_IOS)
    if (pscalHostOpenRaw) {
        return pscalHostOpenRaw(path, oflag, mode);
    }
#endif
    return has_mode ? open(path, oflag, mode) : open(path, oflag);
}

static bool pathVirtualizedIsProcPath(const char *path) {
    if (!path || path[0] != '/') {
        return false;
    }
    if (strncmp(path, "/proc", 5) == 0 &&
        (path[5] == '\0' || path[5] == '/')) {
        return true;
    }
    if (strncmp(path, "/private/proc", 13) == 0 &&
        (path[13] == '\0' || path[13] == '/')) {
        return true;
    }
    return false;
}

int pscalPathVirtualized_open(const char *path, int oflag, ...) {
    mode_t mode = 0;
    bool has_mode = false;
    if (oflag & O_CREAT) {
        va_list ap;
        va_start(ap, oflag);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        has_mode = true;
    }
#if defined(PSCAL_TARGET_IOS)
    if (pathVirtualizedIsVprocDevicePath(path) || vprocPathNamedFd(path) >= 0) {
        return has_mode ? vprocOpenShim(path, oflag, mode) : vprocOpenShim(path, oflag);
    }
#endif
    if (!pathVirtualizationActive()) {
        return has_mode
            ? pathVirtualizedOpenHost(path, oflag, mode, true)
            : pathVirtualizedOpenHost(path, oflag, 0, false);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    LOG_EXPANSION("open", path, target);
    if (has_mode) {
        return pathVirtualizedOpenHost(target, oflag, mode, true);
    }

    int fd = pathVirtualizedOpenHost(target, oflag, 0, false);
    if (fd >= 0 || errno != ENOENT || !pathVirtualizedIsProcPath(path)) {
        return fd;
    }

    /* /proc entries are refreshed on demand and can be pruned/rebuilt by
     * neighboring calls. Retry once after a fresh expansion/refresh cycle. */
    char retry_expanded[PATH_MAX];
    const char *retry_target = pathVirtualizedPrepare(path, retry_expanded);
    LOG_EXPANSION("open-retry", path, retry_target);
    return pathVirtualizedOpenHost(retry_target, oflag, 0, false);
}

static FILE *pathVirtualizedFopen(const char *path, const char *mode) {
    int flags = O_RDONLY;
    if (mode && (mode[0] == 'w' || mode[0] == 'a')) {
        flags = O_WRONLY | O_CREAT;
        if (mode[0] == 'w') {
            flags |= O_TRUNC;
        } else {
            flags |= O_APPEND;
        }
    }
    if (mode && strchr(mode, '+')) {
        flags = (flags & ~O_ACCMODE) | O_RDWR;
    }
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int named_fd = vprocPathNamedFd(path);
    if (pathVirtualizedIsVprocDevicePath(path) || named_fd >= 0) {
        int fd = vprocOpenShim(path, flags);
        if (fd < 0) {
            return NULL;
        }
        FILE *stream = vprocFdopenCompat(fd, mode);
        /* No flush but the program's own reaches this stream, so a write can't wait for one. */
        if (stream && named_fd >= 0 && (flags & O_ACCMODE) == O_WRONLY) {
            setvbuf(stream, NULL, _IONBF, 0);
        }
        return stream;
    }
    /* libc's fopen opens where nothing can reach it, and a FIFO's open waits for the other end.
     * This open can be interrupted, and the stream is a host descriptor's, as fopen's would be.
     * libc's would also make the file with the host's mask, not this task's. */
    struct stat fifo_st;
    if (((flags & O_CREAT) && !vprocFileMaskIsHostMask()) ||
        (pscalPathVirtualized_stat(path, &fifo_st) == 0 && S_ISFIFO(fifo_st.st_mode))) {
        int fd = pscalPathVirtualized_open(path, flags, 0666);
        if (fd < 0) {
            return NULL;
        }
        FILE *stream = fdopen(fd, mode);
        if (!stream) {
            int saved_errno = errno;
            vprocHostClose(fd);
            errno = saved_errno;
        }
        return stream;
    }
    if (!pathVirtualizationActive()) {
        if (vprocHostPathPermitOpen(path, flags) != 0) {
            return NULL;
        }
        return fopen(path, mode);
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    if (vprocHostPathPermitOpen(target, flags) != 0) {
        return NULL;
    }
    return fopen(target, mode);
}

FILE *pscalPathVirtualized_fopen(const char *path, const char *mode) {
    return vprocStreamOpened(pathVirtualizedFopen(path, mode));
}

FILE *pscalPathVirtualized_freopen(const char *path, const char *mode, FILE *stream) {
    if (pathVirtualizedIsVprocDevicePath(path) || vprocPathNamedFd(path) >= 0) {
        if (stream) {
            vprocHostFclose(stream);
        }
        return pscalPathVirtualized_fopen(path, mode);
    }
    vprocStreamForget(stream);
    if (!pathVirtualizationActive()) {
        return vprocStreamOpened(freopen(path, mode, stream));
    }
    char expanded[PATH_MAX];
    const char *target = pathVirtualizedPrepare(path, expanded);
    if (vprocHostPathPermitOpen(target, vprocFopenModeFlags(mode)) != 0) {
        return NULL;
    }
    return vprocStreamOpened(freopen(target, mode, stream));
}

#endif /* PSCAL_TARGET_IOS */
