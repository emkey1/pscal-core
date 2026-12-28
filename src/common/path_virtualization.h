#pragma once

#include <limits.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(PSCAL_TARGET_IOS)
static inline const char *pscalPathVirtualized_hostPath(const char *path, char expanded[PATH_MAX]) {
    (void)expanded;
    return path;
}
#else
#include <dirent.h>
#include <glob.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/xattr.h>

int pscalPathVirtualized_chdir(const char *path);
char *pscalPathVirtualized_getcwd(char *buffer, size_t size);
int pscalPathVirtualized_open(const char *path, int oflag, ...);
FILE *pscalPathVirtualized_fopen(const char *path, const char *mode);
FILE *pscalPathVirtualized_freopen(const char *path, const char *mode, FILE *stream);
int pscalPathVirtualized_stat(const char *path, struct stat *buf);
int pscalPathVirtualized_lstat(const char *path, struct stat *buf);
/* The app's own view: the mount point, source and type from its mount table. */
int pscalPathVirtualized_statfs(const char *path, struct statfs *buf);
int pscalPathVirtualized_statvfs(const char *path, struct statvfs *buf);
/* Names `buf`, a host statfs result for the file at `host_path`, from the app's mount table. */
void pscalPathVirtualized_nameStatfs(const char *host_path, struct statfs *buf);
/* The descriptor forms, in vproc.c: a task's descriptor, and the same names. */
int vprocFstatfsShim(int fd, struct statfs *buf);
int vprocFstatvfsShim(int fd, struct statvfs *buf);
int pscalPathVirtualized_access(const char *path, int mode);
int pscalPathVirtualized_mkdir(const char *path, mode_t mode);
int pscalPathVirtualized_mkfifo(const char *path, mode_t mode);
int pscalPathVirtualized_mknod(const char *path, mode_t mode, dev_t dev);
int pscalPathVirtualized_rmdir(const char *path);
int pscalPathVirtualized_unlink(const char *path);
int pscalPathVirtualized_remove(const char *path);
int pscalPathVirtualized_rename(const char *oldpath, const char *newpath);
DIR *pscalPathVirtualized_opendir(const char *name);
/* A walk through a tree of directories reads and writes no file, so this is where a kill can end it. */
struct dirent *pscalPathVirtualized_readdir(DIR *dir);
int pscalPathVirtualized_closedir(DIR *dir);
int pscalPathVirtualized_glob(const char *pattern,
                              int flags,
                              int (*errfunc)(const char *, int),
                              glob_t *pglob);
int pscalPathVirtualized_symlink(const char *target, const char *linkpath);
int pscalPathVirtualized_link(const char *oldpath, const char *newpath);
ssize_t pscalPathVirtualized_readlink(const char *path, char *buf, size_t size);
char *pscalPathVirtualized_realpath(const char *path, char *resolved_path);
/* A file's extended attributes, but for the one that records its owner, which only chown writes: a
 * copy that took it along would be root's when a user copied root's file. */
ssize_t pscalPathVirtualized_getxattr(const char *path, const char *name, void *value, size_t size,
                                      uint32_t position, int options);
ssize_t pscalPathVirtualized_listxattr(const char *path, char *names, size_t size, int options);
int pscalPathVirtualized_setxattr(const char *path, const char *name, const void *value, size_t size,
                                  uint32_t position, int options);
/* For a library that opens the file itself, which the macros below cannot reach: the host
 * path to hand it. A relative path starts from the vproc's directory, not the process's. */
const char *pscalPathVirtualized_hostPath(const char *path, char expanded[PATH_MAX]);
/* The vproc slot behind a stream pscalPathVirtualized_fopen made on a device, whose fileno is
 * -1 because it has no host descriptor. -1 for any other stream. */
int pscalPathVirtualized_streamSlot(FILE *stream);
/* Closing such a stream leaves its slot open from here on. */
void pscalPathVirtualized_streamLeaveSlot(FILE *stream);

#if !defined(PATH_VIRTUALIZATION_NO_MACROS)
#define chdir(path) pscalPathVirtualized_chdir(path)
#define getcwd(buf, size) pscalPathVirtualized_getcwd(buf, size)
#ifndef open
#define open(...) pscalPathVirtualized_open(__VA_ARGS__)
#endif
#undef fopen
#define fopen(path, mode) pscalPathVirtualized_fopen(path, mode)
#define freopen(path, mode, stream) pscalPathVirtualized_freopen(path, mode, stream)
#ifndef stat
#define stat(path, buf) pscalPathVirtualized_stat(path, buf)
#endif
#ifndef lstat
#define lstat(path, buf) pscalPathVirtualized_lstat(path, buf)
#endif
#ifndef statfs
#define statfs(path, buf) pscalPathVirtualized_statfs(path, buf)
#endif
#ifndef statvfs
#define statvfs(path, buf) pscalPathVirtualized_statvfs(path, buf)
#endif
#ifndef fstatfs
#define fstatfs(fd, buf) vprocFstatfsShim(fd, buf)
#endif
#ifndef fstatvfs
#define fstatvfs(fd, buf) vprocFstatvfsShim(fd, buf)
#endif
#define access(path, mode) pscalPathVirtualized_access(path, mode)
#undef mkdir
#define mkdir(path, mode) pscalPathVirtualized_mkdir(path, mode)
#ifndef mkfifo
#define mkfifo(path, mode) pscalPathVirtualized_mkfifo(path, mode)
#endif
#ifndef mknod
#define mknod(path, mode, dev) pscalPathVirtualized_mknod(path, mode, dev)
#endif
#define rmdir(path) pscalPathVirtualized_rmdir(path)
#define unlink(path) pscalPathVirtualized_unlink(path)
#define remove(path) pscalPathVirtualized_remove(path)
#define rename(oldpath, newpath) pscalPathVirtualized_rename(oldpath, newpath)
#define opendir(name) pscalPathVirtualized_opendir(name)
#define readdir(dir) pscalPathVirtualized_readdir(dir)
#define closedir(dir) pscalPathVirtualized_closedir(dir)
#define symlink(target, linkpath) pscalPathVirtualized_symlink(target, linkpath)
#define link(oldpath, newpath) pscalPathVirtualized_link(oldpath, newpath)
#define readlink(path, buf, size) pscalPathVirtualized_readlink(path, buf, size)
#define realpath(path, resolved_path) pscalPathVirtualized_realpath(path, resolved_path)
#define getxattr(path, name, value, size, position, options) \
    pscalPathVirtualized_getxattr(path, name, value, size, position, options)
#define listxattr(path, names, size, options) pscalPathVirtualized_listxattr(path, names, size, options)
#define setxattr(path, name, value, size, position, options) \
    pscalPathVirtualized_setxattr(path, name, value, size, position, options)
#endif /* PATH_VIRTUALIZATION_NO_MACROS */

#endif /* PSCAL_TARGET_IOS */

#ifdef __cplusplus
}
#endif
