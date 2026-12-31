/* Auto-generated include: command assembly helpers and metadata parsing. Included from shell.c. */
#include "shell/runner.h"
#include <stdatomic.h>
#include <sys/utsname.h>
#include <stdlib.h>
#include <string.h>
#if defined(PSCAL_TARGET_IOS)
#include "common/path_virtualization.h"
#include "common/path_truncate.h"
#include "runtime/vproc/vproc.h"
#include "runtime/vproc/tty/pscal_fd.h"
extern void pscalRuntimeDebugLog(const char *message);
#endif

#if defined(PSCAL_TARGET_IOS)
#undef stdin
#undef stdout
#undef stderr
#undef printf
#undef puts
#undef putchar
#undef perror
#define stdin shellVprocStdin()
#define stdout shellVprocStdout()
#define stderr shellVprocStderr()
#define printf(...) fprintf(stdout, __VA_ARGS__)
#define puts(text) shellVprocPuts((text))
#define putchar(ch) fputc((ch), stdout)
#define perror(label) shellVprocPerror((label))
#endif

/* Here, where `stdout` is the task's own in the apps too. */
static void shellTextPrint(ShellText *text) {
    if (text->text) {
        fwrite(text->text, 1, text->length, stdout);
    }
    free(text->text);
    memset(text, 0, sizeof(*text));
}

#if defined(PSCAL_TARGET_IOS)
#define SHELL_GETCWD(buf, len) vprocShellGetcwdShim((buf), (len))
#define SHELL_CHDIR(path) vprocShellChdirShim((path))
#define SHELL_UMASK(mask) vprocShellUmaskShim((mask))
#else
#define SHELL_GETCWD(buf, len) getcwd((buf), (len))
#define SHELL_CHDIR(path) chdir((path))
#define SHELL_UMASK(mask) umask((mask))
#endif

/* A shell or script run as a command has its own directory and file mask: its cd reaches
 * what it runs, and its caller stays where it was. On iOS it shares the process with its
 * caller, so the vproc it runs under owns them while it runs, as a subshell's does, and PWD
 * and OLDPWD go back by hand. */
static int shellCollectJobs(void);
static void shellFinishedJobsForgetWaited(void);

/* How many of these this thread is inside, for what `ulimit` has to put back. */
static PSCAL_THREAD_LOCAL size_t gShellCwdScopeDepth = 0;

static void shellCwdScopeRestoreLimits(size_t depth);

void shellCwdScopeEnter(ShellCwdScope *scope) {
    if (!scope) {
        return;
    }
    memset(scope, 0, sizeof(*scope));
#if defined(PSCAL_TARGET_IOS)
    VProc *vp = vprocCurrent();
    if (!vp) {
        return;
    }
    scope->saved_subshell_pid = vprocSubshellPid();
    /* For a substitution it is the shell that runs it, also inside a function. */
    scope->shell_task = vprocSignalTaskPid(vprocPid(vp));
    vprocSetSubshellPid(scope->shell_task);
    vprocUnwindAsThreadDoes(scope->shell_task);
    scope->was_shell_task = vprocSetShellTask(scope->shell_task, true);
#endif
    char cwd[PATH_MAX];
    scope->cwd = SHELL_GETCWD(cwd, sizeof(cwd)) ? strdup(cwd) : NULL;
    scope->mask = SHELL_UMASK(0);
    SHELL_UMASK(scope->mask);
    const char *value = getenv("PWD");
    scope->pwd = value ? strdup(value) : NULL;
    value = getenv("OLDPWD");
    scope->oldpwd = value ? strdup(value) : NULL;
    scope->active = true;
    scope->depth = ++gShellCwdScopeDepth;
}

void shellCwdScopeLeave(ShellCwdScope *scope) {
    if (!scope || !scope->active) {
        return;
    }
    scope->active = false;
    gShellCwdScopeDepth = scope->depth - 1;
    shellCwdScopeRestoreLimits(scope->depth);
    if (scope->cwd) {
        (void)SHELL_CHDIR(scope->cwd);
    }
    SHELL_UMASK(scope->mask);
#if defined(PSCAL_TARGET_IOS)
    vprocSetShellTask(scope->shell_task, scope->was_shell_task);
    vprocSetSubshellPid(scope->saved_subshell_pid);
#endif
    if (scope->pwd) {
        pscalEnvSet("PWD", scope->pwd);
    } else {
        pscalEnvUnset("PWD");
    }
    if (scope->oldpwd) {
        pscalEnvSet("OLDPWD", scope->oldpwd);
    } else {
        pscalEnvUnset("OLDPWD");
    }
    free(scope->cwd);
    free(scope->pwd);
    free(scope->oldpwd);
    scope->cwd = scope->pwd = scope->oldpwd = NULL;
}

#if defined(PSCAL_TARGET_IOS)
static const char *shellVisiblePath(const char *path, char *buffer, size_t buffer_len) {
    if (!path) {
        return NULL;
    }
    if (pathTruncateStrip(path, buffer, buffer_len)) {
        return buffer;
    }
    return path;
}
#endif

/* The name to look a command up under. A host has the files, so a path there runs the file
 * and never the builtin of that name. On iOS nothing execs, so /bin/x means x. */
static const char *shellCommandLookupName(const char *name,
                                          char *buffer,
                                          size_t buffer_size) {
#if !defined(PSCAL_TARGET_IOS)
    (void)buffer;
    (void)buffer_size;
    return name;
#else
    if (!name || !*name) {
        return name;
    }

    const char *candidate = name;
    if (name[0] == '/' &&
        buffer &&
        buffer_size > 0 &&
        pathTruncateStrip(name, buffer, buffer_size) &&
        buffer[0] == '/') {
        candidate = buffer;
    }

    static const char *prefixes[] = {
        "/usr/bin/",
        "/bin/",
        "/private/usr/bin/",
        "/private/bin/"
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        const char *prefix = prefixes[i];
        size_t prefix_len = strlen(prefix);
        if (strncmp(candidate, prefix, prefix_len) != 0) {
            continue;
        }
        const char *leaf = candidate + prefix_len;
        if (!*leaf || strchr(leaf, '/') != NULL) {
            return name;
        }
        return leaf;
    }
    return name;
#endif
}

static bool shellBufferEnsure(char **buffer, size_t *length, size_t *capacity, size_t extra);
static bool shellCommandAppendArgOwned(ShellCommand *cmd, char *value);
static bool shellCommandAppendAssignmentOwned(ShellCommand *cmd, char *value, bool is_array_literal);
static bool shellAssignmentEntrySplit(const ShellAssignmentEntry *entry, char **out_name, char **out_key,
                                      const char **out_value);
static bool shellLooksLikeAssignment(const char *text);
static bool shellParseAssignment(const char *assignment, char **out_name, const char **out_value);
static bool shellApplyAssignmentsPermanently(const ShellCommand *cmd,
                                             const char **out_failed_assignment,
                                             bool *out_invalid_assignment);
static bool shellApplyAssignments(const ShellCommand *cmd,
                                  ShellAssignmentBackup **out_backups,
                                  size_t *out_count,
                                  const char **out_failed_assignment,
                                  bool *out_invalid_assignment,
                                  bool report_readonly,
                                  bool for_command);
static bool shellSubscriptIsNumeric(const char *text);
static void shellRestoreAssignments(ShellAssignmentBackup *backups, size_t count);
static const char *shellReadonlyGetErrorName(void);
static int shellSpawnProcess(VM *vm,
                             const ShellCommand *cmd,
                             int stdin_fd,
                             int stdout_fd,
                             int stderr_fd,
                             pid_t *child_pid,
                             bool ignore_job_signals);
static int shellWaitPid(pid_t pid, int *status_out, bool allow_stop, bool *out_stopped);
static void shellFreeCommand(ShellCommand *cmd);
static void shellUpdateStatus(int status);
static bool shellCommandIsExecBuiltin(const ShellCommand *cmd);
static bool shellExecuteExecBuiltin(VM *vm, ShellCommand *cmd);
static bool shellApplyExecRedirections(const ShellCommand *cmd,
                                       ShellExecRedirBackup **out_backups,
                                       size_t *out_count);
static bool shellEnsureExecRedirBackup(int target_fd,
                                       int avoid_fd,
                                       ShellExecRedirBackup **backups,
                                       size_t *count,
                                       size_t *capacity);
static void shellRestoreExecRedirections(ShellExecRedirBackup *backups,
                                         size_t count);
static void shellFreeExecRedirBackups(ShellExecRedirBackup *backups,
                                      size_t count);
static inline ShellScalarCacheEntry *shellScalarCacheFind(const char *command);
static inline ShellScalarCacheEntry *shellScalarCacheStore(const char *command,
                                                          const char *result,
                                                          size_t result_length);
static inline void shellScalarCacheRemoveAt(size_t index);
static inline void shellScalarCacheClear(void);
static inline void shellScalarCacheInvalidate(void);
static inline bool shellCaptureStackPush(ShellScalarCacheEntry *entry,
                                         const char *command,
                                         const char *capture,
                                         size_t capture_length,
                                         bool from_cache);
static inline void shellCaptureStackPop(void);
static inline ShellScalarCaptureFrame *shellCaptureStackTop(void);
static inline void shellCaptureStackClear(void);

static bool shellDecodeWordSpec(const char *encoded, const char **out_text, uint8_t *out_flags,
                                const char **out_meta, size_t *out_meta_len) {
    if (out_text) {
        *out_text = encoded ? encoded : "";
    }
    if (out_flags) {
        *out_flags = 0;
    }
    if (out_meta) {
        *out_meta = NULL;
    }
    if (out_meta_len) {
        *out_meta_len = 0;
    }
    if (!encoded) {
        return false;
    }
    size_t len = strlen(encoded);
    if (len < 8 || encoded[0] != SHELL_WORD_ENCODE_PREFIX) {
        return false;
    }
    if (out_flags) {
        uint8_t stored = (uint8_t)encoded[1];
        *out_flags = stored > 0 ? (stored - 1) : 0;
    }
    size_t meta_len = 0;
    for (int i = 2; i < 8; ++i) {
        char c = encoded[i];
        int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) {
            char meta_len_buf[7];
            memcpy(meta_len_buf, encoded + 2, 6);
            meta_len_buf[6] = '\0';
            meta_len = strtoul(meta_len_buf, NULL, 16);
            break;
        }
        meta_len = meta_len * 16 + (size_t)digit;
    }
    if (8 + meta_len > len) {
        return false;
    }
    if (out_meta) {
        *out_meta = encoded + 8;
    }
    if (out_meta_len) {
        *out_meta_len = meta_len;
    }
    if (out_text) {
        *out_text = encoded + 8 + meta_len;
    }
    return true;
}

static void shellFreeMetaSubstitutions(ShellMetaSubstitution *subs, size_t count) {
    if (!subs) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(subs[i].command);
    }
    free(subs);
}

static bool shellParseCommandMetadata(const char *meta, size_t meta_len,
                                      ShellMetaSubstitution **out_subs, size_t *out_count) {
    if (out_subs) {
        *out_subs = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!meta || meta_len == 0) {
        return true;
    }
    if (meta_len < 4) {
        return false;
    }
    char count_buf[5];
    memcpy(count_buf, meta, 4);
    count_buf[4] = '\0';
    size_t count = strtoul(count_buf, NULL, 16);
    if (count == 0) {
        return true;
    }
    ShellMetaSubstitution *subs = (ShellMetaSubstitution *)calloc(count, sizeof(ShellMetaSubstitution));
    if (!subs) {
        return false;
    }
    size_t offset = 4;
    for (size_t i = 0; i < count; ++i) {
        if (offset + 1 + 6 + 6 > meta_len) {
            shellFreeMetaSubstitutions(subs, count);
            return false;
        }
        char style_char = meta[offset++];
        ShellMetaSubstitutionStyle style = (style_char == 'B') ?
            SHELL_META_SUBSTITUTION_BACKTICK : SHELL_META_SUBSTITUTION_DOLLAR;

        char span_buf[7];
        memcpy(span_buf, meta + offset, 6);
        span_buf[6] = '\0';
        size_t span = strtoul(span_buf, NULL, 16);
        offset += 6;

        char len_buf[7];
        memcpy(len_buf, meta + offset, 6);
        len_buf[6] = '\0';
        size_t cmd_len = strtoul(len_buf, NULL, 16);
        offset += 6;
        if (offset + cmd_len > meta_len) {
            shellFreeMetaSubstitutions(subs, count);
            return false;
        }
        char *command = (char *)malloc(cmd_len + 1);
        if (!command && cmd_len > 0) {
            shellFreeMetaSubstitutions(subs, count);
            return false;
        }
        if (cmd_len > 0) {
            memcpy(command, meta + offset, cmd_len);
        }
        if (command) {
            command[cmd_len] = '\0';
        } else {
            command = strdup("");
            if (!command) {
                shellFreeMetaSubstitutions(subs, count);
                return false;
            }
        }
        offset += cmd_len;
        subs[i].style = style;
        subs[i].span_length = span;
        subs[i].command = command;
    }
    if (out_subs) {
        *out_subs = subs;
    } else {
        shellFreeMetaSubstitutions(subs, count);
    }
    if (out_count) {
        *out_count = count;
    }
    return true;
}

/* The longest the reader waits for output before it checks whether it should go on
 * waiting. Output and end of file wake it at once, so this only delays noticing an
 * interrupt or, on iOS, that the last job has ended. The wait starts at 1 ms and
 * doubles: a long quiet command costs few wakeups. */
#define SHELL_COMMAND_SUB_MAX_WAIT_MS 64

typedef struct {
    int fd;
    char *buffer;
    size_t length;
    size_t capacity;
    int error;
    bool command_done;
    /* As bash does, read on after the command ends: a job it left behind can still
     * write. A host has nothing else holding the write end by then. On iOS this is only
     * set while such a job runs, because a thread's cached stream can hold a copy for
     * as long as the thread lives, and nothing would ever end the read. */
    bool wait_for_eof;
    bool stop_on_sigint;
    bool stop_on_sigquit;
    bool abandoned;
    bool finished;
} ShellCommandSubReadContext;

/* The shell cannot act on an interrupt while it sits in the join, so a read that may
 * last as long as a background job has to give up for it. A trap waits, as under bash. */
static bool shellCommandSubstitutionShouldGiveUp(const ShellCommandSubReadContext *ctx) {
    if (__atomic_load_n(&ctx->abandoned, __ATOMIC_ACQUIRE) || pscalRuntimeSigintPending()) {
        return true;
    }
#if !defined(PSCAL_TARGET_IOS)
    if ((ctx->stop_on_sigint && gShellPendingSignals[SIGINT]) ||
        (ctx->stop_on_sigquit && gShellPendingSignals[SIGQUIT]) || shellCaughtEndingIsPending()) {
        return true;
    }
#endif
    return false;
}

static void shellCommandSubstitutionDrain(ShellCommandSubReadContext *ctx) {
    if (!ctx || ctx->fd < 0) {
        return;
    }
    int flags = fcntl(ctx->fd, F_GETFL);
    if (flags >= 0) {
        (void)fcntl(ctx->fd, F_SETFL, flags | O_NONBLOCK);
    }
    char buffer[16384];
    int idle_spins = 0;
    int wait_ms = 1;
    bool saw_data = false;
    while (true) {
        ssize_t n = vprocHostRead(ctx->fd, buffer, sizeof(buffer));
        if (n > 0) {
            saw_data = true;
            idle_spins = 0;
            wait_ms = 1;
            if (ctx->error) {
                continue;
            }
            if (!shellBufferEnsure(&ctx->buffer, &ctx->length, &ctx->capacity, (size_t)n)) {
                /* Go on reading and drop the rest: if this stopped, the command would
                 * sit on a full pipe for good. */
                ctx->error = ENOMEM;
                free(ctx->buffer);
                ctx->buffer = NULL;
                ctx->length = 0;
                ctx->capacity = 0;
                continue;
            }
            memcpy(ctx->buffer + ctx->length, buffer, (size_t)n);
            ctx->length += (size_t)n;
            ctx->buffer[ctx->length] = '\0';
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            bool wait_on = !__atomic_load_n(&ctx->command_done, __ATOMIC_ACQUIRE) ||
                           (__atomic_load_n(&ctx->wait_for_eof, __ATOMIC_ACQUIRE) &&
                            !shellCommandSubstitutionShouldGiveUp(ctx));
            if (wait_on) {
                struct pollfd wait_fd = {.fd = ctx->fd, .events = POLLIN, .revents = 0};
                (void)vprocHostPoll(&wait_fd, 1, wait_ms);
                if (wait_ms < SHELL_COMMAND_SUB_MAX_WAIT_MS) {
                    wait_ms *= 2;
                }
                continue;
            }
            /* Nothing is left that may still write. What is in the pipe gets a moment
             * to arrive. */
            int max_spins = saw_data ? 4 : 20;
            if (idle_spins < max_spins) {
                ++idle_spins;
                usleep(1000);
                continue;
            }
            break;
        } else {
            ctx->error = errno ? errno : EIO;
            free(ctx->buffer);
            ctx->buffer = NULL;
            ctx->length = 0;
            ctx->capacity = 0;
            break;
        }
    }
}

/* Runs for as long as the command does, because the command can write more than a
 * pipe holds. It is a raw host thread: it uses host descriptors only, and a thread
 * registered with the vproc would be cancelled along with it. A fork on the shell's
 * thread can catch it at any point, which is safe because all it ever holds is
 * malloc's locks, and libc resets those in the child. */
static void *shellCommandSubstitutionReaderMain(void *arg) {
    ShellCommandSubReadContext *ctx = (ShellCommandSubReadContext *)arg;
    sigset_t all_signals;
    sigfillset(&all_signals);
    (void)pthread_sigmask(SIG_SETMASK, &all_signals, NULL);
    shellCommandSubstitutionDrain(ctx);
    __atomic_store_n(&ctx->finished, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&ctx->abandoned, __ATOMIC_ACQUIRE)) {
        pthread_detach(pthread_self());
        vprocHostClose(ctx->fd);
        free(ctx->buffer);
        free(ctx);
    }
    return NULL;
}

static bool shellCommandSubstitutionStartReader(ShellCommandSubReadContext *ctx, pthread_t *thread) {
#if defined(PSCAL_TARGET_IOS)
    /* On iOS pthread_sigmask here would change the vproc's mask, so the thread blocks
     * its own signals as it starts. */
    return vprocHostPthreadCreate(thread, NULL, shellCommandSubstitutionReaderMain, ctx) == 0;
#else
    /* A signal must not reach the shell's handlers on this thread, even as it starts. */
    sigset_t all_signals;
    sigset_t saved_signals;
    sigfillset(&all_signals);
    bool masked = pthread_sigmask(SIG_SETMASK, &all_signals, &saved_signals) == 0;
    int rc = vprocHostPthreadCreate(thread, NULL, shellCommandSubstitutionReaderMain, ctx);
    if (masked) {
        (void)pthread_sigmask(SIG_SETMASK, &saved_signals, NULL);
    }
    return rc == 0;
#endif
}

typedef struct {
    int *saved_stdout;
    bool *stdout_redirected;
#if defined(PSCAL_TARGET_IOS)
    VProc **active_vp;
    struct pscal_fd **saved_stdout_pscal;
    int *saved_slot_stdout;
#endif
    ShellCommandSubReadContext *reader;
} ShellCommandSubStdout;

/* Puts stdout back: the vproc's slot, or host fd 1 where there is no vproc. Lets go of the
 * saved copies too: on the way out of a cancelled job nothing else will, and one more
 * reference to a pipeline's write end means its reader never sees the end. */
static void shellCommandSubstitutionRestoreStdout(const ShellCommandSubStdout *state) {
    if (*state->stdout_redirected) {
        if (*state->saved_stdout >= 0) {
            vprocHostDup2(*state->saved_stdout, STDOUT_FILENO);
#if !defined(PSCAL_TARGET_IOS)
        } else {
            /* It was closed, and now has the pipe. */
            vprocHostClose(STDOUT_FILENO);
#endif
        }
#if defined(PSCAL_TARGET_IOS)
        if (*state->active_vp) {
            if (*state->saved_stdout_pscal) {
                (void)vprocAdoptPscalFd(*state->active_vp, STDOUT_FILENO, *state->saved_stdout_pscal);
            } else if (*state->saved_slot_stdout >= 0) {
                (void)vprocRestoreHostFd(*state->active_vp, STDOUT_FILENO, *state->saved_slot_stdout);
            } else {
                /* The slot was closed, and now has the pipe. */
                (void)vprocClose(*state->active_vp, STDOUT_FILENO);
            }
        }
#endif
        *state->stdout_redirected = false;
    }
#if defined(PSCAL_TARGET_IOS)
    if (*state->saved_stdout_pscal) {
        pscal_fd_close(*state->saved_stdout_pscal);
        *state->saved_stdout_pscal = NULL;
    }
    if (*state->saved_slot_stdout >= 0) {
        vprocHostClose(*state->saved_slot_stdout);
        *state->saved_slot_stdout = -1;
    }
#endif
    if (*state->saved_stdout >= 0) {
        vprocHostClose(*state->saved_stdout);
        *state->saved_stdout = -1;
    }
}

/* The shell's thread is being cancelled or is exiting, so it will not reach the join:
 * in the app a killed background body is cancelled, and exit() is pthread_exit. The
 * context is on the heap for this, and the reader cleans up after itself. */
static void shellCommandSubstitutionAbandon(void *arg) {
    const ShellCommandSubStdout *state = (const ShellCommandSubStdout *)arg;
    ShellCommandSubReadContext *ctx = state->reader;
    shellInvalidateVprocStreamForFd(STDOUT_FILENO);
    shellCommandSubstitutionRestoreStdout(state);
    __atomic_store_n(&ctx->abandoned, true, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->command_done, true, __ATOMIC_RELEASE);
}

/* `exec 3> f` in a substitution: the first copy of a descriptor is the one to go back to.
 * Returns false when this shell should keep the redirection after all. */
static bool shellCommandSubKeepExecBackups(ShellExecRedirBackup *backups, size_t count) {
    ShellCommandSubFrame *frame = gShellCommandSubFrame;
    if (!frame) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    /* The last stage of a pipeline runs on this thread under a vproc of its own. */
    if (frame->vp != vprocCurrent()) {
        return false;
    }
#endif
    for (size_t i = 0; i < count; ++i) {
        bool known = false;
        for (size_t j = 0; j < frame->exec_backup_count; ++j) {
            known = known || frame->exec_backups[j].target_fd == backups[i].target_fd;
        }
        if (!known && frame->exec_backup_count == frame->exec_backup_capacity) {
            size_t capacity = frame->exec_backup_capacity ? frame->exec_backup_capacity * 2 : 4;
            ShellExecRedirBackup *resized =
                (ShellExecRedirBackup *)realloc(frame->exec_backups, capacity * sizeof(ShellExecRedirBackup));
            if (!resized) {
                known = true;
            } else {
                frame->exec_backups = resized;
                frame->exec_backup_capacity = capacity;
            }
        }
        if (known) {
            ShellExecRedirBackup *single = (ShellExecRedirBackup *)malloc(sizeof(ShellExecRedirBackup));
            if (single) {
                *single = backups[i];
                shellFreeExecRedirBackups(single, 1);
            }
        } else {
            frame->exec_backups[frame->exec_backup_count++] = backups[i];
        }
    }
    free(backups);
    return true;
}

/* {name}> f in a substitution lasts as long as it does: under bash it was its own process. */
static void shellCommandSubKeepFdVar(int fd) {
    ShellCommandSubFrame *frame = gShellCommandSubFrame;
    if (!frame) {
        return;
    }
    for (size_t j = 0; j < frame->exec_backup_count; ++j) {
        if (frame->exec_backups[j].target_fd == fd) {
            return;
        }
    }
    if (frame->exec_backup_count == frame->exec_backup_capacity) {
        size_t capacity = frame->exec_backup_capacity ? frame->exec_backup_capacity * 2 : 4;
        ShellExecRedirBackup *resized =
            (ShellExecRedirBackup *)realloc(frame->exec_backups, capacity * sizeof(ShellExecRedirBackup));
        if (!resized) {
            return;
        }
        frame->exec_backups = resized;
        frame->exec_backup_capacity = capacity;
    }
    ShellExecRedirBackup backup;
    memset(&backup, 0, sizeof(backup));
    backup.target_fd = fd;
    backup.saved_fd = -1;
    backup.vproc_saved_fd = -1;
#if defined(PSCAL_TARGET_IOS)
    /* Only the slot: that number means nothing on the host. */
    backup.slot_only = frame->vp != NULL;
    backup.was_closed = frame->vp == NULL;
#else
    backup.was_closed = true;
#endif
    frame->exec_backups[frame->exec_backup_count++] = backup;
}

static void shellCommandSubRecordJob(const pid_t *pids, size_t count) {
    ShellCommandSubFrame *frame = gShellCommandSubFrame;
    if (!frame) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if (frame->job_pid_count == frame->job_pid_capacity) {
            size_t capacity = frame->job_pid_capacity ? frame->job_pid_capacity * 2 : 4;
            pid_t *resized = (pid_t *)realloc(frame->job_pids, capacity * sizeof(pid_t));
            if (!resized) {
                return;
            }
            frame->job_pids = resized;
            frame->job_pid_capacity = capacity;
        }
        frame->job_pids[frame->job_pid_count++] = pids[i];
    }
}

/* What the jobs of finished substitutions left behind. The job tables they were on went
 * with the substitution, and a subshell's children would not be this shell's to wait for
 * anyway, but here they are, and they would stay zombies. */
static PSCAL_THREAD_LOCAL pid_t *gShellCommandSubOrphans = NULL;
static PSCAL_THREAD_LOCAL size_t gShellCommandSubOrphanCount = 0;

static void shellCommandSubReapOrphans(void) {
    size_t kept = 0;
    for (size_t i = 0; i < gShellCommandSubOrphanCount; ++i) {
        int status = 0;
        pid_t res = vprocWaitPidShim(gShellCommandSubOrphans[i], &status, WNOHANG);
        if (res == 0 || (res < 0 && errno == EINTR)) {
            gShellCommandSubOrphans[kept++] = gShellCommandSubOrphans[i];
        }
    }
    gShellCommandSubOrphanCount = kept;
}

static void shellCommandSubAddOrphan(pid_t pid) {
    pid_t *resized = (pid_t *)realloc(gShellCommandSubOrphans, (gShellCommandSubOrphanCount + 1) * sizeof(pid_t));
    if (!resized) {
        return;
    }
    gShellCommandSubOrphans = resized;
    gShellCommandSubOrphans[gShellCommandSubOrphanCount++] = pid;
}

static void shellCommandSubAdoptJobs(ShellCommandSubFrame *frame) {
    for (size_t i = 0; i < frame->job_pid_count; ++i) {
        shellCommandSubAddOrphan(frame->job_pids[i]);
    }
    free(frame->job_pids);
    frame->job_pids = NULL;
    frame->job_pid_count = 0;
    frame->job_pid_capacity = 0;
    shellCommandSubReapOrphans();
}

#if defined(PSCAL_TARGET_IOS)
/* Reaping here is fine: nothing else can wait for them once the substitution's job table
 * is gone. A job this vproc cannot wait for counts as ended, which is what the read did
 * before it waited for any job. So does a stopped one: nothing here will resume it. */
static bool shellCommandSubJobsRunning(ShellCommandSubFrame *frame) {
    size_t kept = 0;
    for (size_t i = 0; i < frame->job_pid_count; ++i) {
        int status = 0;
        pid_t res = vprocWaitPidShim(frame->job_pids[i], &status, WNOHANG | WUNTRACED);
        if (res == 0 || (res < 0 && errno == EINTR)) {
            frame->job_pids[kept++] = frame->job_pids[i];
        } else if (res > 0 && WIFSTOPPED(status)) {
            shellCommandSubAddOrphan(frame->job_pids[i]);
        }
    }
    frame->job_pid_count = kept;
    return kept > 0;
}

/* An interrupt waits for this shell, or, at a host's terminal, for the process, where SIGINT
 * stays blocked. That one is taken here, or the next tool's catcher would find it. */
static bool shellCommandSubInterruptPending(void) {
    sigset_t pending;
    if (shellRuntimeInterruptPending()) {
        return true;
    }
    if ((sigpending)(&pending) == 0 && sigismember(&pending, SIGINT)) {
        sigset_t only;
        int signo = 0;
        sigemptyset(&only);
        sigaddset(&only, SIGINT);
        (void)sigwait(&only, &signo);
        return true;
    }
    return false;
}
#else
/* A forked child goes on as a subshell. What the substitutions around it saved is not
 * its own: holding on to a copy of a pipe's write end would keep the reader from seeing
 * its end of file. */
static void shellCommandSubForgetFrames(void) {
    for (ShellCommandSubFrame *frame = gShellCommandSubFrame; frame; frame = frame->outer) {
        if (frame->read_fd >= 0) {
            close(frame->read_fd);
        }
        if (frame->saved_stdout >= 0) {
            close(frame->saved_stdout);
        }
        for (size_t i = 0; i < frame->exec_backup_count; ++i) {
            if (frame->exec_backups[i].saved_valid && frame->exec_backups[i].saved_fd >= 0) {
                close(frame->exec_backups[i].saved_fd);
            }
        }
    }
    gShellCommandSubFrame = NULL;
    gShellCommandSubOrphanCount = 0;
}

/* Moves one end of the pipe up to where the saved stdout lives. False if there is no
 * room, with the end left where it was. */
static bool shellCommandSubMoveFdHigh(int *fd) {
    int high = fcntl(*fd, F_DUPFD_CLOEXEC, SHELL_OWN_FD_MIN);
    if (high < 0) {
        high = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
    }
    if (high < 0) {
        return false;
    }
    vprocHostClose(*fd);
    *fd = high;
    return true;
}
#endif

/* A pipe holds only so much, and nothing reads it until this returns. A bigger body
 * goes in an unlinked file. Returns a descriptor to read it from, or -1. */
static int shellOpenHereBody(const char *body, size_t length, bool append_newline) {
    size_t total = length + (append_newline ? 1 : 0);
    if (total <= 4096) {
        int pipefd[2];
        if (pipe(pipefd) != 0) {
            return -1;
        }
        ssize_t written = length > 0 ? write(pipefd[1], body, length) : 0;
        if (written == (ssize_t)length && append_newline) {
            written = write(pipefd[1], "\n", 1);
        }
        close(pipefd[1]);
        if (written < 0) {
            close(pipefd[0]);
            return -1;
        }
        return pipefd[0];
    }
    const char *dir = shellSafeGetenv("TMPDIR");
    char path[PATH_MAX];
    static atomic_uint counter;
    snprintf(path, sizeof(path), "%s/.exsh-here-%d-%u", (dir && *dir) ? dir : "/tmp", (int)getpid(),
             atomic_fetch_add(&counter, 1));
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return -1;
    }
    unlink(path);
    const char *cursor = body;
    size_t remaining = length;
    while (remaining > 0) {
        ssize_t written = write(fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        cursor += written;
        remaining -= (size_t)written;
    }
    if (append_newline && write(fd, "\n", 1) != 1) {
        close(fd);
        return -1;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static bool shellRuntimeSignalEndsCommand(void);

/* As under bash it gives nothing then, and says why. */
static void shellNoPipeForSubstitution(void) {
    shellReportRecoverableError(gShellCurrentVm, true, "cannot make pipe for command substitution: %s", strerror(errno));
}

static char *shellRunCommandSubstitution(const char *command) {
    if (pscalStackLacks(SHELL_CALL_ROOM)) {
        size_t level = 0;
        for (const ShellCommandSubFrame *around = gShellCommandSubFrame; around; around = around->outer) {
            level++;
        }
        shellCallTooDeep(gShellCurrentVm, "command substitution", "substitution", level);
        return strdup("");
    }
    const char *source = command ? command : "";
    bool capture_pushed = shellCaptureStackPush(NULL, source, NULL, 0, false);

    char *result = NULL;
    size_t result_length = 0;

    ShellCommandSubReadContext *reader = NULL;
    pthread_t reader_thread;
    bool reader_started = false;

    int pipes[2] = {-1, -1};
    int saved_stdout = -1;
    bool stdout_was_closed = false;
    bool stdout_redirected = false;
#if defined(PSCAL_TARGET_IOS)
    VProc *active_vp = NULL;
    struct pscal_fd *saved_stdout_pscal = NULL;
    int saved_slot_stdout = -1;
#endif
    ShellCommandSubFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.read_fd = -1;
    frame.saved_stdout = -1;

    ShellRunOptions opts;
    ShellSymbolTableScope table_scope;
    bool scope_pushed = false;
    bool exit_requested = false;
    int status = EXIT_FAILURE;
    bool can_run = true;
    bool local_scope_pushed = false;
    bool previous_local_scope_flag = gShellRuntime.local_scope_active;
    bool previous_pipeline_flag = gShellRuntime.pipeline_subshell_active;
    PscalEnvSnapshot env_snapshot = {0};
    ShellExportFlags *export_snapshot = NULL;
    ShellVariableAttribute *outer_attributes = NULL;
    size_t outer_attribute_count = 0;
    const ShellWordContext outer_word = gShellWordContext;
    bool runtime_state_overridden = false;
    bool saved_exit_requested = gShellExitRequested;
    bool saved_expansion_failed = gShellExpansionFailed;
    bool saved_return_pending = gShellReturnPending;
    bool saved_break_requested = gShellRuntime.break_requested;
    int saved_break_levels = gShellRuntime.break_requested_levels;
    bool saved_continue_requested = gShellRuntime.continue_requested;
    int saved_continue_levels = gShellRuntime.continue_requested_levels;
    bool saved_errexit_enabled = gShellRuntime.errexit_enabled;
    bool saved_errexit_pending = gShellRuntime.errexit_pending;
    bool saved_errexit_defer_active = gShellRuntime.errexit_defer_active;
    VM *saved_vm = gShellCurrentVm;
    bool saved_vm_exit = saved_vm ? saved_vm->exit_requested : false;
    bool saved_vm_abort = saved_vm ? saved_vm->abort_requested : false;
    const char *saved_vm_builtin = saved_vm ? saved_vm->current_builtin_name : NULL;

    /* Each one runs: `a=$(date) b=$(date)` or `echo $(next) $(next)` has the same text twice, and
     * what it gives need not be the same. */

    reader = (ShellCommandSubReadContext *)calloc(1, sizeof(*reader));
    if (!reader) {
        result = strdup("");
        result_length = 0;
        goto substitution_finish;
    }
    reader->fd = -1;

    /* Unowned: the reader may still be on the read end when a vproc is destroyed,
     * and it must not find that number closed and handed to someone else. */
    if (vprocHostPipeUnowned(pipes) != 0) {
        shellNoPipeForSubstitution();
        result = strdup("");
        result_length = 0;
        goto substitution_finish;
    }

    ShellCommandSubStdout stdout_state = {
        .saved_stdout = &saved_stdout,
        .stdout_redirected = &stdout_redirected,
#if defined(PSCAL_TARGET_IOS)
        .active_vp = &active_vp,
        .saved_stdout_pscal = &saved_stdout_pscal,
        .saved_slot_stdout = &saved_slot_stdout,
#endif
        .reader = reader,
    };

#if defined(PSCAL_TARGET_IOS)
    /* A vproc has a stdout of its own, so only that moves. Host fd 1 is the whole process's:
     * a job's substitution moving it reached every other thread, and a pipeline that dup'd it
     * in that window put it back later, on a pipe long dead. */
    active_vp = vprocCurrent();
    if (active_vp) {
        saved_stdout_pscal = vprocGetPscalFd(active_vp, STDOUT_FILENO);
        /* Slot 1 is not host fd 1: `( ... ) > f` moves only the slot. */
        int translated = vprocTranslateFd(active_vp, STDOUT_FILENO);
        if (translated >= 0) {
            saved_slot_stdout = vprocHostDup(translated);
            if (saved_slot_stdout < 0) {
                shellNoPipeForSubstitution();
                vprocHostClose(pipes[0]);
                vprocHostClose(pipes[1]);
                pipes[0] = pipes[1] = -1;
                result = strdup("");
                result_length = 0;
                goto substitution_finish;
            }
        }
    } else
#endif
    {
#if defined(PSCAL_TARGET_IOS)
        saved_stdout = vprocHostDup(STDOUT_FILENO);
#else
        /* The command shares this process's descriptors: `cmd 3> f` or `exec 3> f` would
         * replace a low number while the reader is on it. On iOS those numbers are vproc
         * slots, and nothing there is ever exec'd. The pipe moves first because a closed
         * stdout gave it that very number, which would pass for the stdout to put back. */
        if (shellCommandSubMoveFdHigh(&pipes[0]) && shellCommandSubMoveFdHigh(&pipes[1])) {
            /* Out of reach of `exec 4> f` in the command, and of anything it starts: a job
             * with its output elsewhere must not keep the outer stdout open. */
            saved_stdout = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, SHELL_OWN_FD_MIN);
            if (saved_stdout < 0) {
                saved_stdout = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
            }
            stdout_was_closed = saved_stdout < 0 && errno == EBADF;
        }
#endif
        if (saved_stdout < 0 && !stdout_was_closed) {
            shellNoPipeForSubstitution();
            vprocHostClose(pipes[0]);
            vprocHostClose(pipes[1]);
            pipes[0] = pipes[1] = -1;
            result = strdup("");
            result_length = 0;
            goto substitution_finish;
        }
    }

    int redirected;
#if defined(PSCAL_TARGET_IOS)
    if (active_vp) {
        redirected = vprocRestoreHostFd(active_vp, STDOUT_FILENO, pipes[1]);
    } else
#endif
    {
        redirected = vprocHostDup2(pipes[1], STDOUT_FILENO);
    }
    stdout_redirected = true;
    if (redirected < 0) {
        int err = errno;
        shellCommandSubstitutionRestoreStdout(&stdout_state);
        vprocHostClose(pipes[0]);
        vprocHostClose(pipes[1]);
        pipes[0] = pipes[1] = -1;
        fprintf(stderr, "exsh: command substitution: failed to redirect stdout: %s\n", strerror(err));
        result = strdup("");
        result_length = 0;
        goto substitution_finish;
    }

#if defined(PSCAL_TARGET_IOS)
    const uint64_t write_end = vprocHostPipeEnd(pipes[1]);
#endif
    vprocHostClose(pipes[1]);
    pipes[1] = -1;

    /* The read end is in reader->fd alone from here on, and closed once, after the
     * join. Leaving the number in pipes[0] too made the cleanup below close it a
     * second time, and a thread that opened an fd in between got its fd
     * closed under it: a pool worker's first Delay creates the SIGINT
     * self-pipe lazily, lands on the just-freed number, loses its read end,
     * and from then on pscalRuntimeConsumeSigint() drains the next
     * substitution's pipe, which reuses that number
     * (thread_worker_reuse.exsh: "WaitForThread: expected thread id"). */
    reader->fd = pipes[0];
    pipes[0] = -1;
#if !defined(PSCAL_TARGET_IOS)
    reader->wait_for_eof = true;
#endif
    reader_started = shellCommandSubstitutionStartReader(reader, &reader_thread);

    pthread_cleanup_push(shellCommandSubstitutionAbandon, &stdout_state);

    frame.outer = gShellCommandSubFrame;
    frame.read_fd = reader->fd;
    frame.saved_stdout = saved_stdout;
#if defined(PSCAL_TARGET_IOS)
    frame.vp = vprocCurrent();
#endif
    gShellCommandSubFrame = &frame;

    memset(&opts, 0, sizeof(opts));
    opts.no_cache = 1;
    opts.quiet = true;
    opts.suppress_warnings = true;
    opts.exit_on_signal = shellRuntimeExitOnSignal();
    const char *frontend_path = shellRuntimeGetArg0();
    opts.frontend_path = frontend_path ? frontend_path : "exsh";

    exit_requested = false;
    status = EXIT_FAILURE;

    shellSymbolTableScopeInit(&table_scope);
    scope_pushed = shellSymbolTableScopePush(&table_scope);
    if (!scope_pushed && !shellSymbolTableScopeIsActive()) {
        fprintf(stderr, "shell: failed to allocate symbol tables.\n");
    }

    can_run = scope_pushed || shellSymbolTableScopeIsActive();
    if (can_run) {
        if (!shellLocalScopePush()) {
            fprintf(stderr, "shell: command substitution: failed to allocate local scope.\n");
            can_run = false;
        } else {
            local_scope_pushed = true;
            gShellRuntime.local_scope_active = true;
            gShellRuntime.pipeline_subshell_active = true;
        }
    }

    if (can_run) {
        /* Command substitution must not leak flow-control state into caller. */
        gShellExitRequested = false;
        gShellRuntime.break_requested = false;
        gShellRuntime.break_requested_levels = 0;
        gShellRuntime.continue_requested = false;
        gShellRuntime.continue_requested_levels = 0;
        gShellRuntime.errexit_pending = false;
        gShellRuntime.errexit_defer_active = false;
        /* As in bash, -e is off in here: `set -e; x=$(false; echo ok)` assigns ok. */
        if (!shellRuntimePosixMode() && !shellShoptOptionEnabled("inherit_errexit")) {
            gShellRuntime.errexit_enabled = false;
        }
        if (saved_vm) {
            saved_vm->exit_requested = false;
            saved_vm->abort_requested = false;
            saved_vm->current_builtin_name = NULL;
        }
        runtime_state_overridden = true;
        (void)pscalEnvSnapshotTake(&env_snapshot);
        export_snapshot = shellExportFlagsSnapshot();
        (void)shellVariableAttributesCopy(&outer_attributes, &outer_attribute_count);
        memset(&gShellWordContext, 0, sizeof(gShellWordContext));
        ShellCwdScope cwd_scope;
        shellCwdScopeEnter(&cwd_scope);
        opts.first_line = gShellCurrentCommandLine;
        opts.inherit_locals = true;
        opts.is_substitution = true;
        ShellSubstitutionSignals saved_signals = shellSubstitutionSignalsEnter();
        /* Its copy of a job is only to look at: what has ended is known from here. Under bash this
         * is a fork, which is when what `wait` has used goes. */
        if (gShellJobCount > 0) {
            shellCollectJobs();
        }
        shellFinishedJobsForgetWaited();
        size_t saved_loops_around = gShellRuntime.loops_around;
        gShellRuntime.loops_around += gShellLoopStackSize - gShellCallersLoops;
        gShellRuntime.trace_level++;
        const int subshell_level = gShellRuntime.subshell_level++;
        status = shellRunSource(source, "<command-substitution>", &opts, &exit_requested);
        gShellRuntime.subshell_level = subshell_level;
        gShellRuntime.trace_level--;
        gShellRuntime.loops_around = saved_loops_around;
        shellSubstitutionSignalsLeave(&saved_signals);
        shellCwdScopeLeave(&cwd_scope);
    }

    if (scope_pushed) {
        shellSymbolTableScopePop(&table_scope);
    }

    if (local_scope_pushed) {
        shellLocalScopePop();
    }
    gShellRuntime.local_scope_active = previous_local_scope_flag;
    gShellRuntime.pipeline_subshell_active = previous_pipeline_flag;
    if (runtime_state_overridden) {
        /* ${x:?} in there ended that shell, not this one. */
        gShellExpansionFailed = saved_expansion_failed;
        gShellReturnPending = saved_return_pending;
        gShellExitRequested = saved_exit_requested;
        gShellRuntime.break_requested = saved_break_requested;
        gShellRuntime.break_requested_levels = saved_break_levels;
        gShellRuntime.continue_requested = saved_continue_requested;
        gShellRuntime.continue_requested_levels = saved_continue_levels;
        gShellRuntime.errexit_enabled = saved_errexit_enabled;
        gShellRuntime.errexit_pending = saved_errexit_pending;
        gShellRuntime.errexit_defer_active = saved_errexit_defer_active;
        if (saved_vm) {
            saved_vm->exit_requested = saved_vm_exit;
            saved_vm->abort_requested = saved_vm_abort;
            saved_vm->current_builtin_name = saved_vm_builtin;
        }
    }

    shellFlushStandardStreams();
    gShellCommandSubFrame = frame.outer;
    /* Its `exec 3> f` ends here, as a subshell's would. Left open, a copy of the write
     * end would keep the reader waiting on this very thread. */
    shellRestoreExecRedirections(frame.exec_backups, frame.exec_backup_count);
    shellFreeExecRedirBackups(frame.exec_backups, frame.exec_backup_count);
    frame.exec_backups = NULL;
    frame.exec_backup_count = 0;
    /* On iOS this thread's stdout stream has its own copy of the write end, which
     * would stay open until stdout is next used: no end of file for the reader. */
    shellInvalidateVprocStreamForFd(STDOUT_FILENO);

    shellCommandSubstitutionRestoreStdout(&stdout_state);

#if !defined(PSCAL_TARGET_IOS)
    reader->stop_on_sigint = shellRuntimeGetSignalTrapAction(SIGINT) != SHELL_TRAP_ACTION_COMMAND;
    reader->stop_on_sigquit = shellRuntimeGetSignalTrapAction(SIGQUIT) != SHELL_TRAP_ACTION_COMMAND;
#else
    __atomic_store_n(&reader->wait_for_eof, true, __ATOMIC_RELEASE);
#endif
    __atomic_store_n(&reader->command_done, true, __ATOMIC_RELEASE);
#if defined(PSCAL_TARGET_IOS)
    /* The end of file comes when the last copy of the write end is closed. Whoever has one may still write: a job
     * started in there, one that a subshell in there left behind, the command of a >(...). */
    if (reader_started) {
        while (!__atomic_load_n(&reader->finished, __ATOMIC_ACQUIRE) &&
               (shellCommandSubJobsRunning(&frame) || vprocOthersHoldPipeEnd(write_end)) &&
               !shellCommandSubInterruptPending()) {
            usleep(2000);
        }
    }
    __atomic_store_n(&reader->wait_for_eof, false, __ATOMIC_RELEASE);
#endif
    if (reader_started) {
        pthread_join(reader_thread, NULL);
    } else {
        /* No thread to be had, so what the command wrote is what fit in the pipe. */
        shellCommandSubstitutionDrain(reader);
    }

    pthread_cleanup_pop(0);
    shellCommandSubAdoptJobs(&frame);

    if (reader->fd >= 0) {
        vprocHostClose(reader->fd);
        reader->fd = -1;
    }
    if (pipes[0] >= 0) {
        vprocHostClose(pipes[0]);
        pipes[0] = -1;
    }

    /* shellRunSource ran in its own runtime context, so this is the only place its
     * status survives: reading the last status here would find this shell's own. */
    int final_status = status;
    if (!shellRuntimeSignalEndsCommand()) { /* or the trap for EXIT finds $? as it was */
        shellUpdateStatus(final_status);
    }

    if (!reader->buffer) {
        result = strdup("");
        result_length = 0;
        goto substitution_finish;
    }

    char *output = reader->buffer;
    size_t length = reader->length;
    if (memchr(output, '\0', length)) {
        shellReportRecoverableError(gShellCurrentVm, true,
                                    "warning: command substitution: ignored null byte in input");
        size_t kept = 0;
        for (size_t i = 0; i < length; ++i) {
            if (output[i]) {
                output[kept++] = output[i];
            }
        }
        length = kept;
        output[length] = '\0';
    }
    while (length > 0 && output[length - 1] == '\n') {
        output[--length] = '\0';
    }
    result = output;
    result_length = length;

substitution_finish:
    gShellRuntime.command_substitutions_run++;
#if defined(PSCAL_TARGET_IOS)
    if (saved_stdout_pscal) {
        pscal_fd_close(saved_stdout_pscal);
        saved_stdout_pscal = NULL;
    }
#endif
    if (reader && reader->error && !exit_requested) {
        shellUpdateStatus(reader->error);
    }
    free(reader);
    /* Found again here: a substitution inside this one may have moved the stack, and keeping the
     * pointer from before wrote into freed memory from five levels down. */
    ShellScalarCaptureFrame *capture_frame = capture_pushed ? shellCaptureStackTop() : NULL;
    if (capture_frame) {
        capture_frame->entry = NULL;
        capture_frame->from_cache = false;
        if (capture_frame->capture) {
            free(capture_frame->capture);
            capture_frame->capture = NULL;
        }
        if (result) {
            capture_frame->capture = strdup(result);
            if (capture_frame->capture) {
                capture_frame->capture_length = result_length;
            } else {
                capture_frame->capture_length = 0;
            }
        } else {
            capture_frame->capture_length = 0;
        }
    }

    if (capture_pushed) {
        shellCaptureStackPop();
    }

    (void)pscalEnvSnapshotRestore(&env_snapshot);
    shellExportFlagsRestore(export_snapshot);
    if (runtime_state_overridden) {
        shellVariableAttributesFree(gShellVariableAttributes, gShellVariableAttributeCount);
        gShellVariableAttributes = outer_attributes;
        gShellVariableAttributeCount = outer_attribute_count;
        gShellWordContext = outer_word;
    }

    if (shellRuntimeSignalEndsCommand()) {
        gShellExpansionFailed = true;
        shellRuntimeProcessPendingSignals();
    }

    if (!result) {
        result = strdup("");
    }
    return result;
}

static bool shellBufferEnsure(char **buffer, size_t *length, size_t *capacity, size_t extra) {
    if (!buffer || !length || !capacity) {
        return false;
    }
    size_t needed = *length + extra + 1; // +1 for null terminator
    if (*capacity == 0 && *buffer != NULL) {
        /* If the caller passed a non-owned or stale pointer with no capacity
         * metadata, reset to NULL so we allocate fresh storage rather than
         * reallocating an invalid pointer. */
        *buffer = NULL;
    }
    if (needed <= *capacity) {
        return true;
    }
    size_t new_capacity = *capacity ? *capacity : 32;
    while (needed > new_capacity) {
        if (new_capacity > SIZE_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }
    char *new_buffer = (char *)realloc(*buffer, new_capacity);
    if (!new_buffer) {
        return false;
    }
    *buffer = new_buffer;
    *capacity = new_capacity;
    return true;
}

static void shellDisposeCompiledFunction(ShellCompiledFunction *fn) {
    if (!fn) {
        return;
    }
    freeBytecodeChunk(&fn->chunk);
    free(fn);
}

static ShellFunctionEntry *shellFindFunctionEntryUnlocked(const char *name) {
    if (!name) {
        return NULL;
    }
    ShellFunctionEntry *functions = gShellFunctions;
    const size_t count = gShellFunctionCount;
    NameIndex *index = &gShellFunctionIndex;
    if ((size_t)index->count != count) {
        nameIndexFree(index);
        for (size_t i = 0; i < count; ++i) {
            if (!nameIndexAdd(index, functions[i].name, strlen(functions[i].name))) {
                nameIndexFree(index);
                break;
            }
        }
    }
    if ((size_t)index->count == count) {
        for (int i = nameIndexNewest(index, name, strlen(name)); i >= 0; i = nameIndexOlder(index, i)) {
            if (strcmp(functions[i].name, name) == 0) return &functions[i];
        }
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(functions[i].name, name) == 0) return &functions[i];
    }
    return NULL;
}

static bool shellFunctionIsDefined(const char *name) {
    bool defined = false;
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    defined = (entry && entry->compiled);
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return defined;
}

static bool shellFunctionIsTraced(const char *name) {
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    bool traced = entry && entry->traced;
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return traced;
}

/* A copy: the table can change on another thread. */
static char *shellFunctionSourceCopy(const char *name) {
    char *source = NULL;
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    if (entry && entry->source) {
        source = strdup(entry->source);
    }
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return source;
}

static ShellCompiledFunction *shellFindCompiledFunction(const char *name) {
    ShellCompiledFunction *compiled = NULL;
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    if (entry) {
        compiled = entry->compiled;
    }
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return compiled;
}

typedef struct {
    bool known;
    bool traced;
    bool exported;
    bool readonly;
    int line;
    char *source; /* these two are the caller's to free */
    char *text;
} ShellFunctionLook;

/* A copy, as another thread may take the function away. */
static ShellFunctionLook shellFunctionLookUp(const char *name) {
    ShellFunctionLook look = {0};
    pthread_mutex_lock(&gShellFunctionTableMutex);
    const ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    if (entry) {
        look = (ShellFunctionLook){true, entry->traced, entry->exported, entry->readonly, entry->line,
                                   entry->source ? strdup(entry->source) : NULL, entry->text ? strdup(entry->text) : NULL};
    }
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return look;
}

static void shellFunctionLookFree(ShellFunctionLook *look) {
    free(look->source);
    free(look->text);
    memset(look, 0, sizeof(*look));
}

static int shellFunctionLine(const char *name) {
    pthread_mutex_lock(&gShellFunctionTableMutex);
    const ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    const int line = entry ? entry->line : 0;
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return line;
}

static bool shellFunctionIsReadonly(const char *name) {
    pthread_mutex_lock(&gShellFunctionTableMutex);
    const ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    const bool is_readonly = entry && entry->readonly;
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return is_readonly;
}

/* An exported function is passed on as the variable BASH_FUNC_name%%, whose text defines it. */
static char *shellFunctionEnvironmentName(const char *name) {
    char *variable = NULL;
    return asprintf(&variable, "BASH_FUNC_%s%%%%", name) < 0 ? NULL : variable;
}

static void shellFunctionPutInEnvironment(const char *name) {
    ShellFunctionLook look = shellFunctionLookUp(name);
    char *variable = shellFunctionEnvironmentName(name);
    char *value = NULL;
    if (variable && look.exported && look.text && asprintf(&value, "() %s", look.text) >= 0) {
        pscalEnvSet(variable, value);
        free(value);
    } else if (variable) {
        pscalEnvUnset(variable);
    }
    free(variable);
    shellFunctionLookFree(&look);
}

/* The body stays allocated: another shell session may still be running it. */
static void shellRemoveFunction(const char *name) {
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    const bool exported = entry && entry->exported;
    if (entry) {
        free(entry->name);
        free(entry->parameter_metadata);
        free(entry->source);
        free(entry->text);
        size_t index = (size_t)(entry - gShellFunctions);
        memmove(entry, entry + 1, (gShellFunctionCount - index - 1) * sizeof(ShellFunctionEntry));
        gShellFunctionCount--;
        nameIndexFree(&gShellFunctionIndex);
        gShellFunctionChanges++;
    }
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    if (exported) {
        shellFunctionPutInEnvironment(name);
    }
}

static bool shellStoreFunction(const char *name, const char *param_meta, ShellCompiledFunction *compiled, const char *text,
                               int line) {
    if (!name || !compiled) {
        return false;
    }
    char *name_copy = strdup(name);
    char *meta_copy = NULL;
    if (!name_copy) {
        return false;
    }
    if (param_meta && *param_meta) {
        meta_copy = strdup(param_meta);
        if (!meta_copy) {
            free(name_copy);
            return false;
        }
    }
    /* Where the definition ran, not where the name is first called from. */
    char *source_copy = strdup(shellRuntimeCurrentSourceName());
    char *text_copy = strdup(text);
    shellNoteCommandTextUse(text);
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *existing = shellFindFunctionEntryUnlocked(name);
    if (existing) {
        /* Another shell session may still be executing the old body. */
        free(existing->name);
        free(existing->parameter_metadata);
        free(existing->source);
        existing->name = name_copy;
        existing->parameter_metadata = meta_copy;
        existing->compiled = compiled;
        existing->source = source_copy;
        existing->line = line;
        free(existing->text);
        existing->text = text_copy;
        const bool exported = existing->exported;
        gShellFunctionChanges++;
        pthread_mutex_unlock(&gShellFunctionTableMutex);
        if (exported) {
            shellFunctionPutInEnvironment(name);
        }
        return true;
    }
    ShellFunctionEntry *entries = realloc(gShellFunctions, sizeof(ShellFunctionEntry) * (gShellFunctionCount + 1));
    if (!entries) {
        pthread_mutex_unlock(&gShellFunctionTableMutex);
        free(name_copy);
        free(meta_copy);
        free(source_copy);
        free(text_copy);
        return false;
    }
    gShellFunctions = entries;
    ShellFunctionEntry *entry = &gShellFunctions[gShellFunctionCount++];
    memset(entry, 0, sizeof(*entry));
    entry->name = name_copy;
    if ((size_t)gShellFunctionIndex.count + 1 == gShellFunctionCount) {
        (void)nameIndexAdd(&gShellFunctionIndex, name_copy, strlen(name_copy)); /* Without memory: made anew when asked */
    }
    entry->parameter_metadata = meta_copy;
    entry->compiled = compiled;
    entry->source = source_copy;
    entry->line = line;
    entry->text = text_copy;
    gShellFunctionChanges++;
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    return true;
}

static bool shellCommandAppendArgOwned(ShellCommand *cmd, char *value) {
    if (!cmd || !value) {
        free(value);
        return false;
    }
    char **new_argv = realloc(cmd->argv, sizeof(char*) * (cmd->argc + 2));
    if (!new_argv) {
        free(value);
        return false;
    }
    cmd->argv = new_argv;
    cmd->argv[cmd->argc] = value;
    cmd->argc++;
    cmd->argv[cmd->argc] = NULL;
    return true;
}

static void shellRewriteDoubleBracketTest(ShellCommand *cmd) {
    if (!cmd || cmd->argc < 2 || !cmd->argv) {
        return;
    }
    char *first = cmd->argv[0];
    if (!first || strcmp(first, "[[") != 0) {
        return;
    }
    size_t last_index = cmd->argc - 1;
    char *last = cmd->argv[last_index];
    if (!last || strcmp(last, "]]") != 0) {
        return;
    }

    free(last);
    cmd->argv[last_index] = NULL;
    cmd->argc = last_index;

    if (cmd->argv) {
        cmd->argv[cmd->argc] = NULL;
    }

    char *replacement = strdup("__shell_double_bracket");
    if (replacement) {
        free(first);
        cmd->argv[0] = replacement;
    }

}

static bool shellCommandAppendAssignmentOwned(ShellCommand *cmd, char *value, bool is_array_literal) {
    if (!cmd || !value) {
        free(value);
        return false;
    }
    ShellAssignmentEntry *entries =
        (ShellAssignmentEntry *)realloc(cmd->assignments,
                                        sizeof(ShellAssignmentEntry) * (cmd->assignment_count + 1));
    if (!entries) {
        free(value);
        return false;
    }
    cmd->assignments = entries;
    cmd->assignments[cmd->assignment_count].text = value;
    cmd->assignments[cmd->assignment_count].is_array_literal = is_array_literal;
    cmd->assignments[cmd->assignment_count].is_element = false;
    cmd->assignments[cmd->assignment_count].adds_elements = false;
    cmd->assignments[cmd->assignment_count].key_len = 0;
    cmd->assignments[cmd->assignment_count].shown = NULL;
    cmd->assignment_count++;
    return true;
}

/* The key is NULL unless the entry names an element. The caller frees both. */
static bool shellAssignmentEntrySplit(const ShellAssignmentEntry *entry, char **out_name, char **out_key,
                                      const char **out_value) {
    *out_key = NULL;
    if (!entry->is_element) {
        return shellParseAssignment(entry->text, out_name, out_value);
    }
    size_t name_len = strcspn(entry->text, "[");
    *out_name = strndup(entry->text, name_len);
    *out_key = strndup(entry->text + name_len + 1, entry->key_len);
    *out_value = entry->text + name_len + 1 + entry->key_len + 2;
    if (*out_name && *out_key) {
        return true;
    }
    free(*out_name);
    free(*out_key);
    *out_name = NULL;
    *out_key = NULL;
    return false;
}

static bool shellLooksLikeAssignment(const char *text) {
    if (!text) {
        return false;
    }
    char *name = NULL;
    bool ok = shellParseAssignment(text, &name, NULL);
    free(name);
    return ok;
}

static bool shellParseAssignment(const char *assignment, char **out_name, const char **out_value) {
    if (out_name) {
        *out_name = NULL;
    }
    if (out_value) {
        *out_value = NULL;
    }
    if (!assignment) {
        return false;
    }
    const char *eq = strchr(assignment, '=');
    if (!eq || eq == assignment) {
        return false;
    }
    size_t name_len = (size_t)(eq - assignment);
    bool in_brackets = false;
    size_t prefix_len = 0;
    if (!consumeShellIdentifier(assignment, name_len, &prefix_len, false)) {
        return false;
    }
    for (size_t i = prefix_len; i < name_len; ++i) {
        unsigned char ch = (unsigned char)assignment[i];
        if (in_brackets) {
            if (ch == ']') {
                in_brackets = false;
            }
            continue;
        }
        if (ch == '[') {
            in_brackets = true;
            continue;
        }
        if (ch != '[') {
            return false;
        }
    }
    if (in_brackets) {
        return false;
    }
    char *name = (char *)malloc(name_len + 1);
    if (!name) {
        return false;
    }
    memcpy(name, assignment, name_len);
    name[name_len] = '\0';
    if (out_name) {
        *out_name = name;
    } else {
        free(name);
    }
    if (out_value) {
        *out_value = eq + 1;
    }
    return true;
}

static bool shellApplyAssignmentsPermanently(const ShellCommand *cmd,
                                             const char **out_failed_assignment,
                                             bool *out_invalid_assignment) {
    if (out_failed_assignment) {
        *out_failed_assignment = NULL;
    }
    if (out_invalid_assignment) {
        *out_invalid_assignment = false;
    }
    if (!cmd) {
        return true;
    }
    gShellExpansionFailed = false;
    for (size_t i = 0; i < cmd->assignment_count; ++i) {
        const ShellAssignmentEntry *entry = &cmd->assignments[i];
        const char *assignment = entry->text;
        char *name = NULL;
        char *key = NULL;
        const char *value = NULL;
        if (!shellAssignmentEntrySplit(entry, &name, &key, &value)) {
            if (out_failed_assignment) {
                *out_failed_assignment = assignment;
            }
            if (out_invalid_assignment) {
                *out_invalid_assignment = true;
            }
            free(name);
            return false;
        }
        if (!key && !entry->is_array_literal && shellHandleSpecialAssignment(name, value)) {
            free(name);
            continue;
        }
        char *attributed = entry->is_array_literal ? NULL : shellApplyVariableAttributes(name, value);
        if (gShellExpansionFailed) {
            /* Its arithmetic failed: this one and those after it are not assigned. */
            free(attributed);
            free(name);
            free(key);
            return true;
        }
        const char *assigned = attributed ? attributed : value;
        bool set_ok = key                    ? shellArrayRegistrySetElement(name, key, assigned)
                      : entry->adds_elements ? shellArrayAddElements(name, assigned)
                                             : shellAssignVariable(name, assigned, entry->is_array_literal);
        free(attributed);
        free(key);
        if (!set_ok) {
            if (out_failed_assignment) {
                *out_failed_assignment = assignment;
            }
            free(name);
            return false;
        }
        free(name);
    }
    return true;
}

static void shellRestoreAssignments(ShellAssignmentBackup *backups, size_t count) {
    if (!backups) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        ShellAssignmentBackup *backup = &backups[i];
        if (!backup->name) {
            continue;
        }
        if (backup->is_seconds) {
            (void)shellHandleSpecialAssignment(backup->name, backup->previous_value);
        } else if (backup->had_previous) {
            if (backup->previous_was_keyed && !shellArrayIsKeyed(shellArrayRegistryFindConst(backup->name))) {
                /* m=x cmd, with m a map. */
                ShellLocalVariable *local = shellLocalScopeFind(backup->name);
                if (local) {
                    local->is_associative = local->is_array_literal = true;
                }
                shellArrayRegistryInitializeAssociative(backup->name);
            }
            shellSetTrackedVariable(backup->name, backup->previous_value, backup->previous_was_array);
            shellVariableSetExported(backup->name, backup->was_exported);
            if (backup->previous_no_value) {
                ShellLocalVariable *local = shellLocalScopeFind(backup->name);
                if (local) {
                    local->no_value = true;
                }
            }
        } else {
            shellUnsetTrackedVariable(backup->name);
            if (backup->was_pending_export) {
                shellExportMarkExported(backup->name);
            }
        }
        if (backup->was_declared) {
            shellVariableSetAttribute(backup->name, SHELL_VAR_ATTR_DECLARED, 0);
        }
        free(backup->name);
        free(backup->previous_value);
    }
    free(backups);
}

/* A name that is readonly keeps its value and the rest go ahead, command included. Bash's
 * error report ends the shell under set -e, whatever the command is part of. */
static void shellReportReadonly(const char *name) {
    runtimeError(gShellCurrentVm, "%s: readonly variable", name);
    if (gShellRuntime.errexit_enabled) {
        shellRuntimeSetLastStatus(gShellRuntime.last_status ? gShellRuntime.last_status : 1);
        shellRuntimeRequestExit();
        if (gShellCurrentVm) {
            gShellCurrentVm->exit_requested = true;
            gShellCurrentVm->current_builtin_name = "errexit";
        }
    }
}

/* For the length of a command: what shellRestoreAssignments puts back. */
static bool shellApplyAssignments(const ShellCommand *cmd,
                                  ShellAssignmentBackup **out_backups,
                                  size_t *out_count,
                                  const char **out_failed_assignment,
                                  bool *out_invalid_assignment,
                                  bool report_readonly,
                                  bool for_command) {
    if (out_backups) {
        *out_backups = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (out_failed_assignment) {
        *out_failed_assignment = NULL;
    }
    if (out_invalid_assignment) {
        *out_invalid_assignment = false;
    }
    if (!cmd || cmd->assignment_count == 0) {
        return true;
    }
    ShellAssignmentBackup *backups = calloc(cmd->assignment_count, sizeof(ShellAssignmentBackup));
    if (!backups) {
        return false;
    }
    for (size_t i = 0; i < cmd->assignment_count; ++i) {
        const ShellAssignmentEntry *entry = &cmd->assignments[i];
        const char *assignment = entry->text;
        char *name = NULL;
        char *key = NULL;
        const char *value = NULL;
        if (!shellAssignmentEntrySplit(entry, &name, &key, &value)) {
            if (out_failed_assignment) {
                *out_failed_assignment = assignment;
            }
            if (out_invalid_assignment) {
                *out_invalid_assignment = true;
            }
            shellRestoreAssignments(backups, i);
            return false;
        }
        char *seconds = strcmp(name, "SECONDS") == 0 ? shellLookupParameterValue(name, strlen(name)) : NULL;
        if (!key && !entry->is_array_literal && shellHandleSpecialAssignment(name, value)) {
            if (seconds) {
                backups[i].name = name;
                backups[i].previous_value = seconds;
                backups[i].is_seconds = true;
            } else {
                free(name);
            }
            continue;
        }
        free(seconds);
        char *target = shellNameRefTarget(name);
        if (target && *target) {
            /* r=5 cmd: the command gets the variable that r stands for. */
            char *subscript = shellNameRefCutSubscript(target);
            free(name);
            name = target;
            if (subscript && !key) {
                (void)shellParamSubscriptKeyChecked(target, strlen(target), subscript, strlen(subscript), &key);
            }
        } else {
            free(target);
        }

        backups[i].name = name;
        shellArrayFlushText(name);
        backups[i].previous_was_keyed = shellArrayIsKeyed(shellArrayRegistryFindConst(name));
        backups[i].was_declared = shellVariableHasAttribute(name, SHELL_VAR_ATTR_DECLARED);
        ShellLocalVariable *local_entry = shellLocalScopeFind(backups[i].name);
        if (local_entry) {
            if (!shellLocalScopeGetCopy(backups[i].name, &backups[i].previous_value,
                                        &backups[i].previous_was_array)) {
                free(key);
                shellRestoreAssignments(backups, i + 1);
                return false;
            }
            backups[i].had_previous = true;
            backups[i].was_exported = local_entry->exported;
            backups[i].previous_no_value = local_entry->no_value;
        } else {
            const char *previous = shellSafeGetenv(backups[i].name);
            backups[i].was_exported = shellGlobalIsExported(backups[i].name);
            backups[i].was_pending_export = shellExportIsPending(backups[i].name);
            if (previous) {
                backups[i].previous_value = strdup(previous);
                if (!backups[i].previous_value) {
                    free(key);
                    shellRestoreAssignments(backups, i + 1);
                    return false;
                }
                backups[i].had_previous = true;
                backups[i].previous_was_array = (shellArrayRegistryFindConst(backups[i].name) != NULL);
            } else {
                backups[i].previous_value = NULL;
                backups[i].had_previous = false;
                backups[i].previous_was_array = false;
            }
        }
        /* In front of a command it holds the text as it is: `declare -i n; n=1+1 cmd`. */
        char *attributed = (entry->is_array_literal || for_command)
                               ? NULL
                               : shellApplyVariableAttributes(backups[i].name, value);
        const char *assigned = attributed ? attributed : value;
        const bool is_element = key != NULL;
        bool set_ok = is_element             ? shellArrayRegistrySetElement(backups[i].name, key, assigned)
                      : entry->adds_elements ? shellArrayAddElements(backups[i].name, assigned)
                                             : shellSetTrackedVariable(backups[i].name, assigned, entry->is_array_literal);
        free(attributed);
        free(key);
        if (!set_ok && *shellReadonlyGetErrorName()) {
            if (report_readonly) {
                shellReportReadonly(shellReadonlyGetErrorName());
            }
            free(backups[i].name);
            free(backups[i].previous_value);
            backups[i].name = NULL;
            backups[i].previous_value = NULL;
            continue;
        }
        if (!set_ok) {
            if (out_failed_assignment) {
                *out_failed_assignment = assignment;
            }
            shellRestoreAssignments(backups, i + 1);
            return false;
        }
        /* Whatever the command turns out to be, what it starts sees this. */
        if (for_command && !is_element && !entry->is_array_literal) {
            shellVariableSetExported(backups[i].name, true);
        }
    }
    if (out_backups) {
        *out_backups = backups;
    } else {
        shellRestoreAssignments(backups, cmd->assignment_count);
    }
    if (out_count) {
        *out_count = cmd->assignment_count;
    }
    return true;
}

/* Goes before a quoted glob character on its way through field splitting, which only the
 * expanded text survives: `\\*`, `a'?'b`. A mark byte already in the text gets one too. */
#define SHELL_GLOB_LITERAL_MARK ((char)0x1e)

/* Whether the character at i is quoted and would mean something in a pattern if it were not. What
 * belongs to extended patterns does where one may be: `(` behind an operator, an operator before an
 * unquoted `(`, and everything after one of those, which *in_parens tells the next character. */
static bool shellQuotedCharIsPattern(const char *text, size_t i, const bool *map, size_t map_len, bool *in_parens) {
    char c = text[i];
    if (!map || i >= map_len || !map[i]) {
        *in_parens = *in_parens || c == '(';
        return false;
    }
    switch (c) {
        case '*':
        case '?':
        case '[':
        case ']':
        case '\\':
            return true;
        case '(':
            return *in_parens || (i > 0 && strchr("@?*+!", text[i - 1]));
        case ')':
        case '|':
            return *in_parens;
        case '@':
        case '+':
        case '!':
            return text[i + 1] == '(' && !(i + 1 < map_len && map[i + 1]);
        default:
            return false;
    }
}

/* Whether an extended pattern is written out in a word, outside quotes and expansions. */
static bool shellWordWritesExtglob(const char *raw) {
    size_t len = strlen(raw);
    char quote = '\0';
    for (size_t i = 0; i < len; ++i) {
        char c = raw[i];
        if (quote) {
            quote = c == quote ? '\0' : quote;
        } else if (c == SHELL_QUOTE_MARK_SINGLE || c == SHELL_QUOTE_MARK_DOUBLE) {
            quote = c;
        } else if (c == '\\') {
            i++;
        } else if (c == '$' || c == '`') {
            size_t past = c == '$' ? shellScanDollar(raw, len, i, false) : shellScanBacktick(raw, len, i + 1);
            if (past == SHELL_SCAN_UNTERMINATED) {
                return false;
            }
            i = past > i ? past - 1 : i;
        } else if (shellPatternOpensExtglob(raw + i, raw + len)) {
            return true;
        }
    }
    return false;
}

/* Whether op( opens an extended pattern in what this word became: with extglob on, and in a word that has
 * one written out, which bash does not read with it off. `x='+(a)'; echo $x` is only text then. */
static bool shellWordHasExtglob(const char *raw, const char *expanded) {
    return strchr(expanded, '(') && (shellShoptOptionEnabled("extglob") || shellWordWritesExtglob(raw));
}

static bool shellWordShouldGlob(uint8_t flags, const char *text, bool extglob) {
    if (!text || !*text) {
        return false;
    }
    if (flags & (SHELL_WORD_FLAG_SINGLE_QUOTED | SHELL_WORD_FLAG_DOUBLE_QUOTED)) {
        return false;
    }
    for (const char *cursor = text; *cursor; ++cursor) {
        if (*cursor == SHELL_GLOB_LITERAL_MARK && cursor[1]) {
            ++cursor;
            continue;
        }
        if (*cursor == '*' || *cursor == '?' || *cursor == '[' ||
            (extglob && (*cursor == '@' || *cursor == '+' || *cursor == '!') && cursor[1] == '(')) {
            return true;
        }
    }
    return false;
}

/* bash's test for whether a field can expand at all: a `[` counts once a `]` follows it in
 * the same part of a path. Any other field stays as it is, whatever files there are and
 * whatever the glob options say, so the test command `[` reads no directory. A backslash from
 * an expansion is left for glob to read. */
static bool shellFieldIsGlobPattern(const char *field, bool extglob) {
    bool bracket_open = false;
    for (const char *cursor = field; *cursor; ++cursor) {
        switch (*cursor) {
            case SHELL_GLOB_LITERAL_MARK:
                if (cursor[1]) {
                    ++cursor;
                }
                break;
            case '[':
                bracket_open = true;
                break;
            case '/':
                bracket_open = false;
                break;
            case ']':
                if (bracket_open) {
                    return true;
                }
                break;
            case '@':
            case '+':
            case '!':
                if (extglob && cursor[1] == '(') {
                    return true;
                }
                break;
            case '*':
            case '?':
            case '\\':
                return true;
            default:
                break;
        }
    }
    return false;
}

/* IFS splits only what an expansion produced, so text the word itself holds stays whole: `a:b`
 * under IFS=:. It is kept apart from the quoted map, since a literal `*` still matches and a
 * literal `.` after =~ still means any character. Once marked, the map only says what to keep
 * whole, and this puts that text in it. */
static void shellQuotedMapAddLiteral(bool *map, size_t map_len, const bool *literal_map) {
    if (!map || !literal_map) {
        return;
    }
    for (size_t i = 0; i < map_len; ++i) {
        map[i] = map[i] || literal_map[i];
    }
}

/* Takes ownership of `expanded` and the map, which grow with the marks they gain. With a
 * `literal_map` of the same length, the map comes back ready for shellSplitExpandedWord. */
static bool shellMarkQuotedGlobChars(char **expanded, bool **quoted_map, size_t *quoted_len, const bool *literal_map) {
    const char *text = *expanded;
    const bool *map = *quoted_map;
    size_t marks = 0;
    size_t length = strlen(text);
    bool in_parens = false;
    for (size_t i = 0; i < length; ++i) {
        if (shellQuotedCharIsPattern(text, i, map, *quoted_len, &in_parens) || text[i] == SHELL_GLOB_LITERAL_MARK) {
            marks++;
        }
    }
    if (marks == 0) {
        shellQuotedMapAddLiteral(*quoted_map, *quoted_len, literal_map);
        return true;
    }
    char *new_text = (char *)malloc(length + marks + 1);
    bool *new_map = (bool *)malloc((length + marks) * sizeof(bool));
    if (!new_text || !new_map) {
        free(new_text);
        free(new_map);
        return false;
    }
    size_t out = 0;
    size_t map_out = 0;
    in_parens = false;
    for (size_t i = 0; i < length; ++i) {
        bool quoted = i < *quoted_len && map[i];
        if (shellQuotedCharIsPattern(text, i, map, *quoted_len, &in_parens) || text[i] == SHELL_GLOB_LITERAL_MARK) {
            new_text[out++] = SHELL_GLOB_LITERAL_MARK;
            new_map[map_out++] = true;
        }
        new_text[out++] = text[i];
        new_map[map_out++] = quoted || (literal_map && i < *quoted_len && literal_map[i]);
    }
    new_text[out] = '\0';
    free(*expanded);
    free(*quoted_map);
    *expanded = new_text;
    *quoted_map = new_map;
    *quoted_len = map_out;
    return true;
}

/* A marked field as a glob pattern, in place: each marked character behind a backslash. */
static void shellGlobMarksToBackslashes(char *field) {
    for (char *cursor = field; *cursor; ++cursor) {
        if (*cursor == SHELL_GLOB_LITERAL_MARK && cursor[1]) {
            *cursor++ = '\\';
        }
    }
}

static char *shellGlobPatternFromField(const char *field, bool extglob) {
    char *pattern = strdup(field);
    if (pattern) {
        shellGlobMarksToBackslashes(pattern);
    }
    return extglob ? pattern : shellPatternWithoutExtglob(pattern);
}

/* A marked field as the text it stands for, in place. */
static void shellStripGlobMarks(char *field) {
    char *out = field;
    for (const char *cursor = field; *cursor; ++cursor) {
        if (*cursor == SHELL_GLOB_LITERAL_MARK && cursor[1]) {
            ++cursor;
        }
        *out++ = *cursor;
    }
    *out = '\0';
}

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} ShellStringArray;

static void shellStringArrayFree(ShellStringArray *array) {
    if (!array) {
        return;
    }
    if (array->items) {
        for (size_t i = 0; i < array->count; ++i) {
            free(array->items[i]);
        }
        free(array->items);
    }
    array->items = NULL;
    array->count = 0;
    array->capacity = 0;
}

static bool shellStringArrayAppend(ShellStringArray *array, char *value) {
    if (!array || !value) {
        return false;
    }
    if (array->count + 1 > array->capacity) {
        size_t new_capacity = array->capacity ? array->capacity * 2 : 4;
        char **new_items = (char **)realloc(array->items, new_capacity * sizeof(char *));
        if (!new_items) {
            return false;
        }
        array->items = new_items;
        array->capacity = new_capacity;
    }
    array->items[array->count++] = value;
    return true;
}

static bool shellQuotedMapEnsureCapacity(bool track, bool **map, size_t *length, size_t *capacity, size_t extra) {
    if (!track) {
        return true;
    }
    size_t needed = *length + extra;
    if (needed <= *capacity) {
        return true;
    }
    size_t new_capacity = (*capacity == 0) ? 32 : *capacity;
    while (new_capacity < needed) {
        new_capacity *= 2;
    }
    bool *resized = (bool *)realloc(*map, new_capacity * sizeof(bool));
    if (!resized) {
        return false;
    }
    *map = resized;
    *capacity = new_capacity;
    return true;
}

static bool shellQuotedMapAppendRepeated(bool track,
                                         bool **map,
                                         size_t *length,
                                         size_t *capacity,
                                         bool flag,
                                         size_t count) {
    if (!shellQuotedMapEnsureCapacity(track, map, length, capacity, count)) {
        return false;
    }
    if (!track) {
        return true;
    }
    for (size_t i = 0; i < count; ++i) {
        (*map)[(*length)++] = flag;
    }
    return true;
}

/* Marks the byte at `at` in a map that only says yes now and then: what it skipped is no. */
static bool shellQuotedMapMarkAt(bool track, bool **map, size_t *length, size_t *capacity, size_t at) {
    return shellQuotedMapAppendRepeated(track, map, length, capacity, false, at - *length) &&
           shellQuotedMapAppendRepeated(track, map, length, capacity, true, 1);
}

static const char *shellCurrentIfs(void) {
    ShellLocalVariable *local = shellLocalScopeFind("IFS");
    if (local) {
        return local->no_value ? NULL : (local->value ? local->value : "");
    }
    return shellSafeGetenv("IFS");
}

static const char *shellSkipIfsWhitespace(const char *cursor, const char *expanded, const bool *quoted_map,
                                          const bool *whitespace_map) {
    while (*cursor) {
        if (quoted_map && quoted_map[cursor - expanded]) {
            break;
        }
        if (!whitespace_map[(unsigned char)*cursor]) {
            break;
        }
        cursor++;
    }
    return cursor;
}

static bool shellSplitExpandedWord(const char *expanded, uint8_t word_flags,
                                   const bool *quoted_map, size_t quoted_len,
                                   bool array_zero,
                                   char ***out_fields, size_t *out_field_count) {
    if (out_fields) {
        *out_fields = NULL;
    }
    if (out_field_count) {
        *out_field_count = 0;
    }
    if (!out_fields || !out_field_count) {
        return false;
    }
    if (!expanded) {
        return true;
    }

    size_t length = strlen(expanded);
    if (array_zero && length == 0) {
        return true;
    }
    if (strchr(expanded, SHELL_ARRAY_ELEMENT_SEP)) {
        /* Each element of "$@" or "${a[@]}" ends a field. Whether the text in that
         * field is split further depends on how it was quoted, a piece at a time:
         * x"$@"y. An element that is empty stays only when it was quoted. */
        ShellStringArray fields = (ShellStringArray){0};
        const char *segment = expanded;
        bool base_quoted = (word_flags & (SHELL_WORD_FLAG_SINGLE_QUOTED | SHELL_WORD_FLAG_DOUBLE_QUOTED)) != 0;
        bool have_map = quoted_map && quoted_len == length;
        /* Outside quotes the elements are joined with IFS's first character and then split,
         * so under IFS=: an empty one in the middle is a field and a:, b is three, while the
         * default IFS drops it. An empty IFS joins nothing: each stays a field. */
        const char *join_ifs = shellCurrentIfs();
        char join_with = join_ifs ? join_ifs[0] : ' ';
        if (!base_quoted && join_with != '\0') {
            char *joined = strdup(expanded);
            if (!joined) {
                return false;
            }
            bool any_joined = false;
            for (char *sep = joined; (sep = strchr(sep, SHELL_ARRAY_ELEMENT_SEP)) != NULL; ++sep) {
                if (!have_map || !quoted_map[sep - joined]) {
                    *sep = join_with;
                    any_joined = true;
                }
            }
            if (any_joined) {
                bool ok = shellSplitExpandedWord(joined, word_flags, quoted_map, quoted_len, false, out_fields,
                                                 out_field_count);
                free(joined);
                return ok;
            }
            free(joined);
        }
        while (1) {
            const char *next = strchr(segment, SHELL_ARRAY_ELEMENT_SEP);
            size_t seg_len = next ? (size_t)(next - segment) : strlen(segment);
            size_t seg_offset = (size_t)(segment - expanded);
            bool sep_quoted = base_quoted || (have_map && next && quoted_map[(size_t)(next - expanded)]) ||
                              (have_map && !next && seg_offset > 0 && quoted_map[seg_offset - 1]);
            char *copy = (char *)malloc(seg_len + 1);
            if (!copy) {
                shellStringArrayFree(&fields);
                return false;
            }
            if (seg_len > 0) {
                memcpy(copy, segment, seg_len);
            }
            copy[seg_len] = '\0';
            if (base_quoted || (seg_len == 0 && sep_quoted)) {
                if (!shellStringArrayAppend(&fields, copy)) {
                    free(copy);
                    shellStringArrayFree(&fields);
                    return false;
                }
            } else {
                char **sub_fields = NULL;
                size_t sub_count = 0;
                if (!shellSplitExpandedWord(copy, 0, have_map ? quoted_map + seg_offset : NULL, have_map ? seg_len : 0,
                                            false, &sub_fields, &sub_count)) {
                    free(copy);
                    shellStringArrayFree(&fields);
                    return false;
                }
                free(copy);
                for (size_t i = 0; i < sub_count; ++i) {
                    if (!shellStringArrayAppend(&fields, sub_fields[i])) {
                        for (size_t j = i; j < sub_count; ++j) {
                            free(sub_fields[j]);
                        }
                        free(sub_fields);
                        shellStringArrayFree(&fields);
                        return false;
                    }
                }
                free(sub_fields);
            }
            if (!next) {
                break;
            }
            segment = next + 1;
        }
        *out_fields = fields.items;
        *out_field_count = fields.count;
        return true;
    }
    bool use_map = quoted_map && quoted_len == length && length > 0;
    bool quoted = (word_flags & (SHELL_WORD_FLAG_SINGLE_QUOTED | SHELL_WORD_FLAG_DOUBLE_QUOTED)) != 0;
    if (!quoted && use_map) {
        quoted = true;
        for (size_t i = 0; i < length; ++i) {
            if (!quoted_map[i]) {
                quoted = false;
                break;
            }
        }
    }
    /* An unquoted expansion that left nothing is no field, whatever IFS holds. */
    if (!quoted && *expanded == '\0') {
        return true;
    }
    const char *ifs = quoted ? "" : shellCurrentIfs();
    if (!ifs) {
        ifs = " \t\n";
    }
    /* Most words have nothing to split them on, and a separator is what the rest looks for. */
    if (quoted || *ifs == '\0' || strcspn(expanded, ifs) == length) {
        char *dup = strdup(expanded);
        if (!dup) {
            return false;
        }
        char **items = (char **)malloc(sizeof(char *));
        if (!items) {
            free(dup);
            return false;
        }
        items[0] = dup;
        *out_fields = items;
        *out_field_count = 1;
        return true;
    }

    bool delim_map[256] = {false};
    bool whitespace_map[256] = {false};
    for (const char *cursor = ifs; *cursor; ++cursor) {
        unsigned char ch = (unsigned char)*cursor;
        delim_map[ch] = true;
        if (isspace((unsigned char)*cursor)) {
            whitespace_map[ch] = true;
        }
    }

    const bool *map = use_map ? quoted_map : NULL;
    ShellStringArray fields = (ShellStringArray){0};
    const char *cursor = shellSkipIfsWhitespace(expanded, expanded, map, whitespace_map);

    while (*cursor) {
        unsigned char ch = (unsigned char)*cursor;
        size_t index = (size_t)(cursor - expanded);
        bool char_quoted = use_map && quoted_map[index];
        if (!char_quoted && delim_map[ch] && !whitespace_map[ch]) {
            char *empty = strdup("");
            if (!empty || !shellStringArrayAppend(&fields, empty)) {
                free(empty);
                shellStringArrayFree(&fields);
                return false;
            }
            cursor = shellSkipIfsWhitespace(cursor + 1, expanded, map, whitespace_map);
            continue;
        }

        const char *start = cursor;
        while (*cursor) {
            unsigned char inner = (unsigned char)*cursor;
            size_t inner_index = (size_t)(cursor - expanded);
            bool inner_quoted = use_map && quoted_map[inner_index];
            if (!inner_quoted && delim_map[inner]) {
                break;
            }
            cursor++;
        }
        size_t span = (size_t)(cursor - start);
        if (span > 0) {
            char *segment = (char *)malloc(span + 1);
            if (!segment) {
                shellStringArrayFree(&fields);
                return false;
            }
            memcpy(segment, start, span);
            segment[span] = '\0';
            if (!shellStringArrayAppend(&fields, segment)) {
                free(segment);
                shellStringArrayFree(&fields);
                return false;
            }
        }

        /* One delimiter: IFS white space with at most one other IFS character in it, so
         * `a : b` is two fields. At the end it closes the last field and opens no other:
         * a,b, is two. */
        cursor = shellSkipIfsWhitespace(cursor, expanded, map, whitespace_map);
        if (*cursor && !(use_map && quoted_map[cursor - expanded]) && delim_map[(unsigned char)*cursor]) {
            cursor = shellSkipIfsWhitespace(cursor + 1, expanded, map, whitespace_map);
        }
    }

    if (fields.count == 0) {
        free(fields.items);
        return true;
    }

    *out_fields = fields.items;
    *out_field_count = fields.count;
    return true;
}

static bool shellLoopFrameEnsureValueCapacity(ShellLoopFrame *frame, size_t *capacity, size_t needed) {
    if (!frame || !capacity) {
        return false;
    }
    if (*capacity >= needed) {
        return true;
    }
    size_t new_capacity = (*capacity == 0) ? 4 : *capacity;
    while (new_capacity < needed) {
        new_capacity *= 2;
    }
    char **resized = (char **)realloc(frame->for_values, new_capacity * sizeof(char *));
    if (!resized) {
        return false;
    }
    frame->for_values = resized;
    *capacity = new_capacity;
    return true;
}

static bool shellLoopFrameAppendValue(ShellLoopFrame *frame, size_t *capacity, char *value) {
    if (!frame || !capacity || !value) {
        free(value);
        return false;
    }
    if (!shellLoopFrameEnsureValueCapacity(frame, capacity, frame->for_count + 1)) {
        free(value);
        return false;
    }
    frame->for_values[frame->for_count++] = value;
    return true;
}

static void shellBufferAppendChar(char **buffer, size_t *length, size_t *capacity, char c) {
    if (!shellBufferEnsure(buffer, length, capacity, 1)) {
        return;
    }
    (*buffer)[(*length)++] = c;
    (*buffer)[*length] = '\0';
}

static void shellBufferAppendString(char **buffer, size_t *length, size_t *capacity, const char *str) {
    if (!str) {
        return;
    }
    size_t add = strlen(str);
    if (add == 0) {
        return;
    }
    if (!shellBufferEnsure(buffer, length, capacity, add)) {
        return;
    }
    memcpy(*buffer + *length, str, add);
    *length += add;
    (*buffer)[*length] = '\0';
}

static void shellBufferAppendSlice(char **buffer,
                                   size_t *length,
                                   size_t *capacity,
                                   const char *data,
                                   size_t slice_len) {
    if (!data || slice_len == 0) {
        return;
    }
    if (!shellBufferEnsure(buffer, length, capacity, slice_len)) {
        return;
    }
    memcpy(*buffer + *length, data, slice_len);
    *length += slice_len;
    (*buffer)[*length] = '\0';
}

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} ShellHistoryWordArray;

static void shellHistoryWordArrayFree(ShellHistoryWordArray *array) {
    if (!array || !array->items) {
        return;
    }
    for (size_t i = 0; i < array->count; ++i) {
        free(array->items[i]);
    }
    free(array->items);
    array->items = NULL;
    array->count = 0;
    array->capacity = 0;
}

static bool shellHistoryWordArrayAppend(ShellHistoryWordArray *array, char *word) {
    if (!array || !word) {
        return false;
    }
    if (array->count == array->capacity) {
        size_t new_capacity = array->capacity ? array->capacity * 2 : 8;
        char **items = realloc(array->items, new_capacity * sizeof(char *));
        if (!items) {
            return false;
        }
        array->items = items;
        array->capacity = new_capacity;
    }
    array->items[array->count++] = word;
    return true;
}

static bool shellTokenizeHistoryEntry(const char *entry, ShellHistoryWordArray *out_words) {
    if (!entry || !out_words) {
        return false;
    }
    out_words->items = NULL;
    out_words->count = 0;
    out_words->capacity = 0;

    char *current = NULL;
    size_t current_len = 0;
    size_t current_cap = 0;
    bool in_single = false;
    bool in_double = false;
    bool escape = false;
    bool word_active = false;

    for (size_t i = 0;; ++i) {
        char c = entry[i];
        bool at_end = (c == '\0');

        if (!at_end && escape) {
            shellBufferAppendChar(&current, &current_len, &current_cap, c);
            escape = false;
            word_active = true;
            continue;
        }

        if (!at_end && c == '\\' && !escape) {
            escape = true;
            word_active = true;
            continue;
        }

        if (!at_end && c == '\'' && !in_double) {
            in_single = !in_single;
            word_active = true;
            continue;
        }

        if (!at_end && c == '"' && !in_single) {
            in_double = !in_double;
            word_active = true;
            continue;
        }

        if (at_end && escape) {
            shellBufferAppendChar(&current, &current_len, &current_cap, '\\');
            escape = false;
        }

        bool is_space = (!in_single && !in_double && (c == ' ' || c == '\t'));
        if (at_end || is_space) {
            if (word_active) {
                const char *src = current ? current : "";
                char *word = strdup(src);
                if (!word) {
                    free(current);
                    shellHistoryWordArrayFree(out_words);
                    return false;
                }
                if (!shellHistoryWordArrayAppend(out_words, word)) {
                    free(word);
                    free(current);
                    shellHistoryWordArrayFree(out_words);
                    return false;
                }
            }
            free(current);
            current = NULL;
            current_len = 0;
            current_cap = 0;
            word_active = false;
            if (at_end) {
                break;
            }
            continue;
        }

        shellBufferAppendChar(&current, &current_len, &current_cap, c);
        word_active = true;
    }

    return true;
}

static char *shellJoinHistoryWords(char **items, size_t start, size_t end) {
    if (!items || start >= end) {
        return strdup("");
    }
    size_t total = 0;
    for (size_t i = start; i < end; ++i) {
        total += strlen(items[i]);
        if (i + 1 < end) {
            total += 1;
        }
    }
    char *result = (char *)malloc(total + 1);
    if (!result) {
        return NULL;
    }
    size_t pos = 0;
    for (size_t i = start; i < end; ++i) {
        size_t len = strlen(items[i]);
        memcpy(result + pos, items[i], len);
        pos += len;
        if (i + 1 < end) {
            result[pos++] = ' ';
        }
    }
    result[pos] = '\0';
    return result;
}

static bool shellHistoryCollectUntil(const char **cursor, char delim, char **out_value) {
    if (!cursor || !*cursor || !out_value) {
        return false;
    }
    const char *p = *cursor;
    char *value = NULL;
    size_t len = 0;
    size_t cap = 0;
    bool escape = false;
    while (*p) {
        char c = *p;
        if (!escape && c == '\\') {
            escape = true;
            p++;
            continue;
        }
        if (!escape && c == delim) {
            *cursor = p + 1;
            if (!value) {
                value = strdup("");
            }
            if (!value) {
                return false;
            }
            *out_value = value;
            return true;
        }
        if (escape) {
            if (c != delim && c != '\\') {
                shellBufferAppendChar(&value, &len, &cap, '\\');
            }
            shellBufferAppendChar(&value, &len, &cap, c);
            escape = false;
        } else {
            shellBufferAppendChar(&value, &len, &cap, c);
        }
        p++;
    }
    free(value);
    return false;
}

static bool shellHistoryParseSubstitutionSpec(const char *spec,
                                              bool *out_is_substitution,
                                              bool *out_global,
                                              char **out_pattern,
                                              char **out_replacement) {
    if (out_is_substitution) {
        *out_is_substitution = false;
    }
    if (out_global) {
        *out_global = false;
    }
    if (out_pattern) {
        *out_pattern = NULL;
    }
    if (out_replacement) {
        *out_replacement = NULL;
    }
    if (!spec) {
        return true;
    }
    const char *cursor = spec;
    bool prefix_global = false;
    if (cursor[0] == 'g' && cursor[1] == 's') {
        prefix_global = true;
        cursor++;
    }
    if (*cursor != 's') {
        return true;
    }
    cursor++;
    if (*cursor == '\0') {
        if (out_is_substitution) {
            *out_is_substitution = true;
        }
        return false;
    }
    char delim = *cursor++;
    char *pattern = NULL;
    if (!shellHistoryCollectUntil(&cursor, delim, &pattern)) {
        if (out_is_substitution) {
            *out_is_substitution = true;
        }
        free(pattern);
        return false;
    }
    char *replacement = NULL;
    if (!shellHistoryCollectUntil(&cursor, delim, &replacement)) {
        if (out_is_substitution) {
            *out_is_substitution = true;
        }
        free(pattern);
        free(replacement);
        return false;
    }
    bool trailing_global = false;
    if (*cursor == 'g') {
        trailing_global = true;
        cursor++;
    }
    if (*cursor != '\0') {
        if (out_is_substitution) {
            *out_is_substitution = true;
        }
        free(pattern);
        free(replacement);
        return false;
    }
    if (out_is_substitution) {
        *out_is_substitution = true;
    }
    if (out_global) {
        *out_global = prefix_global || trailing_global;
    }
    if (out_pattern) {
        *out_pattern = pattern;
    } else {
        free(pattern);
    }
    if (out_replacement) {
        *out_replacement = replacement;
    } else {
        free(replacement);
    }
    return true;
}

static void shellHistoryAppendReplacement(char **buffer,
                                          size_t *length,
                                          size_t *capacity,
                                          const char *replacement,
                                          const char *match_start,
                                          size_t match_len) {
    if (!replacement) {
        return;
    }
    for (size_t i = 0; replacement[i]; ++i) {
        char c = replacement[i];
        if (c == '&') {
            if (match_start && match_len > 0) {
                shellBufferAppendSlice(buffer, length, capacity, match_start, match_len);
            }
            continue;
        }
        if (c == '\\') {
            char next = replacement[i + 1];
            if (next == '\0') {
                shellBufferAppendChar(buffer, length, capacity, '\\');
                continue;
            }
            i++;
            switch (next) {
                case 't':
                    shellBufferAppendChar(buffer, length, capacity, '\t');
                    break;
                case 'n':
                    shellBufferAppendChar(buffer, length, capacity, '\n');
                    break;
                case '\\':
                    shellBufferAppendChar(buffer, length, capacity, '\\');
                    break;
                case '&':
                    shellBufferAppendChar(buffer, length, capacity, '&');
                    break;
                default:
                    shellBufferAppendChar(buffer, length, capacity, next);
                    break;
            }
            continue;
        }
        shellBufferAppendChar(buffer, length, capacity, c);
    }
}

static char *shellHistoryApplyRegexSubstitution(const char *entry,
                                                const char *pattern,
                                                const char *replacement,
                                                bool global) {
    if (!entry || !pattern || !replacement) {
        return NULL;
    }
    regex_t regex;
    int rc = regcomp(&regex, pattern, REG_EXTENDED);
    if (rc != 0) {
        return NULL;
    }

    char *result = NULL;
    size_t length = 0;
    size_t capacity = 0;
    const char *cursor = entry;
    bool replaced = false;

    while (cursor && *cursor) {
        regmatch_t match;
        int flags = (cursor != entry) ? REG_NOTBOL : 0;
        rc = regexec(&regex, cursor, 1, &match, flags);
        if (rc != 0) {
            shellBufferAppendString(&result, &length, &capacity, cursor);
            break;
        }
        replaced = true;
        size_t match_len = (size_t)(match.rm_eo - match.rm_so);
        shellBufferAppendSlice(&result, &length, &capacity, cursor, (size_t)match.rm_so);
        const char *match_start = cursor + match.rm_so;
        shellHistoryAppendReplacement(&result, &length, &capacity, replacement, match_start, match_len);
        cursor += match.rm_eo;
        if (!global) {
            shellBufferAppendString(&result, &length, &capacity, cursor);
            break;
        }
        if (match_len == 0) {
            if (*cursor == '\0') {
                break;
            }
            shellBufferAppendChar(&result, &length, &capacity, *cursor);
            cursor++;
        }
    }

    if (!replaced) {
        if (result) {
            free(result);
        }
        result = strdup(entry);
    }

    regfree(&regex);
    return result;
}

static bool shellApplyHistoryDesignator(const char *entry, const char *designator, size_t len, char **out_line) {
    if (out_line) {
        *out_line = NULL;
    }
    if (!entry || !out_line) {
        return false;
    }
    if (!designator || len == 0) {
        *out_line = strdup(entry);
        return *out_line != NULL;
    }

    char *spec = strndup(designator, len);
    if (!spec) {
        return false;
    }

    ShellHistoryWordArray words = {0};
    if (!shellTokenizeHistoryEntry(entry, &words)) {
        free(spec);
        return false;
    }

    bool success = true;
    char *result = NULL;

    bool is_substitution = false;
    bool substitution_global = false;
    char *sub_pattern = NULL;
    char *sub_replacement = NULL;
    if (!shellHistoryParseSubstitutionSpec(spec, &is_substitution, &substitution_global, &sub_pattern, &sub_replacement)) {
        success = false;
    } else if (is_substitution) {
        result = shellHistoryApplyRegexSubstitution(entry,
                                                    sub_pattern ? sub_pattern : "",
                                                    sub_replacement ? sub_replacement : "",
                                                    substitution_global);
        if (!result) {
            success = false;
        }
    } else if (strcmp(spec, "*") == 0) {
        if (words.count <= 1) {
            result = strdup("");
        } else {
            result = shellJoinHistoryWords(words.items, 1, words.count);
        }
    } else if (strcmp(spec, "^") == 0) {
        if (words.count <= 1) {
            success = false;
        } else {
            result = strdup(words.items[1]);
        }
    } else if (strcmp(spec, "$") == 0) {
        if (words.count == 0) {
            success = false;
        } else {
            result = strdup(words.items[words.count - 1]);
        }
    } else {
        char *endptr = NULL;
        long index = strtol(spec, &endptr, 10);
        if (endptr && *endptr == '\0') {
            if (index < 0 || (size_t)index >= words.count) {
                success = false;
            } else {
                result = strdup(words.items[index]);
            }
        } else {
            success = false;
        }
    }

    free(spec);
    free(sub_pattern);
    free(sub_replacement);

    if (!success || !result) {
        free(result);
        shellHistoryWordArrayFree(&words);
        return false;
    }

    *out_line = result;
    shellHistoryWordArrayFree(&words);
    return true;
}

static const char *shellHistoryEntryByIndex(long index) {
    if (gShellHistory.count == 0 || index == 0) {
        return NULL;
    }
    if (index > 0) {
        if ((size_t)index > gShellHistory.count) {
            return NULL;
        }
        return gShellHistory.entries[index - 1];
    }
    size_t offset = (size_t)(-index);
    if (offset == 0 || offset > gShellHistory.count) {
        return NULL;
    }
    return gShellHistory.entries[gShellHistory.count - offset];
}

static const char *shellHistoryFindByPrefix(const char *prefix, size_t len) {
    if (!prefix || len == 0) {
        return NULL;
    }
    for (size_t i = gShellHistory.count; i > 0; --i) {
        const char *entry = gShellHistory.entries[i - 1];
        if (!entry) {
            continue;
        }
        const char *trimmed = entry;
        while (*trimmed == ' ' || *trimmed == '\t') {
            trimmed++;
        }
        if (strncmp(trimmed, prefix, len) == 0) {
            char next = trimmed[len];
            if (next == '\0' || next == ' ' || next == '\t') {
                return entry;
            }
        }
    }
    return NULL;
}

static const char *shellHistoryFindBySubstring(const char *needle, size_t len) {
    if (!needle || len == 0) {
        return NULL;
    }
    char *pattern = strndup(needle, len);
    if (!pattern) {
        return NULL;
    }
    for (size_t i = gShellHistory.count; i > 0; --i) {
        const char *entry = gShellHistory.entries[i - 1];
        if (entry && strstr(entry, pattern)) {
            free(pattern);
            return entry;
        }
    }
    free(pattern);
    return NULL;
}

static const char *shellHistoryFindByRegex(const char *pattern, size_t len, bool *out_invalid) {
    if (out_invalid) {
        *out_invalid = false;
    }
    if (!pattern || len == 0) {
        return NULL;
    }
    char *expr = strndup(pattern, len);
    if (!expr) {
        if (out_invalid) {
            *out_invalid = true;
        }
        return NULL;
    }
    regex_t regex;
    int rc = regcomp(&regex, expr, REG_EXTENDED | REG_NOSUB);
    free(expr);
    if (rc != 0) {
        if (out_invalid) {
            *out_invalid = true;
        }
        return NULL;
    }
    const char *result = NULL;
    for (size_t i = gShellHistory.count; i > 0; --i) {
        const char *entry = gShellHistory.entries[i - 1];
        if (entry && regexec(&regex, entry, 0, NULL, 0) == 0) {
            result = entry;
            break;
        }
    }
    regfree(&regex);
    return result;
}

static char *shellJoinArrayValuesWithSeparator(char **items, size_t count, char separator);

static char *shellJoinPositionalParameters(bool array_style, size_t *out_count) {
    if (out_count) {
        *out_count = (gParamCount > 0) ? (size_t)gParamCount : 0;
    }
    if (gParamCount <= 0 || !gParamValues) {
        return strdup("");
    }
    char separator = array_style ? SHELL_ARRAY_ELEMENT_SEP : ' ';
    return shellJoinArrayValuesWithSeparator(gParamValues,
                                            (size_t)gParamCount,
                                            separator);
}

#define SHELL_BASH_COMPAT_VERSION "5.2.0(1)-exsh"
/* exsh's own release, MAJOR.MINOR.PATCH from components/exsh/VERSION, given by the build. */
#ifndef EXSH_RELEASE_VERSION
#define EXSH_RELEASE_VERSION "unknown"
#endif

/* What bash has set by the time a script starts, for the names nothing else has set. */
static char *shellDefaultVariableValue(const char *name) {
    if (strcmp(name, "IFS") == 0) {
        return gShellIfsUnset ? NULL : strdup(" \t\n");
    }
    /* Scripts ask before they use what bash has. This much of it is here. */
    if (strcmp(name, "BASH_VERSION") == 0) {
        return strdup(SHELL_BASH_COMPAT_VERSION);
    }
    if (strcmp(name, "BASH") == 0) {
#if defined(PSCAL_TARGET_IOS)
        return strdup("/bin/exsh");
#else
        return pscalExecutablePath();
#endif
    }
    if (strcmp(name, "EXSH_VERSION") == 0) {
        return strdup(EXSH_RELEASE_VERSION);
    }
    struct utsname info;
    if (strcmp(name, "HOSTNAME") == 0) {
        char host[256];
        if (gethostname(host, sizeof(host)) == 0) {
            host[sizeof(host) - 1] = '\0';
            return strdup(host);
        }
        return NULL;
    }
    if (strcmp(name, "OPTIND") == 0 || strcmp(name, "OPTERR") == 0) {
        return strdup("1");
    }
    if (strcmp(name, "PS4") == 0) {
        return strdup("+ ");
    }
    if (strcmp(name, "TERM") == 0) {
        return strdup("dumb");
    }
    if (strcmp(name, "COMP_WORDBREAKS") == 0) {
        return strdup(" \t\n\"'@><=;|&(:");
    }
    if ((strcmp(name, "OSTYPE") == 0 || strcmp(name, "HOSTTYPE") == 0 || strcmp(name, "MACHTYPE") == 0) &&
        uname(&info) == 0) {
        char system[80];
        size_t i = 0;
        for (; info.sysname[i] && i + 1 < sizeof(system); ++i) {
            system[i] = (char)tolower((unsigned char)info.sysname[i]);
        }
        system[i] = '\0';
        char ostype[128];
#if defined(__linux__)
        snprintf(ostype, sizeof(ostype), "%s-gnu", system);
#else
        int major = atoi(info.release);
        snprintf(ostype, sizeof(ostype), "%s%d", system, major);
#endif
        if (strcmp(name, "OSTYPE") == 0) {
            return strdup(ostype);
        }
        if (strcmp(name, "HOSTTYPE") == 0) {
            return strdup(info.machine);
        }
        char machine[256];
        snprintf(machine, sizeof(machine), "%s-unknown-%s", info.machine, ostype);
        return strdup(machine);
    }
    return NULL;
}

static void shellRefreshSpecialArray(const char *name, size_t len);
static char *shellOwnVariableValue(int own);
static bool shellOwnVariableSetElement(const char *name, const char *key, const char *value);
static bool shellOwnVariableSetList(const char *name, const char *literal);

static char *shellLookupParameterValueInternal(const char *name,
                                               size_t len,
                                               bool *out_is_set) {
    if (out_is_set) {
        *out_is_set = false;
    }
    if (!name || len == 0) {
        if (out_is_set) {
            *out_is_set = true;
        }
        return strdup("");
    }
    if (len == 1) {
        switch (name[0]) {
            case '_':
                if (out_is_set) {
                    *out_is_set = gShellLastWord != NULL;
                }
                return strdup(gShellLastWord ? gShellLastWord : "");
            case '?': {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d", gShellRuntime.last_status);
                if (out_is_set) {
                    *out_is_set = true;
                }
                return strdup(buffer);
            }
            case '-': {
                if (out_is_set) {
                    *out_is_set = true;
                }
                return shellRuntimeOptionFlags();
            }
            case '$': {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d", (int)shellRuntimeDollarPid());
                if (out_is_set) {
                    *out_is_set = true;
                }
                return strdup(buffer);
            }
            case '#': {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d", gParamCount);
                if (out_is_set) {
                    *out_is_set = true;
                }
                return strdup(buffer);
            }
            case '*':
            case '@': {
                if (out_is_set) {
                    *out_is_set = gParamCount > 0;
                }
                size_t ignored = 0;
                return shellJoinPositionalParameters(name[0] == '@', &ignored);
            }
            case '0': {
                if (out_is_set) {
                    *out_is_set = true;
                }
                if (gShellArg0) {
                    return strdup(gShellArg0);
                }
                return strdup("exsh");
            }
            default:
                break;
        }
    }

    /* The variables the shell itself keeps up to date. */
    const int own = shellOwnVariableFind(name, len);
    char *own_value = own >= 0 ? shellOwnVariableValue(own) : NULL;
    if (own_value) {
        if (out_is_set) {
            *out_is_set = true;
        }
        return own_value;
    }

    bool numeric = true;
    for (size_t i = 0; i < len; ++i) {
        if (!isdigit((unsigned char)name[i])) {
            numeric = false;
            break;
        }
    }
    if (numeric) {
        char digits[32];
        size_t digit_count = len < sizeof(digits) ? len : sizeof(digits) - 1;
        memcpy(digits, name, digit_count);
        digits[digit_count] = '\0';
        long index = strtol(digits, NULL, 10);
        bool have_value = (index >= 1 && index <= gParamCount && gParamValues);
        const char *value = "";
        if (have_value) {
            value = gParamValues[index - 1] ? gParamValues[index - 1] : "";
        }
        if (out_is_set) {
            *out_is_set = have_value;
        }
        return strdup(value);
    }

    char *key = (char *)malloc(len + 1);
    if (!key) {
        return NULL;
    }
    memcpy(key, name, len);
    key[len] = '\0';
    if (own >= 0) {
        shellRefreshSpecialArray(key, len);
    }
    char *target = shellNameRefFollow(key, true);
    if (target) {
        free(key);
        char *value = NULL;
        char *subscript = shellNameRefCutSubscript(target);
        if (subscript) {
            ShellParamSubject subject;
            if (shellParamLoadSubject(target, strlen(target), subscript, strlen(subscript), &subject) && subject.is_list) {
                value = shellJoinArrayValuesWithSeparator(subject.items, subject.count, ' ');
            } else {
                value = subject.value;
                subject.value = NULL;
            }
            if (out_is_set) {
                *out_is_set = subject.is_set;
            }
            shellParamSubjectFree(&subject);
        } else if (*target) {
            value = shellLookupParameterValueInternal(target, strlen(target), out_is_set);
        }
        free(target);
        return value ? value : strdup("");
    }
    const ShellArrayVariable *array_var = shellArrayRegistryFindConst(key);
    if (array_var) {
        /* $x is ${x[0]}. */
        const size_t at = shellArrayPlace(array_var, "0");
        const char *zero = at < array_var->count && array_var->values ? array_var->values[at] : NULL;
        if (out_is_set) {
            *out_is_set = at < array_var->count;
        }
        free(key);
        return strdup(zero ? zero : "");
    }
    char *local_value = NULL;
    bool local_is_array = false;
    if (shellLocalScopeGetCopy(key, &local_value, &local_is_array)) {
        if (out_is_set) {
            *out_is_set = !shellLocalScopeFind(key)->no_value;
        }
        free(key);
        return local_value ? local_value : strdup("");
    }
    const char *env = shellSafeGetenv(key);
    if (!env) {
        char *fallback = shellDefaultVariableValue(key);
        if (fallback) {
            if (out_is_set) {
                *out_is_set = true;
            }
            free(key);
            return fallback;
        }
    }
    if (out_is_set) {
        *out_is_set = (env != NULL);
    }
    free(key);
    if (!env) {
        return strdup("");
    }
    return strdup(env);
}

static char *shellLookupParameterValue(const char *name, size_t len) {
    return shellLookupParameterValueInternal(name, len, NULL);
}

static void shellFreeArrayValues(char **items, size_t count) {
    if (!items) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(items[i]);
    }
    free(items);
}

static bool shellAppendArrayValue(char ***items, size_t *count, size_t *capacity, char *value) {
    if (!items || !count || !capacity || !value) {
        free(value);
        return false;
    }
    if (*count == *capacity) {
        size_t new_capacity = *capacity ? (*capacity * 2) : 4;
        char **expanded = realloc(*items, new_capacity * sizeof(char *));
        if (!expanded) {
            free(value);
            return false;
        }
        *items = expanded;
        *capacity = new_capacity;
    }
    (*items)[(*count)++] = value;
    return true;
}

static char *shellParseNextArrayToken(char **cursor_ptr) {
    if (!cursor_ptr || !*cursor_ptr) {
        return NULL;
    }
    char *cursor = *cursor_ptr;
    char *token = NULL;
    size_t length = 0;
    size_t capacity = 0;
    while (*cursor) {
        unsigned char ch = (unsigned char)*cursor;
        if (isspace(ch)) {
            break;
        }
        if (ch == '\\') {
            if (cursor[1]) {
                shellBufferAppendChar(&token, &length, &capacity, cursor[1]);
                cursor += 2;
            } else {
                cursor++;
            }
            continue;
        }
        if (ch == '\'' || ch == '"') {
            char quote = (char)ch;
            cursor++;
            while (*cursor && *cursor != quote) {
                if (quote == '"' && *cursor == '\\' && cursor[1]) {
                    shellBufferAppendChar(&token, &length, &capacity, cursor[1]);
                    cursor += 2;
                } else {
                    shellBufferAppendChar(&token, &length, &capacity, *cursor);
                    cursor++;
                }
            }
            if (*cursor == quote) {
                cursor++;
            }
            continue;
        }
        shellBufferAppendChar(&token, &length, &capacity, (char)ch);
        cursor++;
    }
    if (!token) {
        token = strdup("");
        if (!token) {
            return NULL;
        }
    }
    *cursor_ptr = cursor;
    return token;
}

static bool shellParseArrayValues(const char *value, char ***out_items, size_t *out_count) {
    if (out_items) {
        *out_items = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!value) {
        return true;
    }
    const char *start = value;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    const char *end = value + strlen(value);
    while (end > start && isspace((unsigned char)end[-1])) {
        end--;
    }
    if (end > start && *start == '(' && end[-1] == ')') {
        start++;
        end--;
        while (start < end && isspace((unsigned char)*start)) {
            start++;
        }
        while (end > start && isspace((unsigned char)end[-1])) {
            end--;
        }
    }
    size_t span = (size_t)(end - start);
    if (span == 0) {
        return true;
    }
    char *copy = (char *)malloc(span + 1);
    if (!copy) {
        return false;
    }
    memcpy(copy, start, span);
    copy[span] = '\0';

    char *cursor = copy;
    char **items = NULL;
    size_t count = 0;
    size_t capacity = 0;
    while (*cursor) {
        while (*cursor && isspace((unsigned char)*cursor)) {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        char *token = shellParseNextArrayToken(&cursor);
        if (!token) {
            free(copy);
            shellFreeArrayValues(items, count);
            return false;
        }
        if (!shellAppendArrayValue(&items, &count, &capacity, token)) {
            free(copy);
            shellFreeArrayValues(items, count);
            return false;
        }
        while (*cursor && isspace((unsigned char)*cursor)) {
            cursor++;
        }
    }
    free(copy);
    if (out_items) {
        *out_items = items;
    } else {
        shellFreeArrayValues(items, count);
    }
    if (out_count) {
        *out_count = count;
    }
    return true;
}

static char *shellDecodeAssociativeKey(const char *text, size_t len) {
    if (!text) {
        return strdup("");
    }
    if (len == (size_t)-1) {
        len = strlen(text);
    }
    if (len >= 2 && text[0] == '"' && text[len - 1] == '"') {
        size_t inner_len = len - 2;
        char *decoded = (char *)malloc(inner_len + 1);
        if (!decoded) {
            return NULL;
        }
        size_t out_index = 0;
        for (size_t i = 1; i + 1 < len; ++i) {
            char ch = text[i];
            if (ch == '\\' && i + 1 < len - 1) {
                decoded[out_index++] = text[++i];
            } else {
                decoded[out_index++] = ch;
            }
        }
        decoded[out_index] = '\0';
        return decoded;
    }
    if (len >= 2 && text[0] == '\'' && text[len - 1] == '\'') {
        size_t inner_len = len - 2;
        char *decoded = (char *)malloc(inner_len + 1);
        if (!decoded) {
            return NULL;
        }
        if (inner_len > 0) {
            memcpy(decoded, text + 1, inner_len);
        }
        decoded[inner_len] = '\0';
        return decoded;
    }
    char *decoded = (char *)malloc(len + 1);
    if (!decoded) {
        return NULL;
    }
    size_t out_index = 0;
    for (size_t i = 0; i < len; ++i) {
        char ch = text[i];
        if (ch == '\\' && i + 1 < len) {
            decoded[out_index++] = text[++i];
        } else {
            decoded[out_index++] = ch;
        }
    }
    decoded[out_index] = '\0';
    return decoded;
}

static bool shellParseAssociativeArrayLiteral(const char *value,
                                              char ***out_keys,
                                              char ***out_values,
                                              size_t *out_count) {
    if (out_keys) {
        *out_keys = NULL;
    }
    if (out_values) {
        *out_values = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!value) {
        return true;
    }
    const char *start = value;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    const char *end = value + strlen(value);
    while (end > start && isspace((unsigned char)end[-1])) {
        end--;
    }
    if (end > start && *start == '(' && end[-1] == ')') {
        start++;
        end--;
        while (start < end && isspace((unsigned char)*start)) {
            start++;
        }
        while (end > start && isspace((unsigned char)end[-1])) {
            end--;
        }
    }
    size_t span = (size_t)(end - start);
    if (span == 0) {
        return true;
    }
    char *copy = (char *)malloc(span + 1);
    if (!copy) {
        return false;
    }
    memcpy(copy, start, span);
    copy[span] = '\0';

    char *cursor = copy;
    char **keys = NULL;
    char **values = NULL;
    size_t key_count = 0;
    size_t value_count = 0;
    size_t key_capacity = 0;
    size_t value_capacity = 0;

    while (*cursor) {
        while (*cursor && isspace((unsigned char)*cursor)) {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        if (*cursor != '[') {
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
        cursor++;
        char *key_start = cursor;
        bool in_single = false;
        bool in_double = false;
        while (*cursor) {
            char ch = *cursor;
            if (ch == '\\' && !in_single && cursor[1]) {
                cursor += 2;
                continue;
            }
            if (ch == '\'' && !in_double) {
                in_single = !in_single;
                cursor++;
                continue;
            }
            if (ch == '"' && !in_single) {
                in_double = !in_double;
                cursor++;
                continue;
            }
            if (!in_single && !in_double && ch == ']') {
                break;
            }
            cursor++;
        }
        if (*cursor != ']') {
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
        char *key_end = cursor;
        size_t raw_key_len = (size_t)(key_end - key_start);
        char *decoded_key = shellDecodeAssociativeKey(key_start, raw_key_len);
        if (!decoded_key) {
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
        cursor++;
        while (*cursor && isspace((unsigned char)*cursor)) {
            cursor++;
        }
        if (*cursor != '=') {
            free(decoded_key);
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
        cursor++;
        while (*cursor && isspace((unsigned char)*cursor)) {
            cursor++;
        }
        char *value_cursor = cursor;
        char *token = shellParseNextArrayToken(&value_cursor);
        if (!token) {
            free(decoded_key);
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
        cursor = value_cursor;
        if (!shellAppendArrayValue(&keys, &key_count, &key_capacity, decoded_key)) {
            free(token);
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
        if (!shellAppendArrayValue(&values, &value_count, &value_capacity, token)) {
            shellFreeArrayValues(keys, key_count);
            shellFreeArrayValues(values, value_count);
            free(copy);
            return false;
        }
    }

    while (*cursor && isspace((unsigned char)*cursor)) {
        cursor++;
    }
    if (*cursor != '\0') {
        shellFreeArrayValues(keys, key_count);
        shellFreeArrayValues(values, value_count);
        free(copy);
        return false;
    }

    free(copy);
    if (out_keys) {
        *out_keys = keys;
    } else {
        shellFreeArrayValues(keys, key_count);
    }
    if (out_values) {
        *out_values = values;
    } else {
        shellFreeArrayValues(values, value_count);
    }
    if (out_count) {
        *out_count = value_count;
    }
    return true;
}

static bool shellParseArrayLiteral(const char *value,
                                   char ***out_items,
                                   char ***out_keys,
                                   size_t *out_count,
                                   ShellArrayKind *out_kind) {
    if (out_items) {
        *out_items = NULL;
    }
    if (out_keys) {
        *out_keys = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (out_kind) {
        *out_kind = SHELL_ARRAY_KIND_INDEXED;
    }
    if (!value) {
        return true;
    }
    /* Keyed if the first element has the form, outside any quotes. */
    bool looks_associative = false;
    const char *first = value;
    while (*first && isspace((unsigned char)*first)) {
        first++;
    }
    if (*first == '(') {
        first++;
        while (*first && isspace((unsigned char)*first)) {
            first++;
        }
    }
    if (*first == '[') {
        size_t rest = strlen(first);
        size_t k = 1;
        while (k < rest && first[k] != ']') {
            size_t stop = k + 1;
            if (first[k] == '"') {
                stop = shellScanDoubleQuoted(first, rest, k + 1);
            } else if (first[k] == '\'') {
                stop = shellScanSingleQuoted(first, rest, k + 1);
            } else if (first[k] == '\\') {
                stop = k + 2;
            }
            if (stop == SHELL_SCAN_UNTERMINATED) {
                k = rest;
                break;
            }
            k = stop;
        }
        looks_associative = k < rest && k + 1 < rest && first[k + 1] == '=';
    }
    if (looks_associative) {
        char **keys = NULL;
        char **items = NULL;
        size_t count = 0;
        if (!shellParseAssociativeArrayLiteral(value, &keys, &items, &count)) {
            return false;
        }
        if (out_items) {
            *out_items = items;
        } else {
            shellFreeArrayValues(items, count);
        }
        if (out_keys) {
            *out_keys = keys;
        } else {
            shellFreeArrayValues(keys, count);
        }
        if (out_count) {
            *out_count = count;
        }
        if (out_kind) {
            *out_kind = SHELL_ARRAY_KIND_ASSOCIATIVE;
        }
        return true;
    }

    char **items = NULL;
    size_t count = 0;
    if (!shellParseArrayValues(value, &items, &count)) {
        return false;
    }
    if (out_items) {
        *out_items = items;
    } else {
        shellFreeArrayValues(items, count);
    }
    if (out_count) {
        *out_count = count;
    }
    if (out_kind) {
        *out_kind = SHELL_ARRAY_KIND_INDEXED;
    }
    if (out_keys) {
        *out_keys = NULL;
    }
    return true;
}

/* An index written plainly. With a 0 in front it is an expression, in octal. */
static bool shellSubscriptIsNumeric(const char *text) {
    if (!text || !isdigit((unsigned char)*text) || (*text == '0' && text[1])) {
        return false;
    }
    return text[strspn(text, "0123456789")] == '\0';
}

static void shellBufferAppendQuoted(char **buffer,
                                    size_t *length,
                                    size_t *capacity,
                                    const char *text) {
    shellBufferAppendChar(buffer, length, capacity, '"');
    if (text) {
        for (const char *cursor = text; *cursor; ++cursor) {
            unsigned char ch = (unsigned char)*cursor;
            if (ch == '"' || ch == '\\') {
                shellBufferAppendChar(buffer, length, capacity, '\\');
            }
            shellBufferAppendChar(buffer, length, capacity, (char)ch);
        }
    }
    shellBufferAppendChar(buffer, length, capacity, '"');
}

static char *shellBuildArrayLiteral(const ShellArrayVariable *var) {
    char *buffer = NULL;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferAppendChar(&buffer, &length, &capacity, '(');
    if (var) {
        for (size_t i = 0; i < var->count; ++i) {
            if (i > 0) {
                shellBufferAppendChar(&buffer, &length, &capacity, ' ');
            }
            const char *value = (var->values && var->values[i]) ? var->values[i] : "";
            if (var->kind == SHELL_ARRAY_KIND_ASSOCIATIVE) {
                const char *key = (var->keys && var->keys[i]) ? var->keys[i] : "";
                shellBufferAppendChar(&buffer, &length, &capacity, '[');
                shellBufferAppendQuoted(&buffer, &length, &capacity, key);
                shellBufferAppendChar(&buffer, &length, &capacity, ']');
                shellBufferAppendChar(&buffer, &length, &capacity, '=');
                shellBufferAppendQuoted(&buffer, &length, &capacity, value);
            } else {
                shellBufferAppendQuoted(&buffer, &length, &capacity, value);
            }
        }
    }
    shellBufferAppendChar(&buffer, &length, &capacity, ')');
    if (!buffer) {
        return strdup("()");
    }
    return buffer;
}

static void shellArrayRegistryAssignFromText(const char *name, const char *value) {
    if (!name) {
        return;
    }
    if (!value) {
        shellArrayRegistryRemove(name);
        return;
    }
    char **items = NULL;
    char **keys = NULL;
    size_t count = 0;
    ShellArrayKind kind = SHELL_ARRAY_KIND_INDEXED;
    if (!shellParseArrayLiteral(value, &items, &keys, &count, &kind)) {
        shellArrayRegistryRemove(name);
        return;
    }
    bool declared_associative = shellArrayIsKeyed(shellArrayRegistryFindConst(name));
    if (declared_associative && kind == SHELL_ARRAY_KIND_INDEXED) {
        /* m=(): it has nothing in it, and is what it was. `declare "m=(k v)"` has keys and values in turn. */
        shellArrayRegistryInitializeAssociative(name);
        for (size_t i = 0; i < count; i += 2) {
            shellArrayRegistrySetElement(name, items[i] ? items[i] : "", i + 1 < count ? items[i + 1] : "");
        }
        shellFreeArrayValues(items, count);
        return;
    }
    /* Only declare -A makes a keyed array: elsewhere a subscript is arithmetic, a=([1+1]=x). */
    if (kind == SHELL_ARRAY_KIND_ASSOCIATIVE && !declared_associative && keys) {
        for (size_t i = 0; i < count; ++i) {
            if (shellSubscriptIsNumeric(keys[i])) {
                continue;
            }
            long long index = 0;
            if (!shellArithmeticEvaluateText(keys[i], 0, &index, "")) {
                shellArithmeticExpansionFail();
                shellArrayRegistryStore(name, NULL, NULL, 0, SHELL_ARRAY_KIND_INDEXED);
                shellFreeArrayValues(items, count);
                shellFreeArrayValues(keys, count);
                return;
            }
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%lld", index);
            free(keys[i]);
            keys[i] = strdup(buffer);
        }
    }
    if (!shellArrayRegistryStore(name, items, keys, count, kind)) {
        shellArrayRegistryRemove(name);
    } else if (kind == SHELL_ARRAY_KIND_ASSOCIATIVE && !declared_associative && keys) {
        bool numeric = true;
        for (size_t i = 0; i < count && numeric; ++i) {
            numeric = shellSubscriptIsNumeric(keys[i]);
        }
        ShellArrayVariable *stored = shellArrayRegistryFindMutable(name);
        if (stored) {
            stored->sparse = numeric;
            if (numeric) {
                shellArraySortSparse(stored);
            }
        }
    }
    shellFreeArrayValues(items, count);
    if (keys) {
        shellFreeArrayValues(keys, count);
    }
}

/* From a plain list to keys, for an array whose indices are about to have gaps. */
static bool shellArrayMakeSparse(ShellArrayVariable *var) {
    char **keys = (char **)calloc(var->capacity ? var->capacity : 1, sizeof(char *));
    if (!keys) {
        return false;
    }
    for (size_t i = 0; i < var->count; ++i) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%zu", i);
        keys[i] = strdup(buffer);
    }
    var->keys = keys;
    var->kind = SHELL_ARRAY_KIND_ASSOCIATIVE;
    var->sparse = true;
    return true;
}

/* Whether declare -A made it. An indexed array with gaps has keys too, its indices. */
static bool shellArrayIsKeyed(const ShellArrayVariable *var) {
    return var && var->kind == SHELL_ARRAY_KIND_ASSOCIATIVE && !var->sparse;
}

/* One past the highest index, which negative subscripts count back from. */
static long long shellArrayEnd(const ShellArrayVariable *var) {
    if (!var || var->count == 0) {
        return 0;
    }
    return var->sparse ? strtoll(var->keys[var->count - 1], NULL, 10) + 1 : (long long)var->count;
}

/* The text an array has in the environment, or in its local: a local that hides it goes by that when it ends. */
static void shellArrayKeepText(const char *name, const ShellArrayVariable *var) {
    char *literal = shellBuildArrayLiteral(var);
    if (shellLocalScopeFind(name)) {
        shellLocalScopeAssignExisting(name, literal ? literal : "", true);
    } else {
        pscalEnvSet(name, literal ? literal : "");
        if (gShellVariableAttributeCount > 0) {
            shellVariableSetAttribute(name, 0, SHELL_VAR_ATTR_DECLARED);
        }
    }
    free(literal);
}

/* An element has been set or has gone. Writing the array's text for each one would take longer and longer as it grows,
 * and only a local that hides it, a value in front of a command and the like ask for it: see shellArrayFlushText. */
static void shellArrayChanged(const char *name, ShellArrayVariable *var) {
    if (var->text_is_old) {
        return;
    }
    const ShellLocalVariable *local = shellLocalScopeFind(name);
    const bool is_there = local ? local->is_array_literal && !local->no_value && !shellVariableAllExportEnabled()
                                : shellSafeGetenv(name) != NULL;
    if (!is_there) {
        shellArrayKeepText(name, var);
        return;
    }
    if (!local && gShellVariableAttributeCount > 0) {
        shellVariableSetAttribute(name, 0, SHELL_VAR_ATTR_DECLARED);
    }
    var->text_is_old = true;
}

static void shellArrayFlushText(const char *name) {
    ShellArrayVariable *var = shellArrayRegistryFindMutable(name);
    if (var && var->text_is_old) {
        shellArrayKeepText(var->name, var);
        var->text_is_old = false;
    }
}

typedef struct {
    unsigned long long index;
    char *key;
    char *value;
} ShellSparseElement;

static int shellCompareSparseElements(const void *lhs, const void *rhs) {
    const unsigned long long a = ((const ShellSparseElement *)lhs)->index;
    const unsigned long long b = ((const ShellSparseElement *)rhs)->index;
    return (a > b) - (a < b);
}

/* Index order, as ${a[@]} gives them. */
static void shellArraySortSparse(ShellArrayVariable *var) {
    ShellSparseElement *sorted = (ShellSparseElement *)malloc((var->count ? var->count : 1) * sizeof(*sorted));
    for (size_t i = 0; sorted && i < var->count; ++i) {
        sorted[i] = (ShellSparseElement){strtoull(var->keys[i], NULL, 10), var->keys[i], var->values[i]};
    }
    if (sorted) {
        qsort(sorted, var->count, sizeof(*sorted), shellCompareSparseElements);
    }
    for (size_t i = 0; sorted && i < var->count; ++i) {
        var->keys[i] = sorted[i].key;
        var->values[i] = sorted[i].value;
    }
    free(sorted);
}

/* unset 'a[1]': the other elements keep their indices, so the array turns keyed. */
static void shellArrayRegistryUnsetElement(const char *name, const char *subscript) {
    ShellArrayVariable *var = shellArrayRegistryFindMutable(name);
    if (!var) {
        return;
    }
    const size_t victim = shellArrayPlace(var, subscript);
    if (victim >= var->count) {
        return;
    }
    if (var->kind == SHELL_ARRAY_KIND_INDEXED && !shellArrayMakeSparse(var)) {
        return;
    }
    free(var->values[victim]);
    free(var->keys[victim]);
    const size_t behind = var->count - victim - 1;
    memmove(var->values + victim, var->values + victim + 1, behind * sizeof(char *));
    memmove(var->keys + victim, var->keys + victim + 1, behind * sizeof(char *));
    shellKeyIndexTakeOut(&var->index, victim);
    var->count--;
    shellArrayChanged(name, var);
}

static bool shellArrayRegistryInitializeAssociative(const char *name) {
    if (!name) {
        return false;
    }
    if (!shellAssociativeArraysSupported()) {
        errno = EINVAL;
        return false;
    }
    ShellArrayVariable *var = shellArrayRegistryFindMutable(name);
    if (!var) {
        var = shellArrayNewSlot(name);
        if (!var) {
            return false;
        }
    } else {
        shellArrayVariableClear(var);
    }
    var->kind = SHELL_ARRAY_KIND_ASSOCIATIVE;
    return true;
}

static bool shellReadonlyEnsureCapacity(size_t needed) {
    if (gShellReadonlyVarCapacity >= needed) {
        return true;
    }
    size_t new_capacity = gShellReadonlyVarCapacity ? (gShellReadonlyVarCapacity * 2) : 8;
    if (new_capacity < needed) {
        new_capacity = needed;
    }
    if (new_capacity > SIZE_MAX / sizeof(ShellReadonlyEntry)) {
        return false;
    }
    ShellReadonlyEntry *resized =
        (ShellReadonlyEntry *)realloc(gShellReadonlyVars, new_capacity * sizeof(ShellReadonlyEntry));
    if (!resized) {
        return false;
    }
    for (size_t i = gShellReadonlyVarCapacity; i < new_capacity; ++i) {
        resized[i].name = NULL;
    }
    gShellReadonlyVars = resized;
    gShellReadonlyVarCapacity = new_capacity;
    return true;
}

static ShellReadonlyEntry *shellReadonlyFindMutable(const char *name) {
    if (!name) {
        return NULL;
    }
    for (size_t i = 0; i < gShellReadonlyVarCount; ++i) {
        ShellReadonlyEntry *entry = &gShellReadonlyVars[i];
        if (entry->name && strcmp(entry->name, name) == 0) {
            return entry;
        }
    }
    return NULL;
}

static bool shellReadonlyContains(const char *name) {
    char *target = shellNameRefVariable(name);
    if (target) {
        const bool contains = shellReadonlyContains(target);
        free(target);
        return contains;
    }
    const ShellLocalVariable *local = shellLocalScopeFind(name);
    return local ? (local->attributes & SHELL_VAR_ATTR_READONLY) != 0
                 : (shellOwnVariableAttributes(name) & SHELL_VAR_ATTR_READONLY) || shellReadonlyFindMutable(name) != NULL;
}

static bool shellReadonlyAdd(const char *name) {
    if (!name || *name == '\0') {
        return false;
    }
    char *target = shellNameRefVariable(name);
    if (target) {
        const bool added = shellReadonlyAdd(target);
        free(target);
        return added;
    }
    ShellLocalVariable *local = shellLocalScopeFind(name);
    if (local) {
        local->attributes |= SHELL_VAR_ATTR_READONLY;
        return true;
    }
    if (shellReadonlyContains(name)) {
        return true;
    }
    if (!shellReadonlyEnsureCapacity(gShellReadonlyVarCount + 1)) {
        return false;
    }
    ShellReadonlyEntry *entry = &gShellReadonlyVars[gShellReadonlyVarCount++];
    entry->name = strdup(name);
    if (!entry->name) {
        gShellReadonlyVarCount--;
        return false;
    }
    return true;
}

static void shellReadonlySetErrorName(const char *name) {
    if (gShellReadonlyErrorName) {
        free(gShellReadonlyErrorName);
        gShellReadonlyErrorName = NULL;
    }
    if (name && *name) {
        gShellReadonlyErrorName = strdup(name);
    }
}

static const char *shellReadonlyGetErrorName(void) {
    return gShellReadonlyErrorName ? gShellReadonlyErrorName : "";
}

/* Whether a reference can take this. A circle, an element that would get a list or a subscript of its own, and a value
 * that names no variable are said, and the rest of the line goes. `target` is NULL for a reference that gets its
 * target now, from `value`. */
static bool shellNameRefTakes(const char *name, const char *target, const char *value, bool whole) {
    if (!target) {
        size_t name_len = 0, subscript_len = 0, end = 0;
        const char *subscript = NULL;
        if (shellParamParseName(value, strlen(value), &name_len, &subscript, &subscript_len, &end) && !value[end] &&
            !isdigit((unsigned char)value[0])) {
            return true;
        }
        shellReportRecoverableError(gShellCurrentVm, true, "`%s': not a valid identifier", value);
    } else if (*target && !(whole && strchr(target, '['))) {
        return true;
    } else if (*target) {
        shellReportRecoverableError(gShellCurrentVm, true, "%s: not a valid identifier", target);
    }
    (void)name;
    shellArithmeticExpansionFail();
    return false;
}

/* The key is worked out by now: an index in digits, or an associative array's key as it is. */
static bool shellArrayRegistrySetElement(const char *name,
                                         const char *subscript,
                                         const char *value) {
    if (!name || !subscript) {
        return false;
    }
    char *target = shellNameRefTarget(name);
    if (target) {
        const bool stored = shellNameRefTakes(name, target, NULL, true) && shellArrayRegistrySetElement(target, subscript, value);
        free(target);
        return stored || gShellExpansionFailed;
    }
    shellReadonlySetErrorName(NULL);
    if (shellReadonlyContains(name)) {
        errno = EPERM;
        shellReadonlySetErrorName(name);
        return false;
    }
    const char *text_value = value ? value : "";
    if (shellOwnVariableSetElement(name, subscript, text_value)) {
        return true;
    }
    ShellArrayVariable *var = shellArrayRegistryFindMutable(name);
    const bool is_new = !var;
    const bool was_exported = is_new && shellGlobalIsExported(name);
    if (is_new) {
        /* v=1; v[3]=x: what it held is element 0. */
        bool is_set = false;
        char *held = shellLookupParameterValueInternal(name, strlen(name), &is_set);
        var = shellArrayNewSlot(name);
        if (var && held && is_set && shellArrayMakeRoom(var)) {
            var->values[var->count++] = held;
            held = NULL;
        }
        free(held);
        if (!var) {
            return false;
        }
    }
    char *end = NULL;
    const unsigned long long index = strtoull(subscript, &end, 10);
    if (var->kind == SHELL_ARRAY_KIND_INDEXED) {
        if (end == subscript || *end != '\0' || *subscript == '-') {
            return false;
        }
        /* a[5]=x past the end leaves a gap. */
        if (index > var->count && !shellArrayMakeSparse(var)) {
            return false;
        }
    }
    const bool has_keys = var->kind == SHELL_ARRAY_KIND_ASSOCIATIVE;
    size_t at = shellArrayPlace(var, subscript);
    char *copy = strdup(text_value);
    if (at < var->count) {
        if (!copy) {
            return false;
        }
        free(var->values[at]);
        var->values[at] = copy;
    } else {
        char *key = has_keys ? strdup(subscript) : NULL;
        if (!copy || (has_keys && !key) || !shellArrayMakeRoom(var)) {
            free(copy);
            free(key);
            return false;
        }
        at = var->sparse ? shellArraySparsePlace(var, index) : var->count;
        const size_t behind = var->count - at;
        memmove(var->values + at + 1, var->values + at, behind * sizeof(char *));
        var->values[at] = copy;
        if (has_keys) {
            memmove(var->keys + at + 1, var->keys + at, behind * sizeof(char *));
            var->keys[at] = key;
        }
        var->count++;
        if (has_keys && !var->sparse) {
            shellKeyIndexAdd(&var->index, var->keys, var->count);
        }
    }

    shellArrayChanged(name, var);
    if (is_new && !shellLocalScopeFind(name)) {
        shellExportKeepArray(name, was_exported);
    }
    return true;
}

/* The elements of LITERAL, each with its subscript, go into the array that is there: a+=(x). */
static bool shellArrayAddElements(const char *name, const char *literal) {
    char **items = NULL;
    char **keys = NULL;
    size_t count = 0;
    ShellArrayKind kind = SHELL_ARRAY_KIND_INDEXED;
    if (!shellParseArrayLiteral(literal, &items, &keys, &count, &kind)) {
        return false;
    }
    bool ok = keys != NULL || count == 0;
    shellReadonlySetErrorName(NULL);
    if (shellReadonlyContains(name)) {
        errno = EPERM;
        shellReadonlySetErrorName(name);
        ok = false;
    }
    for (size_t i = 0; ok && i < count; ++i) {
        ok = shellArrayRegistrySetElement(name, keys[i], items[i]);
    }
    shellFreeArrayValues(items, count);
    shellFreeArrayValues(keys, count);
    return ok;
}

static bool shellAssignVariable(const char *name, const char *value, bool is_array_literal);

/* A value for a reference goes where that leads: to a variable, or to an element of one. */
static bool shellNameRefStore(const char *name, char *target, const char *value, bool is_array_literal) {
    if (!shellNameRefTakes(name, target, NULL, is_array_literal)) {
        return true;
    }
    char *subscript = shellNameRefCutSubscript(target);
    if (!subscript) {
        return shellAssignVariable(target, value, is_array_literal);
    }
    char *key = NULL;
    if (!shellParamSubscriptKeyChecked(target, strlen(target), subscript, strlen(subscript), &key)) {
        return true;
    }
    if (!key) {
        shellReportRecoverableError(gShellCurrentVm, true, "%s[%s]: bad array subscript", target, subscript);
        shellArithmeticExpansionFail();
        return true;
    }
    const bool stored = shellArrayRegistrySetElement(target, key, value);
    free(key);
    return stored;
}

static bool shellSetTrackedVariable(const char *name, const char *value, bool is_array_literal) {
    if (!name) {
        return false;
    }
    char *target = shellNameRefFollow(name, true);
    if (target) {
        const bool stored = shellNameRefStore(name, target, value, is_array_literal);
        free(target);
        return stored;
    }
    if (gShellNameRefSelfDepth == 0 && shellIsNameRef(name) && !shellNameRefTakes(name, NULL, value ? value : "", false)) {
        return true;
    }
    shellReadonlySetErrorName(NULL);
    if (shellReadonlyContains(name)) {
        errno = EPERM;
        shellReadonlySetErrorName(name);
        return false;
    }
    if (is_array_literal ? shellOwnVariableSetList(name, value ? value : "")
                         : shellOwnVariableIs(name, SHELL_OWN_IS_ARRAY) && shellOwnVariableSetElement(name, "0", value ? value : "")) {
        return true;
    }
    ShellLocalVariable *local_entry = shellLocalScopeFind(name);
    if (!local_entry &&
        (gShellRuntime.pipeline_subshell_active || gShellRuntime.local_scope_active) &&
        shellLocalScopeDepth() > 0) {
        if (!shellLocalScopeSetOnCurrentFrame(name, value ? value : "", is_array_literal)) {
            errno = ENOMEM;
            return false;
        }
        local_entry = shellLocalScopeFind(name);
    }
    if (local_entry) {
        if (shellLocalScopeAssignExisting(name, value ? value : "", is_array_literal)) {
            if (is_array_literal) {
                const char *local_text = local_entry->value ? local_entry->value : "";
                shellArrayRegistryAssignFromText(name, local_text);
            } else {
                shellArrayRegistryRemove(name);
            }
            if (strcmp(name, "EXSH_LAST_STATUS") == 0) {
                const char *text = value ? value : "";
                if (pscalEnvSet(name, text) != 0) {
                    return false;
                }
            }
            return true;
        }
        errno = ENOMEM;
        return false;
    }
    const char *text = value ? value : "";
    if (gShellVariableAttributeCount > 0) {
        shellVariableSetAttribute(name, 0, SHELL_VAR_ATTR_DECLARED);
    }
    const char *current = shellSafeGetenv(name);
    bool is_new = current == NULL;
    if ((is_new || strcmp(current, text) != 0) && pscalEnvSet(name, text) != 0) {
        return false;
    }
    shellDebugSwitchesNoteName(name);
    shellFuncNestNoteName(name);
    if (is_new) {
        shellExportNoteNewVariable(name);
    }
    if (gShellRuntime.allexport_enabled) {
        shellExportMarkExported(name);
    }
    if (is_array_literal) {
        shellExportKeepArray(name, shellGlobalIsExported(name));
        const char *current = shellSafeGetenv(name);
        shellArrayRegistryAssignFromText(name, current);
    } else {
        shellArrayRegistryRemove(name);
    }
    return true;
}

/* declare -i a=(1+1 2): the literal with each element as the variable's attributes have it, or NULL if they
 * change nothing. */
static char *shellLiteralWithAttributes(const char *name, const char *literal, const char *builtin_name) {
    if (!shellVariableHasAttribute(name, SHELL_VAR_ATTR_INTEGER | SHELL_VAR_ATTR_LOWER | SHELL_VAR_ATTR_UPPER | SHELL_VAR_ATTR_CAPITAL)) {
        return NULL;
    }
    ShellArrayVariable var;
    memset(&var, 0, sizeof(var));
    if (!shellParseArrayLiteral(literal, &var.values, &var.keys, &var.count, &var.kind)) {
        return NULL;
    }
    for (size_t i = 0; i < var.count && !gShellExpansionFailed; ++i) {
        char *attributed = shellApplyVariableAttributesFor(name, var.values[i] ? var.values[i] : "", builtin_name);
        if (attributed) {
            free(var.values[i]);
            var.values[i] = attributed;
        }
    }
    char *result = shellBuildArrayLiteral(&var);
    shellFreeArrayValues(var.values, var.count);
    if (var.keys) {
        shellFreeArrayValues(var.keys, var.count);
    }
    return result;
}

/* What a script assigns by name: an array takes a plain value as its element 0 and keeps the others,
 * a=(x y); read a. A value in front of a command, or put back after it, is the whole variable
 * (shellSetTrackedVariable). */
static bool shellAssignVariable(const char *name, const char *value, bool is_array_literal) {
    if (!is_array_literal && shellArrayRegistryFindConst(name)) {
        return shellArrayRegistrySetElement(name, "0", value);
    }
    return shellSetTrackedVariable(name, value, is_array_literal);
}

static void shellNoteGlobIgnore(const char *value);
static void shellNoteTraceFile(const char *text);

static void shellUnsetTrackedVariable(const char *name) {
    if (!name) {
        return;
    }
    char *target = shellNameRefVariable(name);
    if (target) {
        if (*target) {
            shellUnsetTrackedVariable(target);
        }
        free(target);
        return;
    }
    if (shellLocalScopeUnset(name)) {
        return;
    }
    pscalEnvUnset(name);
    if (strcmp(name, "GLOBIGNORE") == 0) {
        shellNoteGlobIgnore(NULL);
    } else if (strcmp(name, "BASH_XTRACEFD") == 0) {
        shellNoteTraceFile(NULL);
    }
    shellOwnVariableForget(name);
    shellDebugSwitchesNoteName(name);
    if (strcmp(name, "IFS") == 0) {
        gShellIfsUnset = true;
    }
    shellExportForget(name);
    shellArrayRegistryRemove(name);
}

static void shellDirectoryStackReportError(VM *vm, const char *builtin, const char *message) {
    const char *label = (builtin && *builtin) ? builtin : "shell";
    const char *detail = (message && *message) ? message : "unknown error";
    if (vm) {
        runtimeError(vm, "%s: %s", label, detail);
    } else {
        fprintf(stderr, "%s: %s\n", label, detail);
    }
}

static void shellDirectoryStackReportErrno(VM *vm, const char *builtin) {
    shellDirectoryStackReportError(vm, builtin, strerror(errno));
}

static void shellDirectoryStackReportPath(VM *vm, const char *builtin, const char *path, int err) {
    char message[PATH_MAX + 128];
    snprintf(message, sizeof(message), "%s: %s", path, strerror(err));
    shellDirectoryStackReportError(vm, builtin, message);
}

static bool shellDirectoryStackUpdateEnvironment(const char *old_cwd, const char *new_cwd);

static bool shellDirectoryStackEnsureCapacity(size_t needed) {
    if (gShellRuntime.dir_stack_capacity >= needed) {
        return true;
    }
    size_t new_capacity = gShellRuntime.dir_stack_capacity ? (gShellRuntime.dir_stack_capacity * 2) : 4;
    if (new_capacity < needed) {
        new_capacity = needed;
    }
    if (new_capacity > SIZE_MAX / sizeof(char *)) {
        return false;
    }
    char **resized = (char **)realloc(gShellRuntime.dir_stack, new_capacity * sizeof(char *));
    if (!resized) {
        return false;
    }
    for (size_t i = gShellRuntime.dir_stack_capacity; i < new_capacity; ++i) {
        resized[i] = NULL;
    }
    gShellRuntime.dir_stack = resized;
    gShellRuntime.dir_stack_capacity = new_capacity;
    return true;
}

static bool shellDirectoryStackEnsureInitialised(VM *vm, const char *builtin) {
    if (gShellRuntime.dir_stack_initialised && gShellRuntime.dir_stack_count > 0) {
        return true;
    }
    if (gShellRuntime.dir_stack_count > 0) {
        gShellRuntime.dir_stack_initialised = true;
        return true;
    }
    char cwd[PATH_MAX];
    const char *initial_path = NULL;
    if (SHELL_GETCWD(cwd, sizeof(cwd))) {
        initial_path = cwd;
    }
    if (!initial_path || *initial_path == '\0') {
        const char *home = shellSafeGetenv("PSCALI_REAL_HOME");
        if (!home || !*home) {
            home = shellSafeGetenv("HOME");
        }
        initial_path = (home && *home) ? home : ".";
    }
    char resolved[PATH_MAX];
    const char *expanded_path = initial_path;
#if defined(PSCAL_TARGET_IOS)
    char virtual_expanded[PATH_MAX];
    if (pathTruncateExpand(initial_path, virtual_expanded, sizeof(virtual_expanded))) {
        expanded_path = virtual_expanded;
    }
#endif
    const char *source_path = expanded_path;
    if (realpath(expanded_path, resolved)) {
        source_path = resolved;
    }
#if defined(PSCAL_TARGET_IOS)
    {
        char logBuf[PATH_MAX * 2];
        snprintf(logBuf, sizeof(logBuf),
                 "[exsh] init dir stack: PSCALI_REAL_HOME=%s HOME=%s expanded=%s resolved=%s",
                 shellSafeGetenv("PSCALI_REAL_HOME") ? shellSafeGetenv("PSCALI_REAL_HOME") : "(null)",
                 shellSafeGetenv("HOME") ? shellSafeGetenv("HOME") : "(null)",
                 expanded_path,
                 source_path);
        pscalRuntimeDebugLog(logBuf);
    }
#endif
    char *copy = strdup(source_path);
    if (!copy) {
        shellDirectoryStackReportError(vm, builtin, "out of memory");
        shellUpdateStatus(1);
        return false;
    }
    if (!shellDirectoryStackEnsureCapacity(1)) {
        free(copy);
        shellDirectoryStackReportError(vm, builtin, "out of memory");
        shellUpdateStatus(1);
        return false;
    }
    gShellRuntime.dir_stack[0] = copy;
    gShellRuntime.dir_stack_count = 1;
    gShellRuntime.dir_stack_initialised = true;
    if (!shellDirectoryStackUpdateEnvironment(NULL, gShellRuntime.dir_stack[0])) {
        const char *readonly = shellReadonlyGetErrorName();
        if (errno == EPERM && readonly && *readonly) {
            char buffer[256];
            snprintf(buffer, sizeof(buffer), "%s: readonly variable", readonly);
            shellDirectoryStackReportError(vm, builtin, buffer);
        } else {
            shellDirectoryStackReportErrno(vm, builtin);
        }
        free(gShellRuntime.dir_stack[0]);
        gShellRuntime.dir_stack[0] = NULL;
        gShellRuntime.dir_stack_count = 0;
        gShellRuntime.dir_stack_initialised = false;
        shellUpdateStatus(1);
        return false;
    }
    return true;
}

static bool shellDirectoryStackAssignTopOwned(char *path) {
    if (!path) {
        path = strdup("");
        if (!path) {
            return false;
        }
    }
    size_t needed = (gShellRuntime.dir_stack_count > 0) ? gShellRuntime.dir_stack_count : 1;
    if (!shellDirectoryStackEnsureCapacity(needed)) {
        free(path);
        return false;
    }
    if (gShellRuntime.dir_stack_count == 0) {
        gShellRuntime.dir_stack[0] = path;
        gShellRuntime.dir_stack_count = 1;
    } else {
        char *old = gShellRuntime.dir_stack[0];
        gShellRuntime.dir_stack[0] = path;
        free(old);
    }
    gShellRuntime.dir_stack_initialised = true;
    return true;
}

static bool shellDirectoryStackUpdateEnvironment(const char *old_cwd, const char *new_cwd) {
    const char *new_value = new_cwd;
    const char *old_value = old_cwd;
#if defined(PSCAL_TARGET_IOS)
    char new_visible[PATH_MAX];
    char old_visible[PATH_MAX];
    if (new_cwd) {
        new_value = shellVisiblePath(new_cwd, new_visible, sizeof(new_visible));
    }
    if (old_cwd) {
        old_value = shellVisiblePath(old_cwd, old_visible, sizeof(old_visible));
    }
#endif
    if (new_value) {
        if (!shellSetTrackedVariable("PWD", new_value, false)) {
            return false;
        }
    }
    if (old_value) {
        if (!shellSetTrackedVariable("OLDPWD", old_value, false)) {
            if (new_value) {
                const char *current = shellSafeGetenv("PWD");
                if (!current || strcmp(current, old_value) != 0) {
                    (void)shellSetTrackedVariable("PWD", old_value, false);
                }
            }
            return false;
        }
    }
    return true;
}

static PSCAL_THREAD_LOCAL bool gShellCdPhysical = false;

#if !defined(PSCAL_TARGET_IOS)
static bool shellPathIsCurrentDirectory(const char *path) {
    struct stat a;
    struct stat b;
    return stat(path, &a) == 0 && stat(".", &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* Bash follows the path as written, so /tmp stays /tmp where that is a link and `..`
 * goes back up the way it came. base is the logical directory a relative target starts from. */
static bool shellLogicalPath(const char *base, const char *target, char *out, size_t out_size) {
    char joined[PATH_MAX * 2];
    if (target[0] == '/') {
        snprintf(joined, sizeof(joined), "%s", target);
    } else {
        snprintf(joined, sizeof(joined), "%s/%s", base, target);
    }
    size_t length = 0;
    out[length++] = '/';
    char *save = NULL;
    for (char *part = strtok_r(joined, "/", &save); part; part = strtok_r(NULL, "/", &save)) {
        if (strcmp(part, ".") == 0) {
            continue;
        }
        if (strcmp(part, "..") == 0) {
            while (length > 1 && out[length - 1] != '/') {
                length--;
            }
            if (length > 1) {
                length--;
            }
            continue;
        }
        size_t n = strlen(part);
        if (length + n + 2 >= out_size) {
            return false;
        }
        if (length > 1) {
            out[length++] = '/';
        }
        memcpy(out + length, part, n);
        length += n;
    }
    out[length] = '\0';
    return true;
}
#endif

static bool shellDirectoryStackChdir(VM *vm,
                                     const char *builtin,
                                     const char *target,
                                     char **out_new_cwd,
                                     char **out_old_cwd) {
    if (!target) {
        shellDirectoryStackReportError(vm, builtin, "expected directory path");
        shellUpdateStatus(1);
        return false;
    }
    /* bash's `cd ""` stays put, though an empty path itself names nothing. */
    if (!target[0]) {
        target = ".";
    }
    char old_cwd[PATH_MAX];
    if (!SHELL_GETCWD(old_cwd, sizeof(old_cwd))) {
        shellDirectoryStackReportErrno(vm, builtin);
        shellUpdateStatus(1);
        return false;
    }
#if !defined(PSCAL_TARGET_IOS)
    /* The directory we are in, as $PWD names it if that still holds. */
    char logical_base[PATH_MAX];
    const char *pwd = shellSafeGetenv("PWD");
    if (pwd && pwd[0] == '/' && strlen(pwd) < sizeof(logical_base) && shellPathIsCurrentDirectory(pwd)) {
        snprintf(logical_base, sizeof(logical_base), "%s", pwd);
    } else {
        snprintf(logical_base, sizeof(logical_base), "%s", old_cwd);
    }
#endif
#if !defined(PSCAL_TARGET_IOS)
    /* `cd ..` from a link goes back the way it came, so the logical path goes first. */
    char logical[PATH_MAX];
    bool have_logical = !gShellCdPhysical && shellLogicalPath(logical_base, target, logical, sizeof(logical));
    bool went_logical = have_logical && SHELL_CHDIR(logical) == 0;
#else
    bool went_logical = false;
#endif
    if (!went_logical && SHELL_CHDIR(target) != 0) {
        const int err = errno;
#if defined(PSCAL_TARGET_IOS)
        char logBuf[PATH_MAX + 64];
        snprintf(logBuf, sizeof(logBuf), "[exsh] chdir failed target=%s errno=%d", target, err);
        pscalRuntimeDebugLog(logBuf);
#endif
        shellDirectoryStackReportPath(vm, builtin, target, err);
        shellUpdateStatus(1);
        return false;
    }
    char new_cwd[PATH_MAX];
    if (!SHELL_GETCWD(new_cwd, sizeof(new_cwd))) {
        shellDirectoryStackReportErrno(vm, builtin);
        shellUpdateStatus(1);
        (void)SHELL_CHDIR(old_cwd);
        return false;
    }
#if !defined(PSCAL_TARGET_IOS)
    if (went_logical) {
        snprintf(new_cwd, sizeof(new_cwd), "%s", logical);
    }
    if (logical_base[0]) {
        snprintf(old_cwd, sizeof(old_cwd), "%s", logical_base);
    }
#else
    /* A task's folder is the name that it came by, links and all. */
    char real[PATH_MAX];
    if (gShellCdPhysical && realpath(new_cwd, real) && strcmp(real, new_cwd) != 0 && SHELL_CHDIR(real) == 0) {
        snprintf(new_cwd, sizeof(new_cwd), "%s", real);
    }
#endif
    char *new_copy = strdup(new_cwd);
    if (!new_copy) {
        shellDirectoryStackReportError(vm, builtin, "out of memory");
        shellUpdateStatus(1);
        (void)SHELL_CHDIR(old_cwd);
        return false;
    }
    char *old_copy = NULL;
    if (out_old_cwd) {
        old_copy = strdup(old_cwd);
        if (!old_copy) {
            shellDirectoryStackReportError(vm, builtin, "out of memory");
            shellUpdateStatus(1);
            free(new_copy);
            (void)SHELL_CHDIR(old_cwd);
            return false;
        }
    }
    if (out_new_cwd) {
        *out_new_cwd = new_copy;
    } else {
        free(new_copy);
    }
    if (out_old_cwd) {
        *out_old_cwd = old_copy;
    }
    return true;
}

static void shellDirectoryStackWriteEntry(const char *entry) {
    if (!entry) {
        return;
    }
    const char *home = shellSafeGetenv("HOME");
    size_t home_len = home ? strlen(home) : 0;
    if (home_len > 0 && strncmp(entry, home, home_len) == 0 &&
        (entry[home_len] == '\0' || entry[home_len] == '/')) {
        fputs("~", stdout);
        const char *suffix = entry + home_len;
        if (*suffix == '/') {
            suffix++;
            if (*suffix) {
                fputs("/", stdout);
                fputs(suffix, stdout);
            }
        }
        return;
    }
    fputs(entry, stdout);
}

static void shellDirectoryStackPrint(void) {
    if (!gShellRuntime.dir_stack || gShellRuntime.dir_stack_count == 0) {
        fputs("\n", stdout);
        return;
    }
    for (size_t i = 0; i < gShellRuntime.dir_stack_count; ++i) {
        const char *entry = gShellRuntime.dir_stack[i] ? gShellRuntime.dir_stack[i] : "";
        shellDirectoryStackWriteEntry(entry);
        if (i + 1 < gShellRuntime.dir_stack_count) {
            fputs(" ", stdout);
        }
    }
    fputs("\n", stdout);
}

static char *shellJoinArrayValuesWithSeparator(char **items, size_t count, char separator) {
    char *joined = NULL;
    size_t length = 0;
    size_t capacity = 0;
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            shellBufferAppendChar(&joined, &length, &capacity, separator);
        }
        shellBufferAppendString(&joined, &length, &capacity, items && items[i] ? items[i] : "");
    }
    if (!joined) {
        joined = strdup("");
    }
    return joined;
}

/* The value kept under a key, or NULL if there is none. A plain variable is its own element 0. */
static char *shellElementValue(const char *name, size_t name_len, const char *key) {
    const ShellArrayVariable *var = shellArrayRegistryLookup(name, name_len);
    if (!var) {
        bool is_set = false;
        char *value = shellLookupParameterValueInternal(name, name_len, &is_set);
        if (is_set && strcmp(key, "0") == 0) {
            return value;
        }
        free(value);
        return NULL;
    }
    const size_t at = shellArrayPlace(var, key);
    return at < var->count ? strdup(var->values && var->values[at] ? var->values[at] : "") : NULL;
}
