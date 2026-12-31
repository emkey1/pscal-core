/* Auto-generated include: shell builtins exposed to the VM. Included from shell.c. */
#include "shell/runner.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include "runtime/vproc/vproc.h"
#include "runtime/vproc/vproc_tree.h"
#include <sys/types.h>
#include <sys/stat.h>
#if defined(PSCAL_TARGET_IOS)
#include "common/path_virtualization.h"
#include "common/path_truncate.h"
#include "smallclue/smallclue.h"
#include "runtime/vproc/vproc.h"
#endif
#if !defined(PSCAL_TAB_TITLE_SUPPORT)
#if defined(PSCAL_TARGET_IOS) || (defined(TARGET_OS_MACCATALYST) && TARGET_OS_MACCATALYST)
#define PSCAL_TAB_TITLE_SUPPORT 1
#endif
#endif
#if defined(PSCAL_TAB_TITLE_SUPPORT)
extern int PSCALRuntimeSetTabTitle(const char *title);
extern int PSCALRuntimeSetTabStartupCommand(const char *command);
#endif
#include <pthread.h>
#include <sys/ioctl.h>
#include <setjmp.h>
static bool shellToolTcgetattr(int fd, struct termios *termios) {
    if (!termios) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    if (vprocIoctlShim(fd, TIOCGETA, termios) == 0) {
        return true;
    }
#ifdef TCGETS
    if (vprocIoctlShim(fd, TCGETS, termios) == 0) {
        return true;
    }
#endif
#endif
    return tcgetattr(fd, termios) == 0;
}

static void shellNoteLastWord(const char *word);

/* Not a flush: a line typed while a tool ran is still waiting in the terminal, on its way
 * to the next prompt. */
#define SHELL_TOOL_RESTORE_ACTION TCSADRAIN

static bool shellToolTcsetattr(int fd, int action, const struct termios *termios) {
    if (!termios) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    /* Not an int: TIOCSETAW has its top bit set, and would arrive sign-extended. */
    unsigned long cmd = 0;
#if defined(TCSETS)
    switch (action) {
        case TCSANOW:
            cmd = TCSETS;
            break;
        case TCSADRAIN:
            cmd = TCSETSW;
            break;
        case TCSAFLUSH:
            cmd = TCSETSF;
            break;
        default:
            cmd = 0;
            break;
    }
#elif defined(TIOCSETA)
    switch (action) {
        case TCSANOW:
            cmd = TIOCSETA;
            break;
        case TCSADRAIN:
            cmd = TIOCSETAW;
            break;
        case TCSAFLUSH:
            cmd = TIOCSETAF;
            break;
        default:
            cmd = 0;
            break;
    }
#endif
    if (cmd != 0 && vprocIoctlShim(fd, cmd, (void *)termios) == 0) {
        return true;
    }
#endif
    return tcsetattr(fd, action, termios) == 0;
}

/* Puts back the modes a tool found, only where the tool left them changed. Setting them
 * unchanged is still a terminal change, and from a background job (`pascal x &`) it stops
 * the job with SIGTTOU, as on Linux, so the job never ends. */
static bool shellToolRestoreTermios(int fd, const struct termios *saved) {
    struct termios now;
    if (saved && shellToolTcgetattr(fd, &now) &&
        now.c_iflag == saved->c_iflag && now.c_oflag == saved->c_oflag &&
        now.c_cflag == saved->c_cflag && now.c_lflag == saved->c_lflag &&
        memcmp(now.c_cc, saved->c_cc, sizeof(now.c_cc)) == 0 &&
        cfgetispeed(&now) == cfgetispeed(saved) && cfgetospeed(&now) == cfgetospeed(saved)) {
        return true;
    }
    return shellToolTcsetattr(fd, SHELL_TOOL_RESTORE_ACTION, saved);
}

#ifdef PSCAL_TARGET_IOS
#include <signal.h>
#include <dirent.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include "common/pascal_state.h"
#include "clike/state.h"
#include "rea/state.h"
#include "rea/frontend_hooks.h"
extern bool pscalRuntimeConsumeSigint(void);
extern bool pscalRuntimeConsumeSigtstp(void);
extern char **environ;
extern void pscalShowGwinMessage(const char *message);
extern void pscalEditorDump(void);

typedef struct {
    struct sigaction sigint;
    struct sigaction sigquit;
    struct sigaction sigterm;
    struct sigaction sigtstp;
    struct sigaction sigabrt;
    struct sigaction sigsegv;
    sigset_t sigmask;
    bool have_sigint;
    bool have_sigquit;
    bool have_sigterm;
    bool have_sigtstp;
    bool have_sigabrt;
    bool have_sigsegv;
    bool have_sigmask;
} ShellSignalBackup;

typedef struct {
    int saved_fds[3];
    bool saved_valid[3];
} ShellStdFdBackup;

static void shellSaveSignalState(ShellSignalBackup *backup) {
    if (!backup) {
        return;
    }
    memset(backup, 0, sizeof(*backup));
    backup->have_sigint = (sigaction(SIGINT, NULL, &backup->sigint) == 0);
    backup->have_sigquit = (sigaction(SIGQUIT, NULL, &backup->sigquit) == 0);
    backup->have_sigterm = (sigaction(SIGTERM, NULL, &backup->sigterm) == 0);
    backup->have_sigtstp = (sigaction(SIGTSTP, NULL, &backup->sigtstp) == 0);
    backup->have_sigabrt = (sigaction(SIGABRT, NULL, &backup->sigabrt) == 0);
    backup->have_sigsegv = (sigaction(SIGSEGV, NULL, &backup->sigsegv) == 0);
    backup->have_sigmask = (pthread_sigmask(SIG_SETMASK, NULL, &backup->sigmask) == 0);
}

static void shellRestoreSignalState(const ShellSignalBackup *backup) {
    if (!backup) {
        return;
    }
    if (backup->have_sigint) {
        sigaction(SIGINT, &backup->sigint, NULL);
    }
    if (backup->have_sigquit) {
        sigaction(SIGQUIT, &backup->sigquit, NULL);
    }
    if (backup->have_sigterm) {
        sigaction(SIGTERM, &backup->sigterm, NULL);
    }
    if (backup->have_sigtstp) {
        sigaction(SIGTSTP, &backup->sigtstp, NULL);
    }
    if (backup->have_sigabrt) {
        sigaction(SIGABRT, &backup->sigabrt, NULL);
    }
    if (backup->have_sigsegv) {
        sigaction(SIGSEGV, &backup->sigsegv, NULL);
    }
    if (backup->have_sigmask) {
        pthread_sigmask(SIG_SETMASK, &backup->sigmask, NULL);
    }
}

static void shellSaveStandardFds(ShellStdFdBackup *backup) {
    if (!backup) {
        return;
    }
    memset(backup, 0, sizeof(*backup));
    int targets[3] = { STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO };
    for (int i = 0; i < 3; ++i) {
        int fd = dup(targets[i]);
        if (fd >= 0) {
            shellSlotFcntl(fd, F_SETFD, FD_CLOEXEC);
            backup->saved_fds[i] = fd;
            backup->saved_valid[i] = true;
        } else {
            backup->saved_fds[i] = -1;
            backup->saved_valid[i] = false;
        }
    }
}

static void shellRestoreStandardFds(ShellStdFdBackup *backup, bool dbg) {
    if (!backup) {
        return;
    }
    int targets[3] = { STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO };
    for (int i = 0; i < 3; ++i) {
        if (!backup->saved_valid[i] || backup->saved_fds[i] < 0) {
            continue;
        }
        if (dup2(backup->saved_fds[i], targets[i]) >= 0) {
            shellResetStandardStream(targets[i]);
        } else if (dbg) {
            fprintf(stderr,
                    "[tool-inline] restore fd=%d failed err=%s\n",
                    targets[i],
                    strerror(errno));
        }
        close(backup->saved_fds[i]);
        backup->saved_fds[i] = -1;
        backup->saved_valid[i] = false;
    }
}

static void shellInvalidateFrontendState(FrontendKind kind) {
    switch (kind) {
        case FRONTEND_KIND_PASCAL:
            pascalInvalidateGlobalState();
            break;
        case FRONTEND_KIND_CLIKE:
            clikeInvalidateGlobalState();
            break;
        case FRONTEND_KIND_REA:
        case FRONTEND_KIND_AETHER:
            /* Through the hooks: this thread's Aether run has registries of its own. */
            reaFrontendInvalidateGlobalState();
            break;
        case FRONTEND_KIND_SHELL:
            pascalInvalidateGlobalState();
            break;
        default:
            pascalInvalidateGlobalState();
            break;
    }
}
#endif

#if defined(PSCAL_TARGET_IOS)
#undef stdin
#undef stdout
#undef stderr
#define stdin shellVprocStdin()
#define stdout shellVprocStdout()
#define stderr shellVprocStderr()
#define printf(...) fprintf(stdout, __VA_ARGS__)
#define puts(text) shellVprocPuts((text))
#define putchar(ch) fputc((ch), stdout)
#define perror(label) shellVprocPerror((label))
#endif

/* A job, or a stage of more than one. */
static bool shellMetadataRunsApart(Value meta) {
    if (VALUE_TYPE(meta) != TYPE_STRING || !AS_STRING(meta)) {
        return false;
    }
    return strncmp(AS_STRING(meta), "bg=1;", 5) == 0 ||
           (gShellRuntime.pipeline.active && gShellRuntime.pipeline.stage_count > 1 &&
            !shellStageRunsHere(strstr(AS_STRING(meta), ";tail=1") && !strstr(AS_STRING(meta), ";sub=1")));
}

/* How many words went before this call, or -1 for one with all of its own. */
static long shellHeldWordsBefore(int arg_count, const Value *args) {
    const char *mark = arg_count > 0 && VALUE_TYPE(args[0]) == TYPE_STRING ? AS_STRING(args[0]) : NULL;
    return mark && strncmp(mark, "held=", 5) == 0 ? strtol(mark + 5, NULL, 10) : -1;
}

static bool shellHeldWordsReserve(ShellHeldWords *held, size_t extra) {
    if (held->count + extra > held->capacity) {
        size_t capacity = (held->count + extra) * 2;
        Value *grown = (Value *)realloc(held->items, capacity * sizeof(Value));
        if (!grown) {
            return false;
        }
        held->items = grown;
        held->capacity = capacity;
    }
    return true;
}

Value vmBuiltinShellHoldWords(VM *vm, int arg_count, Value *args) {
    ShellHeldWords *held = &gShellHeldWords;
    long before = shellHeldWordsBefore(arg_count, args);
    if (before == 0) {
        /* What an earlier list left when its command was skipped. */
        shellHeldWordsFree(held);
    }
    if (before < 0 || (size_t)before != held->count || !shellHeldWordsReserve(held, (size_t)arg_count - 1)) {
        runtimeError(vm, "shell: a list of words was lost");
        return makeVoid();
    }
    for (int i = 1; i < arg_count; ++i) {
        held->items[held->count++] = makeCopyOfValue(&args[i]);
    }
    return makeVoid();
}

static Value shellCallWithHeldWords(VM *vm, int arg_count, Value *args, VmBuiltinFn run) {
    long before = shellHeldWordsBefore(arg_count, args);
    if (before < 0) {
        return run(vm, arg_count, args);
    }
    ShellHeldWords held = gShellHeldWords;
    memset(&gShellHeldWords, 0, sizeof(gShellHeldWords));
    Value result = makeVoid();
    if ((size_t)before != held.count || !shellHeldWordsReserve(&held, (size_t)arg_count - 1)) {
        runtimeError(vm, "shell: a list of words was lost");
    } else {
        /* The call's own stay the call's. */
        memcpy(held.items + held.count, args + 1, (size_t)(arg_count - 1) * sizeof(Value));
        result = run(vm, (int)before + arg_count - 1, held.items);
    }
    shellHeldWordsFree(&held);
    return result;
}

/* $PIPESTATUS after a command. A pipeline has left its stages there. Anything else is a list of one. */
static void shellNotePipeStatus(void) {
    if (gShellPipeStatusFresh) {
        gShellPipeStatusFresh = false;
    } else if (!gShellRuntime.pipeline.active) {
        gShellPipeStatus[0] = gShellRuntime.last_status;
        gShellPipeStatusCount = 1;
    }
}

/* False when the trap ended the shell: its `exit` comes before the command, which doesn't run. */
static bool shellDebugTrapLetsRun(const Value *metadata) {
    if (!shellTrapIsLive(&gShellDebugTrap)) {
        return true;
    }
    const char *line = VALUE_TYPE(*metadata) == TYPE_STRING && AS_STRING(*metadata)
                           ? strstr(AS_STRING(*metadata), "line=")
                           : NULL;
    if (line && atoi(line + 5) > 0) {
        gShellCurrentCommandLine = atoi(line + 5);
    }
    bool exit_before_trap = gShellExitRequested;
    shellRuntimeRunDebugTrap();
    return !gShellExitRequested || exit_before_trap;
}

static Value shellExecCall(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    const Value *outer_args = gShellCommandArgs;
    const int outer_arg_count = gShellCommandArgCount;
    Value result = makeVoid();
    /* After break or continue the rest of the body goes by without running, its words
     * included: `x=$(cmd)` must not run cmd. */
    if (shellLoopSkipActive()) {
        goto cleanup;
    }
    shellCollectJobs();
    if (shellCommandTextIsWanted()) {
        shellKeepCommandText(shellCommandTextOf(args, arg_count));
    }
    if (arg_count > 0 && !shellDebugTrapLetsRun(&args[0])) {
        goto cleanup;
    }
    if (gShellRuntime.traps_running == 0) {
        gShellCommandArgs = args;
        gShellCommandArgCount = arg_count;
    }
    ShellCommand cmd;
    /* A job's or stage's words failing is its own failure: under bash it has forked by then, so it
     * reports, ends with status 1 and the shell goes on. The rest of the pipeline runs, and the
     * shell waits for it: ended here, it would pull the pipeline from under the stages started. */
    gShellExpandingJobWords = arg_count > 0 && shellMetadataRunsApart(args[0]);
    const int subshell_level = gShellRuntime.subshell_level;
    if (gShellExpandingJobWords && !gShellRuntime.pipeline.active) {
        gShellRuntime.subshell_level++; /* echo $BASH_SUBSHELL & */
    }
    bool built = shellBuildCommand(vm, arg_count, args, &cmd);
    gShellRuntime.subshell_level = subshell_level;
    bool job_failed = !built && gShellExpandingJobWords && gShellExpansionFailed;
    gShellExpandingJobWords = false;
    if (job_failed) {
        built = shellBuildCommand(vm, 1, args, &cmd);
        cmd.ran_command_substitution = true;
    }
    if (!built) {
        goto cleanup;
    }
    /* What runs apart has its arguments to itself, and `$_` stays as it was. */
    bool runs_apart = cmd.background || (gShellRuntime.pipeline.active && gShellRuntime.pipeline.stage_count > 1 &&
                                         !shellStageRunsHere(cmd.is_pipeline_tail && !cmd.is_subshell));
    char *last_word = (!runs_apart && cmd.argc > 0 && cmd.argv && cmd.argv[cmd.argc - 1] &&
                       strcmp(cmd.argv[0], "__shell_double_bracket") != 0)
                          ? strdup(cmd.argv[cmd.argc - 1])
                          : NULL;
#if defined(PSCAL_TARGET_IOS)
    /* A builtin is the subshell itself. A program is a child of it under bash, even when it runs on
     * this thread, as an applet or frontend does: only that program dies of SIGPIPE. */
    bool runs_as_program = !shellStageRunsShellCode(&cmd) && cmd.argc > 0 && cmd.argv && cmd.argv[0] &&
                           (!shellNameRunsInShell(cmd.argv[0]) || shellCommandBuiltinRunsProgram(&cmd));
#endif
    const bool no_words = cmd.argc == 0;
    result = shellExecuteCommand(vm, &cmd);
    if (last_word) {
        free(gShellLastWord);
        gShellLastWord = last_word;
    } else if (!runs_apart && no_words) {
        shellNoteLastWord(""); /* x=5: no word at all */
    }
    shellNotePipeStatus();
    shellProcessSubstitutionsFinish(vm);
#if defined(PSCAL_TARGET_IOS)
    /* SIGPIPE cannot end one thread, and a builtin writing here is the subshell itself. Ignored or
     * trapped, the write only failed and the subshell goes on. */
    bool closed_pipe = vprocConsumeClosedPipe();
    ShellTrapAction pipe_action = shellRuntimeGetSignalTrapAction(SIGPIPE);
    if (closed_pipe && !runs_as_program && pipe_action != SHELL_TRAP_ACTION_IGNORE &&
        (!gShellRuntime.in_subshell || pipe_action == SHELL_TRAP_ACTION_COMMAND)) {
        /* A builtin such as echo or printf is an applet here, and the kernel ended only its own
         * task. Under bash it is the shell, which takes the signal: by default the shell ends
         * before its next command, as after `kill -PIPE $$`, and a trap runs. */
        (void)vprocKillShim(shellRuntimeOwnPid(), SIGPIPE);
        /* Trapped, bash's builtin lives on and its write fails: it says so, with status 1. Its
         * applet's task took SIGPIPE's default, as a new task does with a caught signal. */
        if (pipe_action == SHELL_TRAP_ACTION_COMMAND && gShellRuntime.last_status == 128 + SIGPIPE) {
            shellReportRecoverableError(vm, true, "%s: write error: %s",
                                        (cmd.argc > 0 && cmd.argv && cmd.argv[0]) ? cmd.argv[0] : "write",
                                        strerror(EPIPE));
            shellUpdateStatus(1);
            if (gShellPipeStatusCount > 0) {
                gShellPipeStatus[gShellPipeStatusCount - 1] = 1;
            }
        }
    } else if (closed_pipe && gShellRuntime.in_subshell && pipe_action == SHELL_TRAP_ACTION_DEFAULT) {
        shellUpdateStatus(128 + SIGPIPE);
        if (gShellPipeStatusCount > 0) {
            gShellPipeStatus[gShellPipeStatusCount - 1] = 128 + SIGPIPE;
        }
        if (!runs_as_program) {
            shellRuntimeRequestExit();
            if (vm) {
                vm->exit_requested = true;
            }
        }
    }
#endif
    /* A trap runs as soon as the command is done, in the function it was in: `kill -USR1 $$`
     * may be the last thing that function does, or the script. */
    if (!gShellRuntime.pipeline.active) {
        shellRuntimeProcessPendingSignals();
    }

cleanup:
    gShellCommandArgs = outer_args;
    gShellCommandArgCount = outer_arg_count;
    shellRestoreCurrentVm(previous_vm);
    return result;
}

Value vmBuiltinShellExec(VM *vm, int arg_count, Value *args) {
    return shellCallWithHeldWords(vm, arg_count, args, shellExecCall);
}

/* Starts a compound command as one command: see shellRunBody. */
Value vmBuiltinShellExecBody(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();
    if ((arg_count != 2 && arg_count != 3) || VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "shell exec: expected a compiled body and metadata");
        shellUpdateStatus(1);
        goto cleanup;
    }
    if (shellLoopSkipActive()) {
        goto cleanup;
    }
    shellCollectJobs();
    /* A simple job's words as written name it, and it is a simple command for a DEBUG trap too. A
     * compound one has none of its own. */
    bool has_label = arg_count == 3 && VALUE_TYPE(args[2]) == TYPE_STRING && AS_STRING(args[2]);
    if (has_label && shellCommandTextIsWanted()) {
        shellKeepCommandText(strdup(AS_STRING(args[2])));
    }
    if (has_label && !shellDebugTrapLetsRun(&args[0])) {
        goto cleanup;
    }
    ShellCommand cmd;
    if (!shellBuildCommand(vm, 1, &args[1], &cmd)) {
        shellUpdateStatus(1);
        goto cleanup;
    }
    char *name = strdup(has_label ? AS_STRING(args[2]) : "(subshell)");
    if (!shellCommandAppendArgOwned(&cmd, name)) {
        runtimeError(vm, "shell exec: out of memory");
        shellUpdateStatus(1);
        shellFreeCommand(&cmd);
        goto cleanup;
    }
    cmd.body = (ShellCompiledFunction *)AS_POINTER(args[0]);
#if defined(PSCAL_TARGET_IOS)
    const bool runs_here = shellStageRunsHere(cmd.is_pipeline_tail && !cmd.is_subshell);
    cmd.body_state = runs_here ? NULL : shellBodyStateCapture();
    if (!cmd.body_state && !runs_here) {
        runtimeError(vm, "shell exec: out of memory");
        shellUpdateStatus(1);
        shellFreeCommand(&cmd);
        goto cleanup;
    }
#endif
    result = shellExecuteCommand(vm, &cmd);
    shellNotePipeStatus();
    if (!gShellRuntime.pipeline.active) {
        shellRuntimeProcessPendingSignals();
    }

cleanup:
    shellRestoreCurrentVm(previous_vm);
    return result;
}

Value vmBuiltinShellPipeline(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();
    char *merge_pattern = NULL;
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0])) {
        runtimeError(vm, "shell pipeline: expected metadata string");
        goto cleanup;
    }
    if (shellLoopSkipActive()) {
        goto cleanup;
    }
    const char *meta = AS_STRING(args[0]);
    size_t stages = 0;
    size_t debug_traps = 0;
    bool negated = false;
    bool async = false;
    const char *cursor = meta;
    ShellMetaField field;
    while (shellMetaNextField(&cursor, &field)) {
        if (shellMetaKeyIs(&field, "stages")) {
            stages = (size_t)strtoul(field.value, NULL, 10);
        } else if (shellMetaKeyIs(&field, "negated")) {
            shellMetaBool(&field, &negated);
        } else if (shellMetaKeyIs(&field, "async")) {
            shellMetaBool(&field, &async);
        } else if (shellMetaKeyIs(&field, "merge")) {
            free(merge_pattern);
            merge_pattern = strndup(field.value, field.value_len);
        } else if (shellMetaKeyIs(&field, "dbg")) {
            debug_traps = (size_t)strtoul(field.value, NULL, 10);
        }
    }
    /* What the one body that a background pipeline runs in on iOS holds: its copy of the trap is
     * not the shell's. */
    for (size_t i = 0; i < debug_traps; ++i) {
        shellRuntimeRunDebugTrap();
    }
    bool skip_pipeline = false;
    ShellPipelineContext *ctx = &gShellRuntime.pipeline;
    if (ctx->active && stages == 1 && !negated) {
        bool has_merge = false;
        if (merge_pattern) {
            for (const char *p = merge_pattern; *p; ++p) {
                if (*p != '0') {
                    has_merge = true;
                    break;
                }
            }
        }
        if (!has_merge) {
            skip_pipeline = true;
        }
    }

    if (!skip_pipeline) {
        if (stages == 0) {
            runtimeError(vm, "shell pipeline: invalid stage count");
            free(merge_pattern);
            goto cleanup;
        }
        if (!shellEnsurePipeline(stages, negated)) {
            runtimeError(vm, "shell pipeline: unable to allocate context");
            free(merge_pattern);
            shellGiveUpCommand(1);
            goto cleanup;
        }
        ctx->async = async;

        if (merge_pattern) {
            size_t pattern_len = strlen(merge_pattern);
            for (size_t i = 0; i < stages; ++i) {
                bool merge = false;
                if (i < pattern_len) {
                    merge = (merge_pattern[i] == '1');
                }
                if (ctx->merge_stderr && i < stages) {
                    ctx->merge_stderr[i] = merge;
                }
            }
        }
    }

    free(merge_pattern);
    merge_pattern = NULL;

cleanup:
    shellRestoreCurrentVm(previous_vm);
    return result;
}

static Value shellArithmeticCall(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();

    bool dispatch_mode = (arg_count >= 2 && VALUE_TYPE(args[0]) == TYPE_STRING);

    if (dispatch_mode) {
        shellCollectJobs();
        ShellCommand cmd;
        memset(&cmd, 0, sizeof(cmd));

        const char *meta = AS_STRING(args[0]);
        if (!meta) {
            runtimeError(vm, "((: expected metadata");
            shellUpdateStatus(1);
            goto dispatch_cleanup;
        }

        shellParseMetadata(meta, &cmd);
        if (cmd.line > 0) {
            gShellCurrentCommandLine = cmd.line;
        }

        if (VALUE_TYPE(args[1]) != TYPE_STRING) {
            runtimeError(vm, "((: expected expression");
            shellUpdateStatus(1);
            goto dispatch_cleanup;
        }

        const char *expression = AS_STRING(args[1]) ? AS_STRING(args[1]) : "";

        char *name_copy = strdup("__shell_arithmetic");
        if (!name_copy) {
            runtimeError(vm, "((: out of memory");
            shellUpdateStatus(1);
            goto dispatch_cleanup;
        }
        if (!shellCommandAppendArgOwned(&cmd, name_copy)) {
            runtimeError(vm, "((: unable to build command");
            shellUpdateStatus(1);
            goto dispatch_cleanup;
        }

        char *expr_copy = strdup(expression);
        if (!expr_copy) {
            runtimeError(vm, "((: out of memory");
            shellUpdateStatus(1);
            goto dispatch_cleanup;
        }
        if (!shellCommandAppendArgOwned(&cmd, expr_copy)) {
            runtimeError(vm, "((: unable to build command");
            shellUpdateStatus(1);
            goto dispatch_cleanup;
        }

        for (int i = 2; i < arg_count; ++i) {
            Value entry = args[i];
            if (VALUE_TYPE(entry) != TYPE_STRING || !AS_STRING(entry)) {
                runtimeError(vm, "((: invalid redirection");
                shellUpdateStatus(1);
                goto dispatch_cleanup;
            }
            if (!shellAddRedirection(&cmd, AS_STRING(entry))) {
                runtimeError(vm, "((: invalid redirection");
                shellUpdateStatus(1);
                goto dispatch_cleanup;
            }
        }

        char *command_text = NULL;
        if (shellCommandTextIsWanted() && asprintf(&command_text, "((%s))", expression) >= 0) {
            shellKeepCommandText(command_text);
        }
        if (!shellDebugTrapLetsRun(&args[0])) {
            goto dispatch_cleanup;
        }
        result = shellExecuteCommand(vm, &cmd);
        shellNotePipeStatus();
        goto cleanup;

dispatch_cleanup:
        shellFreeCommand(&cmd);
        goto cleanup;
    }

    if (arg_count < 1) {
        runtimeError(vm, "((: expected expression");
        shellUpdateStatus(1);
        goto cleanup;
    }

    if (VALUE_TYPE(args[0]) != TYPE_STRING) {
        runtimeError(vm, "((: expected expression");
        shellUpdateStatus(1);
        goto cleanup;
    }

    const char *expression = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";

    long long expr_value = 0;
    if (!shellArithmeticEvaluate(expression, &expr_value, "((")) {
        shellMarkArithmeticError();
        shellUpdateStatus(1);
        goto cleanup;
    }

    shellUpdateStatus(expr_value != 0 ? 0 : 1);

cleanup:
    shellRestoreCurrentVm(previous_vm);
    return result;
}

Value vmBuiltinShellArithmetic(VM *vm, int arg_count, Value *args) {
    return shellCallWithHeldWords(vm, arg_count, args, shellArithmeticCall);
}

Value vmBuiltinShellAnd(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    (void)arg_count;
    (void)args;
    if (gShellRuntime.last_status != 0) {
        shellUpdateStatus(gShellRuntime.last_status);
    }
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

Value vmBuiltinShellOr(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    (void)arg_count;
    (void)args;
    if (gShellRuntime.last_status == 0) {
        shellUpdateStatus(0);
    }
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

typedef struct {
    ShellExecRedirBackup *backups;
    size_t backup_count;
    bool failed;
} ShellSubshellFrame;

/* Per thread: on iOS a pipeline stage or a nested exsh runs a VM of its own on a
 * worker thread, and these frames restore that thread's descriptors. */
static _Thread_local ShellSubshellFrame *gShellSubshellStack = NULL;
static _Thread_local size_t gShellSubshellStackSize = 0;
static _Thread_local size_t gShellSubshellStackCapacity = 0;

static bool shellSubshellStackPush(ShellExecRedirBackup *backups, size_t backup_count, bool failed) {
    if (gShellSubshellStackSize >= gShellSubshellStackCapacity) {
        size_t new_cap = (gShellSubshellStackCapacity == 0) ? 4 : (gShellSubshellStackCapacity * 2);
        ShellSubshellFrame *resized = (ShellSubshellFrame *)realloc(gShellSubshellStack, new_cap * sizeof(ShellSubshellFrame));
        if (!resized) {
            return false;
        }
        gShellSubshellStack = resized;
        gShellSubshellStackCapacity = new_cap;
    }
    ShellSubshellFrame *slot = &gShellSubshellStack[gShellSubshellStackSize++];
    slot->backups = backups;
    slot->backup_count = backup_count;
    slot->failed = failed;
    return true;
}

static ShellSubshellFrame shellSubshellStackPop(void) {
    ShellSubshellFrame frame = {0};
    if (gShellSubshellStackSize == 0) {
        return frame;
    }
    frame = gShellSubshellStack[--gShellSubshellStackSize];
    if (gShellSubshellStackSize == 0) {
        free(gShellSubshellStack);
        gShellSubshellStack = NULL;
        gShellSubshellStackCapacity = 0;
    }
    return frame;
}

static void shellSubshellFrameClose(ShellSubshellFrame *frame) {
    if (frame->backups) {
        shellFlushStandardStreams();
        shellRestoreExecRedirections(frame->backups, frame->backup_count);
        shellFreeExecRedirBackups(frame->backups, frame->backup_count);
        frame->backups = NULL;
    }
}

size_t shellRuntimeRedirectScopeDepth(void) {
    return gShellSubshellStackSize;
}

/* return and exit stop a chunk before it reaches a scope's mode=leave, so the
 * caller of the chunk closes what was left open. Each restores what the one inside it
 * replaced, so a loop started inside a scope ends first. */
void shellRuntimeUnwindRedirectScopes(size_t depth) {
    while (gShellSubshellStackSize > depth) {
        while (!gShellExitRequested && gShellLoopStackSize > 0 &&
               shellLoopTop()->scope_depth >= gShellSubshellStackSize) {
            shellLoopPopFrameFlushed();
        }
        ShellSubshellFrame frame = shellSubshellStackPop();
        shellSubshellFrameClose(&frame);
    }
}

Value vmHostShellScopeIsReady(VM *vm) {
    (void)vm;
    return makeBoolean(gShellSubshellStackSize > 0 &&
                       !gShellSubshellStack[gShellSubshellStackSize - 1].failed);
}

/* A body's own redirections are final: nothing runs after them, not even its EXIT trap,
 * so what they replaced is let go of now. A saved copy would keep the caller's stdout open
 * for as long as the body runs, and whoever reads that pipe would wait for a background job
 * that sent its output elsewhere. A host runs a body in a forked child. On iOS it has a vproc of
 * its own, whose slots end with it. */
static void shellDropFinalRedirBackups(const char *meta, ShellExecRedirBackup **backups, size_t *count) {
    if (!meta || !strstr(meta, "final=1")) {
        return;
    }
    shellFreeExecRedirBackups(*backups, *count);
    *backups = NULL;
    *count = 0;
}

/* The redirections of a compound command, around its whole body. A redirection
 * that fails reports the error and fails the command, without running the body
 * and without ending the script. */
static Value shellSubshellCall(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    const char *meta = (arg_count > 0 && VALUE_TYPE(args[0]) == TYPE_STRING) ? AS_STRING(args[0]) : "";
    bool leave = (meta && strstr(meta, "mode=leave") != NULL);
    if (leave) {
        ShellSubshellFrame frame = shellSubshellStackPop();
        shellSubshellFrameClose(&frame);
        shellRestoreCurrentVm(previous_vm);
        return makeVoid();
    }

    ShellCommand cmd;
    memset(&cmd, 0, sizeof(cmd));
    bool ok = true;
    ShellExecRedirBackup *backups = NULL;
    size_t backup_count = 0;
    bool skipping = shellLoopSkipActive();
    for (int i = 1; i < arg_count && !skipping; ++i) {
        Value entry = args[i];
        if (VALUE_TYPE(entry) != TYPE_STRING || !AS_STRING(entry)) {
            ok = false;
            break;
        }
        if (!shellAddRedirection(&cmd, AS_STRING(entry))) {
            ok = false;
            break;
        }
    }
    if (ok && cmd.redir_count > 0) {
        shellNoteChunkLine(vm);
        shellFlushStandardStreams();
        if (!shellApplyExecRedirections(&cmd, &backups, &backup_count)) {
            ok = false;
        } else {
            shellDropFinalRedirBackups(meta, &backups, &backup_count);
        }
    }
    if (cmd.redirs) {
        shellFreeRedirections(&cmd);
        cmd.redirs = NULL;
        cmd.redir_count = 0;
    }
    if (!shellSubshellStackPush(backups, backup_count, !ok)) {
        if (backups) {
            shellRestoreExecRedirections(backups, backup_count);
            shellFreeExecRedirBackups(backups, backup_count);
        }
        runtimeError(vm, "shell: out of memory");
        ok = false;
    }
    if (!ok) {
        shellUpdateStatus(1);
    }
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

Value vmBuiltinShellSubshell(VM *vm, int arg_count, Value *args) {
    return shellCallWithHeldWords(vm, arg_count, args, shellSubshellCall);
}

static bool shellLoopCommandTake(ShellLoopCommand *command, const Value *words, size_t count) {
    if (count == 0) {
        return true;
    }
    command->words = (char **)calloc(count, sizeof(char *));
    for (; command->words && command->word_count < count; ++command->word_count) {
        const Value *word = &words[command->word_count];
        char *copy = strdup(VALUE_TYPE(*word) == TYPE_STRING && AS_STRING(*word) ? AS_STRING(*word) : "");
        if (!copy) {
            break;
        }
        command->words[command->word_count] = copy;
    }
    return command->word_count == count;
}

/* `for x in a "b c"`, for set -x. */
static char *shellLoopHeaderAsWritten(const char *word, const char *name, const Value *words, size_t count) {
    char *header = NULL;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferAppendString(&header, &length, &capacity, word);
    shellBufferAppendChar(&header, &length, &capacity, ' ');
    shellBufferAppendString(&header, &length, &capacity, name);
    shellBufferAppendString(&header, &length, &capacity, " in");
    for (size_t i = 0; i < count; ++i) {
        const char *text = VALUE_TYPE(words[i]) == TYPE_STRING && AS_STRING(words[i]) ? AS_STRING(words[i]) : "";
        (void)shellDecodeWordSpec(text, &text, NULL, NULL, NULL);
        char *written = shellWordAsWritten(text, strlen(text));
        shellBufferAppendChar(&header, &length, &capacity, ' ');
        shellBufferAppendString(&header, &length, &capacity, written ? written : "");
        free(written);
    }
    return header;
}

/* Before each value: `set -x` shows it, and it is a command for a DEBUG trap. */
static void shellLoopTellHeader(const ShellLoopFrame *frame) {
    const char *header = frame->trace_header ? frame->trace_header : "for";
    if (gShellRuntime.xtrace_enabled) {
        shellTraceLine("%s", header);
    }
    if (shellCompoundIsWatched()) {
        shellCompoundStarts("", header, "");
    }
}

/* How wide a menu may be: what COLUMNS says, else the window, else 80. */
static int shellMenuWidth(void) {
    const char *columns = shellSafeGetenv("COLUMNS");
    const long asked = columns ? strtol(columns, NULL, 10) : 0;
    if (asked > 0 && asked <= INT_MAX) {
        return (int)asked;
    }
    struct winsize size;
#if defined(PSCAL_TARGET_IOS)
    const bool known = vprocIoctlShim(STDERR_FILENO, TIOCGWINSZ, &size) == 0;
#else
    const bool known = ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0;
#endif
    return known && size.ws_col > 0 ? size.ws_col : 80;
}

static int shellTextWidth(const char *text) {
    const size_t len = strlen(text);
    int width = 0;
    for (size_t at = 0; at < len;) {
        size_t bytes = 1;
        width += shellGlyphWidth(text + at, len - at, &bytes);
        at += bytes;
    }
    return width;
}

/* What `select` offers, on standard error: down the columns, as many as fit, with tabs between them. One line alone
 * would hide that they are to pick from, so then each has a line of its own. */
static void shellSelectShowMenu(const ShellLoopFrame *frame) {
    const int count = (int)frame->for_count;
    int widest = 0;
    for (int i = 0; i < count; ++i) {
        const int width = shellTextWidth(frame->for_values[i]);
        widest = width > widest ? width : widest;
    }
    const int number = snprintf(NULL, 0, "%d", count);
    const int column = widest + number + 4;
    int columns = shellMenuWidth() / column;
    columns = columns > 0 ? columns : 1;
    int rows = (count + columns - 1) / columns;
    rows = rows == 1 ? count : rows;
    const int first_number = snprintf(NULL, 0, "%d", rows);
    char *menu = NULL;
    size_t length = 0;
    size_t capacity = 0;
    for (int row = 0; row < rows; ++row) {
        int start = 0;
        for (int i = row; i < count; i += rows, start += column) {
            char head[32];
            const int digits = i == row ? first_number : number;
            snprintf(head, sizeof(head), "%*d) ", digits, i + 1);
            shellBufferAppendString(&menu, &length, &capacity, head);
            shellBufferAppendString(&menu, &length, &capacity, frame->for_values[i]);
            int at = start + digits + 2 + shellTextWidth(frame->for_values[i]);
            const int next = start + column;
            while (i + rows < count && at < next) {
                const bool tab = next / 8 > at / 8;
                shellBufferAppendChar(&menu, &length, &capacity, tab ? '\t' : ' ');
                at += tab ? 8 - at % 8 : 1;
            }
        }
        shellBufferAppendChar(&menu, &length, &capacity, '\n');
    }
    shellFdPrintf(STDERR_FILENO, "%s", menu ? menu : "");
    free(menu);
}

/* Asks until an answer comes that isn't empty, and gives the variable what it picks: nothing for an answer that is no
 * number of the menu. False at the end of the input, and the loop is over with status 1. */
static bool shellSelectNext(VM *vm, ShellLoopFrame *frame) {
    bool picked = false;
    shellRuntimeEnterCondition();
    while (!picked) {
        if (frame->shows_menu) {
            shellSelectShowMenu(frame);
        }
        frame->shows_menu = false;
        const char *prompt = shellSafeGetenv("PS3");
        fflush(stdout);
        shellFdPrintf(STDERR_FILENO, "%s", prompt ? prompt : "#? ");
        (void)vmBuiltinShellRead(vm, 0, NULL);
        const char *reply = shellSafeGetenv("REPLY");
        if (gShellRuntime.last_status != 0 || !reply) {
            putchar('\n');
            fflush(stdout);
            break;
        }
        frame->shows_menu = *reply == '\0';
        if (*reply) {
            char *end = NULL;
            errno = 0;
            const long long number = strtoll(reply, &end, 10);
            const bool is_number = end != reply && errno == 0 && end[strspn(end, " \t\n")] == '\0';
            const bool known = is_number && number >= 1 && (unsigned long long)number <= frame->for_count;
            picked = shellAssignLoopVariable(vm, frame->for_variable, known ? frame->for_values[number - 1] : "");
            break;
        }
    }
    shellUpdateStatus(picked ? 0 : 1);
    shellRuntimeLeaveCondition();
    frame->for_active = picked;
    frame->status = picked ? frame->status : 1;
    return picked;
}

static Value shellLoopCall(VM *vm, int arg_count, Value *args) {
    shellNoteChunkLine(vm);
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();
    const char *meta = NULL;
    if (arg_count > 0 && VALUE_TYPE(args[0]) == TYPE_STRING && AS_STRING(args[0])) {
        meta = AS_STRING(args[0]);
    }

    ShellLoopKind kind = SHELL_LOOP_KIND_WHILE;
    bool until_flag = false;
    bool is_select = false;
    size_t redir_count = 0;
    ShellLoopCommand condition = {0};
    ShellLoopCommand body = {0};
    size_t condition_words = 0;
    size_t body_words = 0;
    if (meta && *meta) {
        char *copy = strdup(meta);
        if (copy) {
            /* strtok keeps its place per process, and on iOS another thread can start a loop now. */
            char *save = NULL;
            for (char *token = strtok_r(copy, ";", &save); token; token = strtok_r(NULL, ";", &save)) {
                char *eq = strchr(token, '=');
                if (eq) {
                    *eq = '\0';
                    const char *key = token;
                    const char *value = eq + 1;
                    if (strcmp(key, "mode") == 0) {
                        if (strcasecmp(value, "for") == 0) {
                            kind = SHELL_LOOP_KIND_FOR;
                        } else if (strcasecmp(value, "select") == 0) {
                            kind = SHELL_LOOP_KIND_FOR;
                            is_select = true;
                        } else if (strcasecmp(value, "cfor") == 0) {
                            kind = SHELL_LOOP_KIND_CFOR;
                        } else if (strcasecmp(value, "until") == 0) {
                            kind = SHELL_LOOP_KIND_UNTIL;
                        } else if (strcasecmp(value, "while") == 0) {
                            kind = SHELL_LOOP_KIND_WHILE;
                        }
                    } else if (strcmp(key, "until") == 0) {
                        until_flag = (strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0);
                    } else if (strcmp(key, "redirs") == 0) {
                        char *endptr = NULL;
                        unsigned long parsed = strtoul(value ? value : "0", &endptr, 10);
                        if (endptr && *endptr == '\0') {
                            redir_count = (size_t)parsed;
                        }
                    } else if (strcmp(key, "condkind") == 0) {
                        condition.kind = (ShellLoopCommandKind)atoi(value);
                    } else if (strcmp(key, "condwords") == 0) {
                        condition_words = (size_t)strtoul(value, NULL, 10);
                    } else if (strcmp(key, "condline") == 0) {
                        condition.line = atoi(value);
                    } else if (strcmp(key, "bodykind") == 0) {
                        body.kind = (ShellLoopCommandKind)atoi(value);
                    } else if (strcmp(key, "bodywords") == 0) {
                        body_words = (size_t)strtoul(value, NULL, 10);
                    } else if (strcmp(key, "bodyline") == 0) {
                        body.line = atoi(value);
                    }
                }
            }
            free(copy);
        }
    }
    if (kind != SHELL_LOOP_KIND_FOR && until_flag) {
        kind = SHELL_LOOP_KIND_UNTIL;
    }

    bool parent_skip = shellLoopSkipActive();
    ShellLoopFrame *frame = shellLoopPushFrame(kind);
    if (!frame) {
        runtimeError(vm, "shell loop: out of memory");
        shellRestoreCurrentVm(previous_vm);
        shellUpdateStatus(1);
        return result;
    }

    frame->is_select = is_select;
    frame->shows_menu = is_select;
    frame->scope_depth = gShellSubshellStackSize;
    frame->skip_body = parent_skip;
    frame->keep_status = parent_skip;
    frame->break_pending = false;
    frame->continue_pending = false;
    ShellCommand redir_cmd;
    memset(&redir_cmd, 0, sizeof(redir_cmd));
    ShellExecRedirBackup *redir_backups = NULL;
    size_t redir_backup_count = 0;

    bool ok = true;
    bool asks = false;

    int payload_total = (arg_count > 0) ? arg_count - 1 : 0;
    size_t meta_payload = condition_words + body_words;
    if ((size_t)payload_total < redir_count + meta_payload) {
        runtimeError(vm, "shell loop: redirection metadata mismatch");
        ok = false;
        if ((size_t)payload_total >= meta_payload) {
            redir_count = (size_t)payload_total - meta_payload;
        } else {
            redir_count = 0;
        }
    }
    int payload_without_redirs = payload_total - (int)redir_count - (int)meta_payload;
    if (payload_without_redirs < 0) {
        payload_without_redirs = 0;
    }
    int payload_cursor = 1 + (int)meta_payload;
    int redir_start_index = arg_count - (int)redir_count;
    if (redir_start_index < payload_cursor) {
        redir_start_index = payload_cursor;
    }

    if (kind == SHELL_LOOP_KIND_FOR) {
        bool bad_for_name = false;
        if (payload_without_redirs < 1 || payload_cursor >= redir_start_index ||
            VALUE_TYPE(args[payload_cursor]) != TYPE_STRING || !AS_STRING(args[payload_cursor])) {
            runtimeError(vm, "shell loop: expected iterator name");
            ok = false;
        } else {
            const char *spec = AS_STRING(args[payload_cursor]);
            const char *text = spec;
            const char *word_meta = NULL;
            size_t word_meta_len = 0;
            uint8_t word_flags = 0;
            if (!shellDecodeWordSpec(spec, &text, &word_flags, &word_meta, &word_meta_len)) {
                text = spec ? spec : "";
            }
            frame->for_variable = strdup(text ? text : "");
            if (!frame->for_variable) {
                ok = false;
            } else if (!parent_skip && !shellIsValidEnvName(frame->for_variable)) {
                /* The loop doesn't run and the script goes on, with status 1 and whatever `set -e`
                 * says. The loop ends at its first advance, as one started under a skip does, and
                 * leaves the status alone. */
                if (vm->chunk && vm->chunk->lines && vm->lastInstruction) {
                    gShellCurrentCommandLine = vm->chunk->lines[vm->lastInstruction - vm->chunk->code];
                }
                shellReportRecoverableError(vm, true, "`%s': not a valid identifier", frame->for_variable);
                shellRuntimeEnterCondition();
                shellUpdateStatus(1);
                shellRuntimeLeaveCondition();
                bad_for_name = true;
                frame->keep_status = true;
            }
        }

        payload_cursor++;

        size_t value_start_index = (size_t)payload_cursor;
        size_t value_count = 0;
        if (redir_start_index > (int)value_start_index) {
            value_count = (size_t)(redir_start_index - (int)value_start_index);
        }
        size_t values_capacity = 0;
        if (ok && value_count > 0 && !parent_skip && !bad_for_name) {
            for (size_t offset = 0; offset < value_count; ++offset) {
                Value *val = &args[value_start_index + offset];
                if (VALUE_TYPE(*val) != TYPE_STRING || !AS_STRING(*val)) {
                    char *empty = strdup("");
                    if (!empty || !shellLoopFrameAppendValue(frame, &values_capacity, empty)) {
                        free(empty);
                        ok = false;
                        break;
                    }
                    continue;
                }
                const char *spec = AS_STRING(*val);
                const char *text = spec;
                const char *word_meta = NULL;
                size_t word_meta_len = 0;
                uint8_t word_flags = 0;
                if (!shellDecodeWordSpec(spec, &text, &word_flags, &word_meta, &word_meta_len)) {
                    text = spec ? spec : "";
                    word_flags = 0;
                }
                ShellStringArray fields = (ShellStringArray){0};
                ok = shellExpandWordFields(text, word_flags, word_meta, word_meta_len, true, &fields);
                for (size_t f = 0; f < fields.count && ok; ++f) {
                    ok = shellLoopFrameAppendValue(frame, &values_capacity, fields.items[f]);
                    fields.items[f] = NULL;
                }
                shellStringArrayFree(&fields);
                if (!ok || gShellExpansionFailed) {
                    ok = false;
                    break;
                }
            }
        }

        if (!ok || !frame->for_variable) {
            frame->skip_body = true;
            frame->break_pending = true;
        } else if (frame->for_count == 0) {
            frame->skip_body = true;
            frame->for_active = false;
        } else {
            if (gShellRuntime.xtrace_enabled || shellCompoundIsWatched()) {
                frame->trace_header = shellLoopHeaderAsWritten(is_select ? "select" : "for", frame->for_variable,
                                                                &args[value_start_index], value_count);
                shellLoopTellHeader(frame);
            }
            if (is_select) {
                asks = true; /* once the loop's input is the one its redirections give */
            } else if (!shellAssignLoopVariable(vm, frame->for_variable, frame->for_values[0])) {
                frame->skip_body = true;
                frame->break_pending = true;
                ok = false;
            } else {
                frame->for_index = 1;
                frame->for_active = true;
            }
        }
    } else if (kind == SHELL_LOOP_KIND_CFOR) {
        if (payload_without_redirs < 3) {
            runtimeError(vm, "shell loop: expected initializer, condition, update");
            ok = false;
        } else {
            if (payload_cursor + 2 >= redir_start_index) {
                runtimeError(vm, "shell loop: expected initializer, condition, update");
                ok = false;
            } else {
                const Value *init_val = &args[payload_cursor];
                const Value *cond_val = &args[payload_cursor + 1];
                const Value *update_val = &args[payload_cursor + 2];
                const char *init_text = (VALUE_TYPE(*init_val) == TYPE_STRING && AS_STRING(*init_val)) ? AS_STRING(*init_val) : "";
                const char *cond_text = (VALUE_TYPE(*cond_val) == TYPE_STRING && AS_STRING(*cond_val)) ? AS_STRING(*cond_val) : "";
                const char *update_text = (VALUE_TYPE(*update_val) == TYPE_STRING && AS_STRING(*update_val)) ? AS_STRING(*update_val) : "";
                frame->cfor_init = strdup(init_text);
                frame->cfor_condition = strdup(cond_text);
                frame->cfor_update = strdup(update_text);
                if (!frame->cfor_init || !frame->cfor_condition || !frame->cfor_update) {
                    ok = false;
                } else if (!parent_skip && !shellLoopExecuteCForInitializer(frame)) {
                    ok = false;
                }
            }
        }
    } else {
        if (ok && (!shellLoopCommandTake(&condition, &args[1], condition_words) ||
                   !shellLoopCommandTake(&body, &args[1 + condition_words], body_words))) {
            runtimeError(vm, "shell loop: out of memory");
            ok = false;
        }
        frame->condition = condition;
        frame->body = body;
        if (payload_without_redirs > 0) {
            runtimeError(vm, "shell loop: unexpected arguments");
            ok = false;
        }
    }

    if (ok && redir_count > 0 && !parent_skip) {
        for (size_t i = 0; i < redir_count; ++i) {
            int arg_index = redir_start_index + (int)i;
            if (arg_index < 0 || arg_index >= arg_count) {
                runtimeError(vm, "shell loop: missing redirection argument");
                ok = false;
                break;
            }
            Value entry = args[arg_index];
            if (VALUE_TYPE(entry) != TYPE_STRING || !AS_STRING(entry)) {
                runtimeError(vm, "shell loop: invalid redirection argument");
                ok = false;
                break;
            }
            if (!shellAddRedirection(&redir_cmd, AS_STRING(entry))) {
                runtimeError(vm, "shell loop: failed to parse redirection");
                ok = false;
                break;
            }
        }
        if (ok && redir_cmd.redir_count > 0) {
            if (!shellApplyExecRedirections(&redir_cmd, &redir_backups, &redir_backup_count)) {
                ok = false;
                frame->skip_body = true;
            } else {
                shellDropFinalRedirBackups(meta, &redir_backups, &redir_backup_count);
                frame->redirs_active = true;
                frame->redir_backups = redir_backups;
                frame->redir_backup_count = redir_backup_count;
                frame->redir_backup_capacity = redir_backup_count;
                frame->applied_redirs = redir_cmd.redirs;
                frame->applied_redir_count = redir_cmd.redir_count;
                redir_backups = NULL;
                redir_backup_count = 0;
                redir_cmd.redirs = NULL;
                redir_cmd.redir_count = 0;
            }
        }
    }

    if (ok && asks && !shellSelectNext(vm, frame)) {
        frame->skip_body = true;
    }

    if (!ok) {
        if (frame->kind == SHELL_LOOP_KIND_CFOR) {
            shellLoopCForFailed(frame);
        } else {
            /* Without its parts a loop would go round for ever. */
            frame->skip_body = true;
            frame->status = 1;
            shellUpdateStatus(1);
        }
    }

    if (redir_backups) {
        shellRestoreExecRedirections(redir_backups, redir_backup_count);
        shellFreeExecRedirBackups(redir_backups, redir_backup_count);
        redir_backups = NULL;
    }
    if (redir_cmd.redirs) {
        shellFreeRedirections(&redir_cmd);
    }

    shellMaybeResetPipeline();
    shellRestoreCurrentVm(previous_vm);
    return result;
}

Value vmBuiltinShellLoop(VM *vm, int arg_count, Value *args) {
    return shellCallWithHeldWords(vm, arg_count, args, shellLoopCall);
}

/* errexit already had its say about the command that set this status. Only a failure it
 * ignored, as in `false && true`, gets here again, and that does not end the script. */
static void shellLoopRestoreStatus(int status) {
    shellRuntimeEnterCondition();
    shellUpdateStatus(status);
    shellRuntimeLeaveCondition();
}

Value vmBuiltinShellLoopEnd(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    (void)arg_count;
    (void)args;
    ShellLoopFrame *frame = shellLoopTop();
    if (frame) {
        bool propagate_continue = frame->continue_pending;
        bool propagate_break = frame->break_pending;
        if (!frame->keep_status && !gShellExitRequested) {
            shellLoopRestoreStatus(frame->status);
        }
        shellLoopPopFrame();
        if (gShellLoopStackSize == 0) {
            if (propagate_break) {
                gShellRuntime.break_requested = false;
                gShellRuntime.break_requested_levels = 0;
            }
            if (propagate_continue) {
                gShellRuntime.continue_requested = false;
                gShellRuntime.continue_requested_levels = 0;
            }
        }
    }
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

Value vmBuiltinShellEnterCondition(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)arg_count;
    (void)args;
    shellRuntimeEnterCondition();
    return makeVoid();
}

Value vmBuiltinShellLeaveCondition(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)arg_count;
    (void)args;
    shellRuntimeLeaveCondition();
    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellLeaveConditionPreserve(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)args;
    /* Its one argument says a compound command under `!` has just finished. */
    if (arg_count == 1) {
        shellUpdateStatus(gShellRuntime.last_status == 0 ? 1 : 0);
    }
    shellRuntimeLeaveCondition();
    return makeVoid();
}

Value vmBuiltinShellIf(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    (void)arg_count;
    (void)args;
    shellMaybeResetPipeline();
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

Value vmBuiltinShellCase(VM *vm, int arg_count, Value *args) {
    shellNoteChunkLine(vm);
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();
    if (arg_count != 2 || VALUE_TYPE(args[1]) != TYPE_STRING || !AS_STRING(args[1])) {
        runtimeError(vm, "shell case: expected metadata and subject word");
        shellUpdateStatus(1);
        goto cleanup;
    }
    if (shellLoopSkipActive()) {
        /* After break or continue: no expansion runs, and no clause matches. */
        if (shellCaseStackPush("")) {
            shellCaseStackTop()->skipped = true;
            shellCaseStackTop()->incoming_status = gShellRuntime.last_status;
        }
        goto cleanup;
    }
    const char *subject_spec = AS_STRING(args[1]);
    const char *subject_text = subject_spec;
    const char *subject_meta = NULL;
    size_t subject_meta_len = 0;
    uint8_t subject_flags = 0;
    if (!shellDecodeWordSpec(subject_spec, &subject_text, &subject_flags, &subject_meta, &subject_meta_len)) {
        subject_text = subject_spec ? subject_spec : "";
        subject_flags = 0;
    }
    if (gShellRuntime.xtrace_enabled || shellCompoundIsWatched()) {
        char *written = shellWordAsWritten(subject_text, strlen(subject_text));
        if (gShellRuntime.xtrace_enabled) {
            shellTraceLine("case %s in", written ? written : "");
        }
        shellCompoundStarts("case ", written ? written : "", " in ");
        free(written);
        if (gShellExitRequested) {
            (void)shellCaseStackPush("");
            goto cleanup;
        }
    }
    char *expanded_subject = shellExpandWhole(subject_text, subject_flags, subject_meta, subject_meta_len, NULL, NULL);
    if (!expanded_subject) {
        runtimeError(vm, "shell case: out of memory");
        shellUpdateStatus(1);
        goto cleanup;
    }
    if (gShellExpansionFailed) {
        /* Reported, and the status stays as it says. */
        gShellExpansionFailed = false;
        free(expanded_subject);
        (void)shellCaseStackPush("");
        goto cleanup;
    }
    if (!shellCaseStackPush(expanded_subject)) {
        free(expanded_subject);
        runtimeError(vm, "shell case: out of memory");
        shellUpdateStatus(1);
        goto cleanup;
    }
    free(expanded_subject);
    shellCaseStackTop()->incoming_status = gShellRuntime.last_status;
    shellUpdateStatus(0);

cleanup:
    shellRestoreCurrentVm(previous_vm);
    return result;
}

static Value shellCaseClauseCall(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();
    shellRuntimeEnterCondition();
    if (arg_count < 1 || VALUE_TYPE(args[0]) != TYPE_STRING) {
        runtimeError(vm, "shell case clause: expected metadata");
        shellUpdateStatus(1);
        goto cleanup;
    }
    ShellCaseContext *ctx = shellCaseStackTop();
    if (!ctx) {
        runtimeError(vm, "shell case clause: no active case");
        shellUpdateStatus(1);
        goto cleanup;
    }
    /* A clause has matched and its body is next. */
    if (AS_STRING(args[0]) && strcmp(AS_STRING(args[0]), "restore") == 0) {
        shellUpdateStatus(ctx->incoming_status);
        goto cleanup;
    }
    if (AS_STRING(args[0]) && strcmp(AS_STRING(args[0]), "rematch") == 0) {
        ctx->matched = false;
        goto cleanup;
    }
    if (ctx->matched || ctx->skipped) {
        shellUpdateStatus(1);
        goto cleanup;
    }
    const char *subject = ctx->subject ? ctx->subject : "";
    bool matched = false;
    for (int i = 1; i < arg_count; ++i) {
        if (VALUE_TYPE(args[i]) != TYPE_STRING || !AS_STRING(args[i])) {
            continue;
        }
        const char *pattern_spec = AS_STRING(args[i]);
        const char *pattern_text = pattern_spec;
        const char *pattern_meta = NULL;
        size_t pattern_meta_len = 0;
        uint8_t pattern_flags = 0;
        if (!shellDecodeWordSpec(pattern_spec, &pattern_text, &pattern_flags, &pattern_meta, &pattern_meta_len)) {
            pattern_text = pattern_spec ? pattern_spec : "";
            pattern_flags = 0;
        }
        bool *pattern_map = NULL;
        size_t pattern_map_len = 0;
        char *expanded_pattern =
            shellExpandWhole(pattern_text, pattern_flags, pattern_meta, pattern_meta_len, &pattern_map, &pattern_map_len);
        bool marked = expanded_pattern &&
                      (!pattern_map || shellMarkQuotedGlobChars(&expanded_pattern, &pattern_map, &pattern_map_len, NULL));
        free(pattern_map);
        if (!marked) {
            free(expanded_pattern);
            runtimeError(vm, "shell case clause: out of memory");
            shellUpdateStatus(1);
            goto cleanup;
        }
        bool extglob = shellWordHasExtglob(pattern_text, expanded_pattern);
        if (shellWordShouldGlob(pattern_flags, expanded_pattern, extglob)) {
            ShellPatternFlags match_flags = shellShoptOptionEnabled("nocasematch")
                ? SHELL_PATTERN_NOCASE
                : SHELL_PATTERN_NONE;
            char *glob_pattern = shellGlobPatternFromField(expanded_pattern, extglob);
            int match_rc = glob_pattern ? shellPatternMatchEx(glob_pattern, subject, match_flags) : FNM_NOMATCH;
            free(glob_pattern);
            if (match_rc == 0) {
                free(expanded_pattern);
                matched = true;
                break;
            }
        } else {
            shellStripGlobMarks(expanded_pattern);
            if (shellUtf8StringCompare(expanded_pattern,
                                       subject,
                                       shellShoptOptionEnabled("nocasematch")) == 0) {
                free(expanded_pattern);
                matched = true;
                break;
            }
        }
        free(expanded_pattern);
    }
    if (matched) {
        ctx->matched = true;
        shellUpdateStatus(0);
    } else {
        shellUpdateStatus(1);
    }

cleanup:
    shellRuntimeLeaveCondition();
    shellRestoreCurrentVm(previous_vm);
    return result;
}

Value vmBuiltinShellCaseClause(VM *vm, int arg_count, Value *args) {
    return shellCallWithHeldWords(vm, arg_count, args, shellCaseClauseCall);
}

Value vmBuiltinShellCaseEnd(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    (void)arg_count;
    (void)args;
    ShellCaseContext *ctx = shellCaseStackTop();
    if (!ctx) {
        runtimeError(vm, "shell case end: no active case");
        shellUpdateStatus(1);
        shellRestoreCurrentVm(previous_vm);
        return makeVoid();
    }
    bool matched = ctx->matched;
    bool skipped = ctx->skipped;
    int incoming_status = ctx->incoming_status;
    shellCaseStackPop();
    if (skipped) {
        shellUpdateStatus(incoming_status);
    } else if (!matched) {
        shellUpdateStatus(0);
    }
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

static bool shellEvaluateNumericComparison(const char *left,
                                           const char *op,
                                           const char *right,
                                           bool *out_result);
static bool shellEvaluateFileUnary(const char *op,
                                   const char *operand,
                                   bool *out_result);
static bool shellEvaluateFileBinary(const char *left,
                                    const char *op,
                                    const char *right,
                                    bool *out_result);
static bool shellParseLong(const char *text, long *out_value);
static const char *shellHelpUsageOf(const char *command);
static bool shellMakeArray(const char *name, bool keyed);
static int shellSkipDoubleDash(int arg_count, Value *args);
static void shellRuntimeDiscardCommand(VM *vm);
static bool shellTargetIsValid(VM *vm, const char *builtin_name, const char *target);
static bool shellTargetStore(VM *vm, const char *builtin_name, const char *target, const char *value);

static const char *shellWordAt(int arg_count, Value *args, int index) {
    return index < arg_count && VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
}

/* The last line of what a builtin says to an option it hasn't got. The status is 2. */
static void shellUsage(VM *vm, const char *name) {
    const char *words = shellHelpUsageOf(name);
    shellReportRecoverableError(vm, false, "%s: usage: %s%s", name, name, words ? words : "");
    shellUpdateStatus(2);
}

/* A builtin's options as bash reads them: letters together or apart, and what one of them takes is the rest of its
 * word or the next one. */
typedef struct {
    VM *vm;
    const char *name;    /* the command as it was called */
    const char *letters; /* a colon behind each that takes something */
    int arg_count;
    Value *args;
    int index; /* at the end, the first word that is no option */
    const char *rest;
    const char *value; /* what the last letter took */
} ShellOptions;

/* The next letter, 0 at the end, or -1 for a wrong one, which has been reported. */
static int shellOptionsNext(ShellOptions *options) {
    options->value = NULL;
    while (!options->rest || !*options->rest) {
        options->index += options->rest ? 1 : 0;
        options->rest = NULL;
        const char *word = shellWordAt(options->arg_count, options->args, options->index);
        if (!word || word[0] != '-' || !word[1]) {
            return 0;
        }
        if (strcmp(word, "--") == 0) {
            options->index++;
            return 0;
        }
        options->rest = word + 1;
    }
    const char letter = *options->rest++;
    const char *known = letter == ':' ? NULL : strchr(options->letters, letter);
    if (!known) {
        shellReportRecoverableError(options->vm, true, "%s: -%c: invalid option", options->name, letter);
        shellUsage(options->vm, options->name);
        return -1;
    }
    if (known[1] == ':') {
        options->value = *options->rest ? options->rest
                                        : shellWordAt(options->arg_count, options->args, ++options->index);
        options->rest = "";
        if (!options->value) {
            shellReportRecoverableError(options->vm, true, "%s: -%c: option requires an argument", options->name, letter);
            shellUsage(options->vm, options->name);
            return -1;
        }
    }
    return letter;
}

/* For a builtin that has none: false after a wrong one. */
static bool shellSkipOptions(VM *vm, const char *name, int arg_count, Value *args, int *index) {
    ShellOptions options = {.vm = vm, .name = name, .letters = "", .arg_count = arg_count, .args = args};
    const bool ok = shellOptionsNext(&options) == 0;
    *index = options.index;
    return ok;
}

static void shellReportInvalidNumber(VM *vm, const char *builtin_name, const char *text) {
    const char *kind = text[0] != '0' ? "" : isdigit((unsigned char)text[1]) ? "octal " : text[1] == 'x' ? "hex " : "";
    shellReportRecoverableError(vm, true, "%s: %s: invalid %snumber", builtin_name, text, kind);
}

/* The -u of read and mapfile. */
static bool shellOptionDescriptor(VM *vm, const char *builtin_name, const char *text, int *fd) {
    long number = 0;
    if (!shellParseLong(text, &number) || number < 0 || number > INT_MAX) {
        shellReportRecoverableError(vm, true, "%s: %s: invalid file descriptor specification", builtin_name, text);
        return false;
    }
    if (shellSlotFcntl((int)number, F_GETFD, 0) < 0) {
        shellReportRecoverableError(vm, true, "%s: %ld: invalid file descriptor: %s", builtin_name, number, strerror(errno));
        return false;
    }
    *fd = (int)number;
    return true;
}

static bool shellTestIsUnaryOperator(const char *token) {
    if (!token || token[0] == '\0') {
        return false;
    }
    static const char *const kUnaryOps[] = {
        "-a", "-b", "-c", "-d", "-e", "-f", "-g", "-h", "-k", "-o", "-p", "-r", "-s", "-t",
        "-u", "-v", "-R", "-w", "-x", "-L", "-S", "-O", "-G", "-N", "-n", "-z"
    };
    for (size_t i = 0; i < sizeof(kUnaryOps) / sizeof(kUnaryOps[0]); ++i) {
        if (strcmp(token, kUnaryOps[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool shellTestHasPatternChars(const char *pattern) {
    if (!pattern) {
        return false;
    }
    for (const char *p = pattern; *p; ++p) {
        if (*p == '*' || *p == '?' || *p == '[' || ((*p == '@' || *p == '+' || *p == '!') && p[1] == '(')) {
            return true;
        }
    }
    return false;
}

/* Whether NAME has an element at a key that has been expanded: text for an associative array, else arithmetic. */
static bool shellTestElementIsSet(const char *name, const char *text) {
    const ShellArrayVariable *var = shellArrayRegistryLookup(name, strlen(name));
    bool is_set = var != NULL;
    if (!var) {
        free(shellLookupParameterValueInternal(name, strlen(name), &is_set));
    }
    if (!is_set || !*text) {
        return false;
    }
    char *key = NULL;
    if (var && shellArrayIsKeyed(var)) {
        key = strdup(text);
    } else {
        long long index = 0;
        if (!shellArithmeticEvaluateText(text, 0, &index, "")) {
            shellArithmeticExpansionFail();
            return false;
        }
        key = shellIndexKey(index, var ? shellArrayEnd(var) : 1);
        if (!key) {
            shellReportRecoverableError(gShellCurrentVm, true, "%s: bad array subscript", name);
        }
    }
    char *value = key ? shellElementValue(name, strlen(name), key) : NULL;
    is_set = value != NULL;
    free(value);
    free(key);
    return is_set;
}

/* -v takes a name, an element of an array or a position, so the special parameters and an empty name are not set. */
static bool shellTestVariableIsSet(const char *name) {
    const size_t len = strlen(name);
    if (!isalnum((unsigned char)name[0]) && name[0] != '_') {
        return false;
    }
    size_t name_len = len;
    const char *subscript = NULL;
    size_t subscript_len = 0;
    size_t end = len;
    if (strchr(name, '[') && (isdigit((unsigned char)name[0]) ||
                              !shellParamParseName(name, len, &name_len, &subscript, &subscript_len, &end) || end != len ||
                              subscript_len == 0)) {
        return false;
    }
    const ShellArrayVariable *var = shellArrayRegistryLookup(name, name_len);
    const bool all = subscript && subscript_len == 1 && (*subscript == '@' || *subscript == '*');
    if (all && var && !shellArrayIsKeyed(var)) {
        return var->count > 0;
    }
    if (!subscript || !var) {
        bool is_set = false;
        free(shellLookupParameterValueInternal(name, name_len, &is_set));
        if (!is_set || !subscript || all) {
            return is_set;
        }
    }
    char *key = NULL;
    if (all) {
        key = strndup(subscript, 1); /* A map may have a key @. */
    } else if (!shellParamSubscriptKeyChecked(name, name_len, subscript, subscript_len, &key)) {
        return false;
    }
    if (!key) {
        shellReportRecoverableError(gShellCurrentVm, true, "%.*s: bad array subscript", (int)name_len, name);
        return false;
    }
    char *value = shellElementValue(name, name_len, key);
    const bool is_set = value != NULL;
    free(value);
    free(key);
    return is_set;
}

/* -R: a reference that has its target. */
static bool shellTestIsNameRef(const char *name) {
    char *target = shellIsNameRef(name) ? shellNameRefTarget(name) : NULL;
    const bool is = target != NULL;
    free(target);
    return is;
}

static bool shellTestApplyUnary(const char *op, const char *operand, bool *out_result) {
    if (!op || !out_result) {
        return false;
    }
    const char *value = operand ? operand : "";
    if (strcmp(op, "-n") == 0) {
        *out_result = (value[0] != '\0');
        return true;
    }
    if (strcmp(op, "-z") == 0) {
        *out_result = (value[0] == '\0');
        return true;
    }
    if (strcmp(op, "-o") == 0) {
        *out_result = shellSetOptionIsOn(value);
        return true;
    }
    bool result = false;
    if (strcmp(op, "-v") == 0) {
        *out_result = shellTestVariableIsSet(value);
        return true;
    }
    if (strcmp(op, "-R") == 0) {
        *out_result = shellTestIsNameRef(value);
        return true;
    }
    if (shellTestIsUnaryOperator(op) && shellEvaluateFileUnary(op, value, &result)) {
        *out_result = result;
        return true;
    }
    return false;
}

static bool shellTestApplyBinary(const char *left,
                                 const char *op,
                                 const char *right,
                                 bool *out_result) {
    if (!left || !op || !right || !out_result) {
        return false;
    }
    /* test and [ compare bytes. Patterns and nocasematch belong to [[ and case. */
    if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) {
        *out_result = (strcmp(left, right) == 0);
        return true;
    }
    if (strcmp(op, "!=") == 0) {
        *out_result = (strcmp(left, right) != 0);
        return true;
    }
    if (strcmp(op, "<") == 0) {
        *out_result = (strcmp(left, right) < 0);
        return true;
    }
    if (strcmp(op, ">") == 0) {
        *out_result = (strcmp(left, right) > 0);
        return true;
    }
    bool result = false;
    if (shellEvaluateNumericComparison(left, op, right, &result)) {
        *out_result = result;
        return true;
    }
    if (shellEvaluateFileBinary(left, op, right, &result)) {
        *out_result = result;
        return true;
    }
    return false;
}

static bool shellTestIsBinaryOperator(const char *token) {
    if (!token || token[0] == '\0') {
        return false;
    }
    static const char *const kBinaryOps[] = {
        "=", "==", "!=", "<", ">", "-eq", "-ne", "-gt", "-ge", "-lt", "-le",
        "-nt", "-ot", "-ef"
    };
    for (size_t i = 0; i < sizeof(kBinaryOps) / sizeof(kBinaryOps[0]); ++i) {
        if (strcmp(token, kBinaryOps[i]) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    VM *vm;
    const char *command_name;
    const char **argv;
    int argc;
    int pos;
    bool is_bracket;
    bool error_reported;
} ShellTestParser;

static void shellTestReportError(ShellTestParser *parser, const char *message) {
    if (!parser || parser->error_reported) {
        return;
    }
    const char *name = parser->command_name;
    if (parser->is_bracket) {
        name = "[";
    }
    if (!name || !*name) {
        name = "test";
    }
    shellReportRecoverableError(parser->vm, true, "%s: %s", name, message);
    parser->error_reported = true;
}

static void shellTestReportOperand(ShellTestParser *parser, const char *operand, const char *message) {
    char text[512];
    snprintf(text, sizeof(text), "%s: %s", operand, message);
    shellTestReportError(parser, text);
}

/* The one way a binary operator can fail is a number that is not one. */
static void shellTestReportBadInteger(ShellTestParser *parser, const char *left, const char *right) {
    long ignored = 0;
    shellTestReportOperand(parser, shellParseLong(left, &ignored) ? right : left, "integer expression expected");
}

static bool shellTestParseExpression(ShellTestParser *parser, bool *out_result);

static bool shellTestTryFastEvaluation(const char **argv, int argc, bool *out_result) {
    if (!argv || argc < 0 || !out_result) {
        return false;
    }

    bool negate = false;
    while (true) {
        if (argc <= 1) {
            *out_result = (argc == 1 && argv[0] && argv[0][0] != '\0') != negate;
            return true;
        }

        /* With three words a binary operator comes first, so a value that happens to be ! is a value. */
        if (argc == 3) {
            bool binary_result = false;
            if (shellTestApplyBinary(argv[0], argv[1], argv[2], &binary_result)) {
                *out_result = binary_result != negate;
                return true;
            }
            if (strcmp(argv[1], "-a") == 0) {
                *out_result = (argv[0][0] != '\0' && argv[2][0] != '\0') != negate;
                return true;
            }
            if (strcmp(argv[1], "-o") == 0) {
                *out_result = (argv[0][0] != '\0' || argv[2][0] != '\0') != negate;
                return true;
            }
            if (shellTestIsBinaryOperator(argv[1])) {
                return false;
            }
        }

        if (strcmp(argv[0], "!") != 0) {
            break;
        }
        negate = !negate;
        argv++;
        argc--;
    }

    if (argc == 2) {
        bool unary_result = false;
        if (shellTestApplyUnary(argv[0], argv[1], &unary_result)) {
            *out_result = unary_result != negate;
            return true;
        }
    }

    return false;
}

bool shellBuiltinTestFastEval(const char **argv, int argc, bool is_bracket, bool *out_result) {
    if (!argv || argc < 0 || !out_result) {
        return false;
    }
    if (is_bracket) {
        if (argc == 0) {
            return false;
        }
        if (strcmp(argv[argc - 1], "]") != 0) {
            return false;
        }
        argc--;
    }
    return shellTestTryFastEvaluation(argv, argc, out_result);
}

bool shellBuiltinArithmeticFastEval(const char *expression, int *out_status) {
    if (!expression || !out_status) {
        return false;
    }
    long long expr_value = 0;
    /* A failure has been reported and has run the expression's side effects: it is the answer,
     * and nothing may evaluate it again. */
    *out_status = (shellArithmeticEvaluate(expression, &expr_value, "((") && expr_value != 0) ? 0 : 1;
    return true;
}

static bool shellTestParsePrimary(ShellTestParser *parser, bool *out_result) {
    if (!parser || !out_result) {
        return false;
    }
    if (parser->pos >= parser->argc) {
        shellTestReportError(parser, "argument expected");
        return false;
    }
    const char *token = parser->argv[parser->pos];
    if (strcmp(token, "(") == 0) {
        if (pscalStackLow()) {
            shellTestReportError(parser, "the expression is nested too deeply");
            return false;
        }
        parser->pos++;
        bool inner = false;
        if (!shellTestParseExpression(parser, &inner)) {
            return false;
        }
        if (parser->pos >= parser->argc) {
            shellTestReportError(parser, "`)' expected");
            return false;
        }
        if (strcmp(parser->argv[parser->pos], ")") != 0) {
            char text[512];
            snprintf(text, sizeof(text), "`)' expected, found %s", parser->argv[parser->pos]);
            shellTestReportError(parser, text);
            return false;
        }
        parser->pos++;
        *out_result = inner;
        return true;
    }
    if (parser->pos + 2 < parser->argc) {
        const char *op = parser->argv[parser->pos + 1];
        if (shellTestIsBinaryOperator(op)) {
            const char *left = token;
            const char *right = parser->argv[parser->pos + 2];
            bool value = false;
            if (!shellTestApplyBinary(left, op, right, &value)) {
                shellTestReportBadInteger(parser, left, right);
                return false;
            }
            parser->pos += 3;
            *out_result = value;
            return true;
        }
    }
    if (shellTestIsUnaryOperator(token) && parser->pos + 1 < parser->argc) {
        const char *operand = parser->argv[parser->pos + 1];
        bool value = false;
        if (!shellTestApplyUnary(token, operand, &value)) {
            shellTestReportError(parser, "invalid unary operator");
            return false;
        }
        parser->pos += 2;
        *out_result = value;
        return true;
    }
    parser->pos++;
    *out_result = (token && token[0] != '\0');
    return true;
}

static bool shellTestParseNot(ShellTestParser *parser, bool *out_result) {
    if (!parser || !out_result) {
        return false;
    }
    bool negate = false;
    while (parser->pos < parser->argc && strcmp(parser->argv[parser->pos], "!") == 0) {
        negate = !negate;
        parser->pos++;
    }
    bool value = false;
    if (!shellTestParsePrimary(parser, &value)) {
        return false;
    }
    if (negate) {
        value = !value;
    }
    *out_result = value;
    return true;
}

static bool shellTestParseAnd(ShellTestParser *parser, bool *out_result) {
    if (!parser || !out_result) {
        return false;
    }
    bool value = false;
    if (!shellTestParseNot(parser, &value)) {
        return false;
    }
    while (parser->pos < parser->argc && strcmp(parser->argv[parser->pos], "-a") == 0) {
        parser->pos++;
        bool rhs = false;
        if (!shellTestParseNot(parser, &rhs)) {
            return false;
        }
        value = value && rhs;
    }
    *out_result = value;
    return true;
}

static bool shellTestParseExpression(ShellTestParser *parser, bool *out_result) {
    if (!parser || !out_result) {
        return false;
    }
    bool value = false;
    if (!shellTestParseAnd(parser, &value)) {
        return false;
    }
    while (parser->pos < parser->argc && strcmp(parser->argv[parser->pos], "-o") == 0) {
        parser->pos++;
        bool rhs = false;
        if (!shellTestParseAnd(parser, &rhs)) {
            return false;
        }
        value = value || rhs;
    }
    *out_result = value;
    return true;
}

/* What the fast path turned down: a long expression or a malformed one. Returns the status. */
static int shellTestEvaluateSlowly(VM *vm, const char *name, const char **argv, int argc, bool is_bracket) {
    ShellTestParser parser = {
        .vm = vm,
        .command_name = name,
        .argv = argv,
        .argc = argc,
        .pos = 0,
        .is_bracket = is_bracket,
        .error_reported = false
    };

    /* Up to four words what they mean goes by how many there are, so say what the count wanted. */
    int first = 0;
    while (argc <= 4 && first < argc - 1 && strcmp(argv[first], "!") == 0 &&
           !(argc - first == 3 && shellTestIsBinaryOperator(argv[first + 1]))) {
        first++;
    }
    int rest = argc - first;
    if (argc <= 4 && rest == 2) {
        shellTestReportOperand(&parser, argv[first], "unary operator expected");
        return 2;
    }
    if (argc <= 4 && rest == 3) {
        if (shellTestIsBinaryOperator(argv[first + 1])) {
            shellTestReportBadInteger(&parser, argv[first], argv[first + 2]);
            return 2;
        }
        if (strcmp(argv[first], "(") != 0 || strcmp(argv[first + 2], ")") != 0) {
            shellTestReportOperand(&parser, argv[first + 1], "binary operator expected");
            return 2;
        }
    }

    bool result = false;
    bool ok = shellTestParseExpression(&parser, &result);
    if (ok && parser.pos < parser.argc) {
        shellTestReportError(&parser, "too many arguments");
        ok = false;
    }
    if (!ok) {
        return 2;
    }
    return result ? 0 : 1;
}

Value vmBuiltinShellTest(VM *vm, int arg_count, Value *args) {
    const char *name = shellRuntimeCurrentCommandName();
    if (!name || !*name) {
        name = (vm && vm->current_builtin_name) ? vm->current_builtin_name : "test";
    }
    bool is_bracket = (name && strcmp(name, "[") == 0);
    if (!is_bracket) {
        name = "test";
    }

    const char **argv = NULL;
    if (arg_count > 0) {
        argv = (const char **)malloc(sizeof(const char *) * (size_t)arg_count);
        if (!argv) {
            const char *prefix = is_bracket ? "[" : name;
            if (!prefix || !*prefix) {
                prefix = "test";
            }
            runtimeError(vm, "%s: out of memory", prefix);
            shellUpdateStatus(2);
            return makeVoid();
        }
        for (int i = 0; i < arg_count; ++i) {
            if (VALUE_TYPE(args[i]) == TYPE_STRING && AS_STRING(args[i])) {
                argv[i] = AS_STRING(args[i]);
            } else {
                argv[i] = "";
            }
        }
    }

    int argc = arg_count;
    if (is_bracket) {
        if (argc == 0 || strcmp(argv[argc - 1], "]") != 0) {
            runtimeError(vm, "[: missing `]'");
            free(argv);
            shellUpdateStatus(2);
            return makeVoid();
        }
        argc--;
        if (argc == 0) {
            free(argv);
            shellUpdateStatus(1);
            return makeVoid();
        }
    }

    if (argc == 0) {
        free(argv);
        shellUpdateStatus(1);
        return makeVoid();
    }

    bool fast_result = false;
    if (shellTestTryFastEvaluation(argv, argc, &fast_result)) {
        shellUpdateStatus(fast_result ? 0 : 1);
        free(argv);
        return makeVoid();
    }

    shellUpdateStatus(shellTestEvaluateSlowly(vm, name, argv, argc, is_bracket));

    free(argv);
    return makeVoid();
}

Value vmBuiltinShellDefineFunction(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value result = makeVoid();
    if (shellLoopSkipActive()) {
        goto cleanup;
    }
    if (arg_count != 4 || VALUE_TYPE(args[3]) != TYPE_STRING) {
        runtimeError(vm, "shell define function: expected name, parameters, body and text");
        shellUpdateStatus(1);
        goto cleanup;
    }
    if (VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0]) || AS_STRING(args[0])[0] == '\0') {
        runtimeError(vm, "shell define function: name must be a non-empty string");
        shellUpdateStatus(1);
        goto cleanup;
    }
    if (VALUE_TYPE(args[1]) != TYPE_STRING && VALUE_TYPE(args[1]) != TYPE_VOID && VALUE_TYPE(args[1]) != TYPE_NIL) {
        runtimeError(vm, "shell define function: parameter metadata must be a string");
        shellUpdateStatus(1);
        goto cleanup;
    }
    if (VALUE_TYPE(args[2]) != TYPE_POINTER || !AS_POINTER(args[2])) {
        runtimeError(vm, "shell define function: missing compiled body");
        shellUpdateStatus(1);
        goto cleanup;
    }
    const char *name = AS_STRING(args[0]);
    const char *param_meta = NULL;
    if (VALUE_TYPE(args[1]) == TYPE_STRING && AS_STRING(args[1])) {
        param_meta = AS_STRING(args[1]);
    }
    ShellCompiledFunction *compiled = (ShellCompiledFunction *)AS_POINTER(args[2]);
    if (shellFunctionIsReadonly(name)) {
        /* The body stays, for a loop comes here with it again. */
        shellReportRecoverableError(vm, true, "%s: readonly function", name);
        AS_POINTER(args[2]) = NULL;
        shellUpdateStatus(1);
        goto cleanup;
    }
    const int line = vm && vm->chunk && vm->chunk->lines && vm->lastInstruction
                         ? vm->chunk->lines[vm->lastInstruction - vm->chunk->code]
                         : 0;
    if (!shellStoreFunction(name, param_meta, compiled, AS_STRING(args[3]) ? AS_STRING(args[3]) : "", line)) {
        shellDisposeCompiledFunction(compiled);
        runtimeError(vm, "shell define function: failed to store '%s'", name);
        shellUpdateStatus(1);
        goto cleanup;
    }
    AS_POINTER(args[2]) = NULL;
    shellUpdateStatus(0);

cleanup:
    shellRestoreCurrentVm(previous_vm);
    return result;
}

static bool shellParseLong(const char *text, long *out_value) {
    if (!out_value || !text || *text == '\0') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (errno != 0 || !end || end == text) {
        return false;
    }
    /* Blanks may stand on both sides of a number. */
    while (*end == ' ' || *end == '\t') {
        end++;
    }
    if (*end != '\0') {
        return false;
    }
    *out_value = value;
    return true;
}

static void shellGetoptsUpdateOptind(int value) {
    if (value < 1) {
        value = 1;
    }
    gShellRuntime.getopts_index = value;
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%d", value);
    shellSetTrackedVariable("OPTIND", buffer, false);
}

/* NULL takes it away; an empty argument is one, too. */
static void shellGetoptsSetOptarg(VM *vm, const char *value) {
    if (shellReadonlyContains("OPTARG")) {
        shellReportRecoverableError(vm, true, "OPTARG: readonly variable");
    } else if (value) {
        shellSetTrackedVariable("OPTARG", value, false);
    } else {
        shellUnsetTrackedVariable("OPTARG");
    }
}

static bool shellEvaluateNumericComparison(const char *left,
                                          const char *op,
                                          const char *right,
                                          bool *out_result) {
    if (!left || !op || !right || !out_result) {
        return false;
    }
    long lhs = 0;
    long rhs = 0;
    if (!shellParseLong(left, &lhs) || !shellParseLong(right, &rhs)) {
        return false;
    }
    if (strcmp(op, "-eq") == 0) {
        *out_result = (lhs == rhs);
        return true;
    }
    if (strcmp(op, "-ne") == 0) {
        *out_result = (lhs != rhs);
        return true;
    }
    if (strcmp(op, "-gt") == 0) {
        *out_result = (lhs > rhs);
        return true;
    }
    if (strcmp(op, "-lt") == 0) {
        *out_result = (lhs < rhs);
        return true;
    }
    if (strcmp(op, "-ge") == 0) {
        *out_result = (lhs >= rhs);
        return true;
    }
    if (strcmp(op, "-le") == 0) {
        *out_result = (lhs <= rhs);
        return true;
    }
    return false;
}

static bool shellEvaluateFileUnary(const char *op,
                                   const char *operand,
                                   bool *out_result) {
    if (!op || !out_result) {
        return false;
    }
    const char *path = operand ? operand : "";
    if (strcmp(op, "-t") == 0) {
        long fd = 0;
        if (!shellParseLong(path, &fd)) {
            *out_result = false;
            return true;
        }
        *out_result = (fd >= 0 && pscalRuntimeFdIsInteractive((int)fd));
        return true;
    }

    if (*path == '\0') {
        *out_result = false;
        return true;
    }

    struct stat st;
    int rc = 0;
    bool use_lstat = (strcmp(op, "-h") == 0 || strcmp(op, "-L") == 0);
    if (use_lstat) {
        rc = lstat(path, &st);
    } else {
        rc = stat(path, &st);
    }
    if (rc != 0) {
        *out_result = false;
        return true;
    }

    if (strcmp(op, "-e") == 0 || strcmp(op, "-a") == 0) {
        *out_result = true;
        return true;
    }
    if (strcmp(op, "-f") == 0) {
        *out_result = S_ISREG(st.st_mode);
        return true;
    }
    if (strcmp(op, "-d") == 0) {
        *out_result = S_ISDIR(st.st_mode);
        return true;
    }
    if (strcmp(op, "-b") == 0) {
        *out_result = S_ISBLK(st.st_mode);
        return true;
    }
    if (strcmp(op, "-c") == 0) {
        *out_result = S_ISCHR(st.st_mode);
        return true;
    }
    if (strcmp(op, "-p") == 0) {
        *out_result = S_ISFIFO(st.st_mode);
        return true;
    }
    if (strcmp(op, "-S") == 0) {
        *out_result = S_ISSOCK(st.st_mode);
        return true;
    }
    if (strcmp(op, "-L") == 0 || strcmp(op, "-h") == 0) {
        *out_result = S_ISLNK(st.st_mode);
        return true;
    }
    if (strcmp(op, "-s") == 0) {
        *out_result = (st.st_size > 0);
        return true;
    }
    if (strcmp(op, "-r") == 0) {
        *out_result = (access(path, R_OK) == 0);
        return true;
    }
    if (strcmp(op, "-w") == 0) {
        *out_result = (access(path, W_OK) == 0);
        return true;
    }
    if (strcmp(op, "-x") == 0) {
        *out_result = (access(path, X_OK) == 0);
        return true;
    }
    if (strcmp(op, "-g") == 0) {
        *out_result = ((st.st_mode & S_ISGID) != 0);
        return true;
    }
    if (strcmp(op, "-u") == 0) {
        *out_result = ((st.st_mode & S_ISUID) != 0);
        return true;
    }
    if (strcmp(op, "-k") == 0) {
        *out_result = ((st.st_mode & S_ISVTX) != 0);
        return true;
    }
    if (strcmp(op, "-O") == 0) {
        *out_result = (st.st_uid == geteuid());
        return true;
    }
    if (strcmp(op, "-G") == 0) {
        *out_result = (st.st_gid == getegid());
        return true;
    }
    if (strcmp(op, "-N") == 0) {
        *out_result = (st.st_mtime > st.st_atime);
        return true;
    }

    return false;
}

static bool shellEvaluateFileBinary(const char *left,
                                    const char *op,
                                    const char *right,
                                    bool *out_result) {
    if (!left || !op || !right || !out_result) {
        return false;
    }
    struct stat left_stat;
    struct stat right_stat;
    if (strcmp(op, "-nt") == 0) {
        if (stat(left, &left_stat) != 0 || stat(right, &right_stat) != 0) {
            *out_result = false;
            return true;
        }
        *out_result = (left_stat.st_mtime > right_stat.st_mtime);
        return true;
    }
    if (strcmp(op, "-ot") == 0) {
        if (stat(left, &left_stat) != 0 || stat(right, &right_stat) != 0) {
            *out_result = false;
            return true;
        }
        *out_result = (left_stat.st_mtime < right_stat.st_mtime);
        return true;
    }
    if (strcmp(op, "-ef") == 0) {
        if (stat(left, &left_stat) != 0 || stat(right, &right_stat) != 0) {
            *out_result = false;
            return true;
        }
        *out_result = (left_stat.st_dev == right_stat.st_dev && left_stat.st_ino == right_stat.st_ino);
        return true;
    }
    return false;
}

/* [[ ]]: words with their operators, which only an unquoted operator can be. An operand is still to be expanded. See
 * shellAddDoubleBracketWord. */
typedef struct {
    Value *args;
    int count;
    int pos;
    int noeval;
    bool negated; /* the test at hand has a `!` */
    bool malformed;
    bool error;
} ShellCondParser;

static char *shellCondPeek(const ShellCondParser *parser) {
    if (parser->pos >= parser->count) {
        return NULL;
    }
    Value *value = &parser->args[parser->pos];
    return (VALUE_TYPE(*value) == TYPE_STRING && AS_STRING(*value)) ? AS_STRING(*value) : (char *)"";
}

static bool shellCondPeekIs(const ShellCondParser *parser, const char *op) {
    const char *text = shellCondPeek(parser);
    return text && strcmp(text, op) == 0;
}

static bool shellCondIsBinaryOperator(const char *text) {
    static const char *const kOps[] = {"==", "=",   "!=",  "=~",  "<",   ">",   "-eq", "-ne",
                                       "-lt", "-le", "-gt", "-ge", "-nt", "-ot", "-ef"};
    for (size_t i = 0; i < sizeof(kOps) / sizeof(kOps[0]); ++i) {
        if (strcmp(text, kOps[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Sets BASH_REMATCH from a match, or empties it. */
static bool shellCondRegexMatch(const char *left, const char *pattern, bool *out_error) {
    regex_t regex;
    if (regcomp(&regex, pattern, REG_EXTENDED | (shellShoptOptionEnabled("nocasematch") ? REG_ICASE : 0)) != 0) {
        *out_error = true;
        return false;
    }
    size_t groups = regex.re_nsub + 1;
    regmatch_t *matches = (regmatch_t *)calloc(groups, sizeof(regmatch_t));
    bool matched = matches && regexec(&regex, left, groups, matches, 0) == 0;
    char **items = NULL;
    size_t count = 0;
    if (matched) {
        items = (char **)calloc(groups, sizeof(char *));
        for (size_t i = 0; items && i < groups; ++i) {
            if (matches[i].rm_so >= 0) {
                items[i] = strndup(left + matches[i].rm_so, (size_t)(matches[i].rm_eo - matches[i].rm_so));
            } else {
                items[i] = strdup("");
            }
        }
        count = items ? groups : 0;
    }
    shellArrayRegistryStore("BASH_REMATCH", items, NULL, count, SHELL_ARRAY_KIND_INDEXED);
    shellFreeArrayValues(items, count);
    free(matches);
    regfree(&regex);
    return matched;
}

/* [[ < ]] and [[ > ]] sort as the locale collates, as bash 5 does; test and [ compare bytes. */
static int shellCondCollatedCompare(const char *left, const char *right) {
    locale_t collate = shellCollateLocale();
    if (!collate) {
        return strcmp(left, right);
    }
    locale_t previous = uselocale(collate);
    int order = strcoll(left, right);
    uselocale(previous);
    return order;
}

typedef enum { SHELL_COND_TEXT, SHELL_COND_PATTERN, SHELL_COND_REGEX } ShellCondOperandKind;

/* An operand, expanded. Under set -x, *shown is what to print for it: a pattern has a backslash before each character
 * that was quoted. NULL when the expansion failed, which it has reported. */
static char *shellCondOperand(const char *word, ShellCondOperandKind kind, char **shown) {
    const char *text = word;
    const char *meta = NULL;
    size_t meta_len = 0;
    uint8_t flags = 0;
    if (!shellDecodeWordSpec(word, &text, &flags, &meta, &meta_len)) {
        return strdup(word); /* `-foo`, where an operator could be */
    }
    bool *map = NULL;
    size_t map_len = 0;
    char *expanded = shellExpandWhole(text, flags, meta, meta_len, &map, &map_len);
    if (expanded && gShellRuntime.xtrace_enabled && kind == SHELL_COND_PATTERN) {
        size_t length = 0;
        size_t capacity = 0;
        for (size_t i = 0; expanded[i]; ++i) {
            if (map && i < map_len && map[i] && ((unsigned char)expanded[i] & 0xC0) != 0x80) {
                shellBufferAppendChar(shown, &length, &capacity, '\\');
            }
            shellBufferAppendChar(shown, &length, &capacity, expanded[i]);
        }
    }
    if (expanded && kind == SHELL_COND_REGEX) {
        char *regex = shellRegexFromExpanded(expanded, map, map_len);
        free(expanded);
        expanded = regex;
    } else if (expanded && map && kind == SHELL_COND_PATTERN && !shellMarkQuotedGlobChars(&expanded, &map, &map_len, NULL)) {
        free(expanded);
        expanded = NULL;
    }
    free(map);
    if (gShellExpansionFailed) {
        free(expanded);
        return NULL;
    }
    return expanded;
}

/* `+ [[ a == b ]]`: each test on its own, when it is about to be made. */
static void shellCondTrace(const ShellCondParser *parser, const char *left, const char *op, const char *right) {
    const char *negated = parser->negated ? "! " : "";
    if (left) {
        shellTraceLine("[[ %s%s %s %s ]]", negated, *left ? left : "''", op, *right ? right : "''");
    } else {
        shellTraceLine("[[ %s%s %s ]]", negated, op, *right ? right : "''");
    }
}

/* [[ -v NAME[KEY] ]]: the key is expanded once, whatever it holds, so nothing in it is ever run. False if the word as
 * written has no key. One that comes out of a variable is -v's own to expand, as under bash. */
static bool shellCondElementOperand(const char *word, char **out_name, char **out_key) {
    const char *text = word;
    const char *meta = NULL;
    size_t meta_len = 0;
    uint8_t flags = 0;
    if (!shellDecodeWordSpec(word, &text, &flags, &meta, &meta_len)) {
        return false;
    }
    const size_t len = strlen(text);
    bool in_single = false;
    bool in_double = false;
    size_t open = 0;
    while (open < len && text[open] != '[') {
        open = shellBraceSkip(text, len, open, &in_single, &in_double);
    }
    const bool quoted = in_single || in_double;
    const size_t end = len - (quoted ? 1 : 0); /* behind its ] */
    if (in_single || open == 0 || open + 1 >= end ||
        (quoted ? text[end - 1] != ']' : shellSubscriptClose(text, len, open + 1) != end - 1)) {
        return false;
    }
    static const char mark[] = {SHELL_QUOTE_MARK_DOUBLE, '\0'};
    char *name = NULL;
    char *subscript = NULL;
    size_t name_len = 0;
    size_t name_cap = 0;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferAppendSlice(&name, &name_len, &name_cap, text, open);
    shellBufferAppendString(&name, &name_len, &name_cap, quoted ? mark : "");
    shellBufferAppendString(&subscript, &length, &capacity, "[");
    shellBufferAppendString(&subscript, &length, &capacity, quoted ? mark : "");
    shellBufferAppendSlice(&subscript, &length, &capacity, text + open + 1, end - open - 2);
    shellBufferAppendString(&subscript, &length, &capacity, quoted ? mark : "");
    *out_name = name ? shellExpandWhole(name, 0, NULL, 0, NULL, NULL) : NULL;
    *out_key = subscript && !gShellExpansionFailed ? shellExpandAssignmentPart(subscript, length) : NULL;
    free(name);
    free(subscript);
    return true;
}

/* -v, whose operand it expands itself. */
static bool shellCondVariableIsSet(const ShellCondParser *parser, const char *word) {
    char *name = NULL;
    char *key = NULL;
    bool result = false;
    if (shellCondElementOperand(word, &name, &key)) {
        if (name && key && !gShellExpansionFailed) {
            const bool all = strcmp(key, "@") == 0 || strcmp(key, "*") == 0;
            char *whole = NULL;
            size_t length = 0;
            size_t capacity = 0;
            shellBufferAppendString(&whole, &length, &capacity, name);
            shellBufferAppendChar(&whole, &length, &capacity, '[');
            shellBufferAppendString(&whole, &length, &capacity, key);
            shellBufferAppendChar(&whole, &length, &capacity, ']');
            shellCondTrace(parser, NULL, "-v", whole ? whole : name);
            size_t name_len = 0;
            const bool is_name = consumeShellIdentifier(name, strlen(name), &name_len, false) && !name[name_len];
            result = is_name && (all && whole ? shellTestVariableIsSet(whole) : shellTestElementIsSet(name, key));
            free(whole);
        }
        free(name);
        free(key);
        return result;
    }
    name = shellCondOperand(word, SHELL_COND_TEXT, NULL);
    if (name) {
        shellCondTrace(parser, NULL, "-v", name);
        result = shellTestVariableIsSet(name);
        free(name);
    }
    return result;
}

static bool shellCondEvaluateBinary(ShellCondParser *parser, const char *left_word, const char *op, const char *right_word) {
    const bool is_regex = strcmp(op, "=~") == 0;
    const bool is_pattern = strcmp(op, "==") == 0 || strcmp(op, "=") == 0 || strcmp(op, "!=") == 0;
    char *shown = NULL;
    char *left = shellCondOperand(left_word, SHELL_COND_TEXT, NULL);
    char *right = left ? shellCondOperand(right_word, is_regex ? SHELL_COND_REGEX : is_pattern ? SHELL_COND_PATTERN : SHELL_COND_TEXT,
                                          &shown)
                       : NULL;
    if (!right) {
        free(left);
        free(shown);
        parser->error = true;
        return false;
    }
    shellCondTrace(parser, left, op, shown ? shown : right);
    free(shown);
    bool result = false;
    bool nocasematch = shellShoptOptionEnabled("nocasematch");
    if (is_regex) {
        bool regex_error = false;
        result = shellCondRegexMatch(left, right, &regex_error);
        parser->error = parser->error || regex_error;
    } else if (is_pattern) {
        char *plain = strdup(right);
        shellGlobMarksToBackslashes(right);
        bool equal;
        if (shellTestHasPatternChars(right)) {
            equal = shellPatternMatchEx(right, left, nocasematch ? SHELL_PATTERN_NOCASE : SHELL_PATTERN_NONE) == 0;
        } else {
            if (plain) {
                shellStripGlobMarks(plain);
            }
            equal = shellUtf8StringCompare(left, plain ? plain : right, nocasematch) == 0;
        }
        free(plain);
        result = (op[0] == '!') ? !equal : equal;
    } else {
        if (strcmp(op, "<") == 0) {
            result = shellCondCollatedCompare(left, right) < 0;
        } else if (strcmp(op, ">") == 0) {
            result = shellCondCollatedCompare(left, right) > 0;
        } else if (!shellEvaluateFileBinary(left, op, right, &result)) {
            /* [[ -eq ]] takes arithmetic: [[ x -eq 3 ]]. */
            long long lhs = 0;
            long long rhs = 0;
            if (!shellArithmeticEvaluateText(left, 0, &lhs, "[[") || !shellArithmeticEvaluateText(right, 0, &rhs, "[[")) {
                /* Reported, and it is false. The rest of the test goes on. */
                result = false;
            } else if (strcmp(op, "-eq") == 0) {
                result = lhs == rhs;
            } else if (strcmp(op, "-ne") == 0) {
                result = lhs != rhs;
            } else if (strcmp(op, "-lt") == 0) {
                result = lhs < rhs;
            } else if (strcmp(op, "-le") == 0) {
                result = lhs <= rhs;
            } else if (strcmp(op, "-gt") == 0) {
                result = lhs > rhs;
            } else if (strcmp(op, "-ge") == 0) {
                result = lhs >= rhs;
            }
        }
    }
    free(left);
    free(right);
    return result;
}

/* -z x and the like, and a word alone, which is `-n word`. */
static bool shellCondEvaluateUnary(ShellCondParser *parser, const char *op, const char *word) {
    if (op[1] == 'v') {
        return shellCondVariableIsSet(parser, word);
    }
    char *text = shellCondOperand(word, SHELL_COND_TEXT, NULL);
    if (!text) {
        parser->error = true;
        return false;
    }
    shellCondTrace(parser, NULL, op, text);
    bool result = false;
    if (op[1] == 'z') {
        result = text[0] == '\0';
    } else if (op[1] == 'n') {
        result = text[0] != '\0';
    } else if (op[1] == 'R') {
        result = shellTestIsNameRef(text);
    } else if (op[1] == 'o') {
        result = shellSetOptionIsOn(text);
    } else if (!shellEvaluateFileUnary(op, text, &result)) {
        result = false;
        parser->malformed = true;
    }
    free(text);
    return result;
}

static bool shellCondParseOr(ShellCondParser *parser);

/* What && and || leave out isn't expanded either, nor what comes behind an expansion that failed. */
static bool shellCondSkips(const ShellCondParser *parser) {
    return parser->noeval > 0 || gShellExpansionFailed;
}

static bool shellCondParsePrimary(ShellCondParser *parser) {
    char *first = shellCondPeek(parser);
    if (!first) {
        parser->malformed = true;
        return false;
    }
    if (strcmp(first, "(") == 0) {
        if (pscalStackLow()) {
            if (!parser->error) {
                shellReportRecoverableError(gShellCurrentVm, true, "[[: the expression is nested too deeply");
            }
            parser->error = true;
            return false;
        }
        parser->pos++;
        bool result = shellCondParseOr(parser);
        parser->negated = false;
        if (!shellCondPeekIs(parser, ")")) {
            parser->malformed = !parser->error;
            return false;
        }
        parser->pos++;
        return result;
    }
    parser->pos++;
    char *next = shellCondPeek(parser);
    if (next && shellCondIsBinaryOperator(next)) {
        parser->pos++;
        char *right = shellCondPeek(parser);
        if (!right) {
            parser->malformed = true;
            return false;
        }
        parser->pos++;
        return shellCondSkips(parser) ? false : shellCondEvaluateBinary(parser, first, next, right);
    }
    bool has_operand = next && strcmp(next, "&&") != 0 && strcmp(next, "||") != 0 && strcmp(next, ")") != 0;
    if (first[0] == '-' && first[1] && !first[2] && has_operand) {
        parser->pos++;
        return shellCondSkips(parser) ? false : shellCondEvaluateUnary(parser, first, next);
    }
    return shellCondSkips(parser) ? false : shellCondEvaluateUnary(parser, "-n", first);
}

static bool shellCondParseNot(ShellCondParser *parser) {
    bool negate = false;
    while (shellCondPeekIs(parser, "!")) {
        parser->pos++;
        negate = !negate;
    }
    parser->negated = negate;
    return shellCondParsePrimary(parser) != negate;
}

static bool shellCondParseAnd(ShellCondParser *parser) {
    bool result = shellCondParseNot(parser);
    while (shellCondPeekIs(parser, "&&")) {
        parser->pos++;
        if (!result) {
            parser->noeval++;
        }
        bool right = shellCondParseNot(parser);
        if (!result) {
            parser->noeval--;
        }
        result = result && right;
    }
    return result;
}

static bool shellCondParseOr(ShellCondParser *parser) {
    bool result = shellCondParseAnd(parser);
    while (shellCondPeekIs(parser, "||")) {
        parser->pos++;
        if (result) {
            parser->noeval++;
        }
        bool right = shellCondParseAnd(parser);
        if (result) {
            parser->noeval--;
        }
        result = result || right;
    }
    return result;
}

Value vmBuiltinShellDoubleBracket(VM *vm, int arg_count, Value *args) {
    (void)vm;
    ShellCondParser parser;
    memset(&parser, 0, sizeof(parser));
    parser.args = args;
    parser.count = arg_count;
    gShellExpansionFailed = false;
    bool result = arg_count > 0 ? shellCondParseOr(&parser) : false;
    if (gShellExpansionFailed) {
        return makeVoid(); /* Reported, and what follows is decided. */
    }
    if (parser.malformed || (parser.pos < parser.count && !parser.error)) {
        shellReportRecoverableError(vm, true, "syntax error in conditional expression");
        parser.error = true;
    }
    shellUpdateStatus(parser.error ? 2 : (result ? 0 : 1));
    return makeVoid();
}

Value vmBuiltinShellPwd(VM *vm, int arg_count, Value *args) {
    bool physical = shellSetOptionIsOn("physical");
    ShellOptions options = {.vm = vm, .name = "pwd", .letters = "LP", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        physical = letter == 'P';
    }
    if (letter < 0) {
        return makeVoid();
    }
    char cwd[PATH_MAX];
    if (!SHELL_GETCWD(cwd, sizeof(cwd))) {
        runtimeError(vm, "pwd: %s", strerror(errno));
        shellUpdateStatus(1);
        return makeVoid();
    }
#if !defined(PSCAL_TARGET_IOS)
    /* $PWD if it still names this directory, which keeps the path a `cd` came by. */
    const char *logical = shellSafeGetenv("PWD");
    if (!physical && logical && logical[0] == '/' && shellPathIsCurrentDirectory(logical)) {
        printf("%s\n", logical);
        shellUpdateStatus(0);
        return makeVoid();
    }
    printf("%s\n", cwd);
#else
    char display[PATH_MAX];
    const char *visible = physical && realpath(cwd, display) ? display
                          : pathTruncateStrip(cwd, display, sizeof(display)) ? display : cwd;
    printf("%s\n", visible);
#endif
    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellStdioInfo(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (arg_count > 0) {
        if (arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_STRING && AS_STRING(args[0]) &&
            (strcmp(AS_STRING(args[0]), "--help") == 0 || strcmp(AS_STRING(args[0]), "-h") == 0)) {
            printf("stdioinfo\n");
            printf("  Show shell stdio and session routing details.\n");
            shellUpdateStatus(0);
            return makeVoid();
        }
        runtimeError(vm, "stdioinfo: unexpected arguments");
        shellUpdateStatus(1);
        return makeVoid();
    }

    printf("stdioinfo:\n");
    printf("  fds: stdin=%d stdout=%d stderr=%d\n", STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
    printf("  isatty: stdin=%d stdout=%d stderr=%d\n",
           isatty(STDIN_FILENO) != 0,
           isatty(STDOUT_FILENO) != 0,
           isatty(STDERR_FILENO) != 0);
    printf("  interactive: stdin=%d stdout=%d stderr=%d\n",
           pscalRuntimeFdIsInteractive(STDIN_FILENO) ? 1 : 0,
           pscalRuntimeFdIsInteractive(STDOUT_FILENO) ? 1 : 0,
           pscalRuntimeFdIsInteractive(STDERR_FILENO) ? 1 : 0);
    printf("  real_tty: stdin=%d stdout=%d stderr=%d\n",
           pscalRuntimeFdHasRealTTY(STDIN_FILENO) ? 1 : 0,
           pscalRuntimeFdHasRealTTY(STDOUT_FILENO) ? 1 : 0,
           pscalRuntimeFdHasRealTTY(STDERR_FILENO) ? 1 : 0);
#if defined(PSCAL_TARGET_IOS)
    VProcSessionStdio *session = vprocSessionStdioCurrent();
    bool session_default = !session || vprocSessionStdioIsDefault(session);
    printf("  session: ptr=%p default=%d session_id=%llu kernel_pid=%d\n",
           (void *)session,
           session_default ? 1 : 0,
           session ? (unsigned long long)session->session_id : 0ull,
           session ? session->kernel_pid : 0);
    if (session) {
        printf("  host_fds: stdin=%d stdout=%d stderr=%d\n",
               session->stdin_host_fd,
               session->stdout_host_fd,
               session->stderr_host_fd);
        printf("  pscal_fds: stdin=%p stdout=%p stderr=%p\n",
               (void *)session->stdin_pscal_fd,
               (void *)session->stdout_pscal_fd,
               (void *)session->stderr_pscal_fd);
        printf("  pty: active=%d master=%p slave=%p\n",
               session->pty_active ? 1 : 0,
               (void *)session->pty_master,
               (void *)session->pty_slave);
    }
    VProc *vp = vprocCurrent();
    if (vp) {
        printf("  vproc: ptr=%p pid=%d\n", (void *)vp, vprocPid(vp));
        printf("  shim_map: stdin=%d stdout=%d stderr=%d\n",
               vprocTranslateFd(vp, STDIN_FILENO),
               vprocTranslateFd(vp, STDOUT_FILENO),
               vprocTranslateFd(vp, STDERR_FILENO));
    } else {
        printf("  vproc: <none>\n");
    }
#endif

    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellTabName(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0])) {
        runtimeError(vm, "tabname: expected a single title string");
        shellUpdateStatus(1);
        return makeVoid();
    }
#if defined(PSCAL_TAB_TITLE_SUPPORT)
    const char *title = AS_STRING(args[0]);
    int rc = PSCALRuntimeSetTabTitle(title);
    if (rc != 0) {
        runtimeError(vm, "tabname: unable to update tab title");
        shellUpdateStatus(1);
        return makeVoid();
    }
    shellUpdateStatus(0);
#else
    (void)args;
    runtimeError(vm, "tabname: tab naming is only available on iOS/iPadOS builds");
    shellUpdateStatus(1);
#endif
    return makeVoid();
}

Value vmBuiltinShellTabStartupCommand(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0])) {
        runtimeError(vm, "tscommand: expected a single command string");
        shellUpdateStatus(1);
        return makeVoid();
    }
#if defined(PSCAL_TAB_TITLE_SUPPORT)
    const char *command = AS_STRING(args[0]);
    int rc = PSCALRuntimeSetTabStartupCommand(command);
    if (rc != 0) {
        runtimeError(vm, "tscommand: unable to update tab startup command");
        shellUpdateStatus(1);
        return makeVoid();
    }
    shellUpdateStatus(0);
#else
    (void)args;
    runtimeError(vm, "tscommand: tab startup commands are only available on iOS/iPadOS builds");
    shellUpdateStatus(1);
#endif
    return makeVoid();
}

#ifdef PSCAL_TARGET_IOS
static void shellApplyWindowSize(int rows, int cols) {
    if (rows <= 0 || cols <= 0) {
        return;
    }
    char buffer[16];
    snprintf(buffer, sizeof(buffer), "%d", rows);
    pscalEnvSet("LINES", buffer);
    snprintf(buffer, sizeof(buffer), "%d", cols);
    pscalEnvSet("COLUMNS", buffer);
    printf("\x1b[8;%d;%dt", rows, cols);
    fflush(stdout);
}

Value vmBuiltinShellResize(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "resize: unexpected arguments");
        shellUpdateStatus(1);
        return makeVoid();
    }
    int rows = pscalRuntimeDetectWindowRows();
    int cols = pscalRuntimeDetectWindowCols();
    if (rows <= 0 || cols <= 0) {
        runtimeError(vm, "resize: unable to detect terminal size");
        shellUpdateStatus(1);
        return makeVoid();
    }
    shellApplyWindowSize(rows, cols);
    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellGwin(VM *vm, int arg_count, Value *args) {
#ifdef PSCAL_TARGET_IOS
    (void)arg_count;
    (void)args;
    runtimeError(vm, "gwin: unavailable on iOS/iPadOS");
    shellUpdateStatus(1);
    return makeVoid();
#else
    char *piped_message = NULL;
    if (!pscalRuntimeStdinIsInteractive()) {
        size_t cap = 1024;
        size_t len = 0;
        piped_message = (char *)malloc(cap);
        if (piped_message) {
            int ch = 0;
            while ((ch = fgetc(stdin)) != EOF) {
                if (len + 1 >= cap) {
                    size_t new_cap = cap * 2;
                    char *resized = (char *)realloc(piped_message, new_cap);
                    if (!resized) {
                        free(piped_message);
                        piped_message = NULL;
                        break;
                    }
                    piped_message = resized;
                    cap = new_cap;
                }
                piped_message[len++] = (char)ch;
            }
            if (piped_message) {
                while (len > 0 && (piped_message[len - 1] == '\n' || piped_message[len - 1] == '\r')) {
                    len--;
                }
                piped_message[len] = '\0';
                if (len == 0) {
                    free(piped_message);
                    piped_message = NULL;
                }
            }
        }
    }

    const char *message = piped_message ? piped_message : "gwin for the win";
    if (arg_count > 0) {
        if (VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0])) {
            runtimeError(vm, "gwin: expected an optional message string");
            shellUpdateStatus(1);
            free(piped_message);
            return makeVoid();
        }
        message = AS_STRING(args[0]);
    }
    pscalShowGwinMessage(message);
    shellUpdateStatus(0);
    if (piped_message) {
        free(piped_message);
    }
    return makeVoid();
#endif
}

Value vmBuiltinShellEditorDump(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "editordump: unexpected arguments");
        shellUpdateStatus(1);
        return makeVoid();
    }
    pscalEditorDump();
    shellUpdateStatus(0);
    return makeVoid();
}
#endif

#ifdef PSCAL_TARGET_IOS

typedef int (*ShellToolEntryFn)(int argc, char *argv[]);

extern VProcSessionStdio *PSCALRuntimeGetCurrentRuntimeStdio(void) __attribute__((weak));

typedef struct {
    FrontendKind kind;
    bool *reset_flag; /* optional */
    volatile int *exited_flag; /* optional: set last, however the thread ends */
    pthread_mutex_t *exited_lock; /* with the flag */
#if defined(PSCAL_TARGET_IOS)
    struct VM_s *vm_before; /* what the thread ran before this program */
#endif
} ShellFrontendCleanupCtx;

static void shellFrontendCleanup(void *arg) {
    ShellFrontendCleanupCtx *ctx = (ShellFrontendCleanupCtx *)arg;
    if (!ctx) {
        return;
    }
    if (ctx->exited_flag) {
        /* A Ctrl-C now would jump out of here. */
        sigset_t poke;
        sigemptyset(&poke);
        sigaddset(&poke, SIGUSR1);
        pthread_sigmask(SIG_BLOCK, &poke, NULL);
    }
#if defined(PSCAL_TARGET_IOS)
    const bool all_gone = vmRunAbandoned(ctx->vm_before);
#else
    const bool all_gone = true;
#endif
    if (!ctx->reset_flag || !*ctx->reset_flag) {
        if (all_gone) {
            shellInvalidateFrontendState(ctx->kind);
        }
        if (ctx->reset_flag) {
            *ctx->reset_flag = true;
        }
    }
    if (ctx->exited_flag) {
        pthread_mutex_lock(ctx->exited_lock);
        *ctx->exited_flag = 1;
        pthread_mutex_unlock(ctx->exited_lock);
    }
}

#if defined(PSCAL_TARGET_IOS)
static bool shellToolStatusRepresentsStop(int status) {
    if (status < 128 || status >= 128 + NSIG) {
        return false;
    }
    int sig = status - 128;
    return sig == SIGTSTP || sig == SIGSTOP || sig == SIGTTIN || sig == SIGTTOU;
}
#endif

#if defined(PSCAL_TARGET_IOS)
typedef void (*VmSuspendWaitHookFn)(void);
extern void vmSetSuspendWaitHooks(VmSuspendWaitHookFn before_hook, VmSuspendWaitHookFn after_hook);
extern void vprocSetStopWaitHooks(void (*before_hook)(void), void (*after_hook)(void));
void shellToolSuspendCheckpointBeforeWait(void);
void shellToolSuspendCheckpointAfterWait(void);

typedef struct ShellToolSuspendCheckpoint {
    PascalGlobalState *shell_state;
    int *shell_param_count;
    char ***shell_param_values;
    bool *shell_param_owned;
    PascalGlobalState worker_state;
    int worker_param_count;
    char **worker_param_values;
    bool worker_param_owned;
    int run_lock_depth;
    bool swapped;
    struct ShellToolSuspendCheckpoint *previous;
} ShellToolSuspendCheckpoint;

static __thread ShellToolSuspendCheckpoint *gShellToolSuspendCheckpoint = NULL;

static void shellToolSuspendCheckpointInstall(ShellToolSuspendCheckpoint *ctx,
                                              PascalGlobalState *shell_state,
                                              int *shell_param_count,
                                              char ***shell_param_values,
                                              bool *shell_param_owned) {
    if (!ctx) {
        return;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->shell_state = shell_state;
    ctx->shell_param_count = shell_param_count;
    ctx->shell_param_values = shell_param_values;
    ctx->shell_param_owned = shell_param_owned;
    ctx->previous = gShellToolSuspendCheckpoint;
    gShellToolSuspendCheckpoint = ctx;
    vmSetSuspendWaitHooks(shellToolSuspendCheckpointBeforeWait, shellToolSuspendCheckpointAfterWait);
    vprocSetStopWaitHooks(shellToolSuspendCheckpointBeforeWait, shellToolSuspendCheckpointAfterWait);
}

static void shellToolSuspendCheckpointClear(ShellToolSuspendCheckpoint *ctx) {
    if (!ctx) {
        return;
    }
    if (gShellToolSuspendCheckpoint == ctx) {
        gShellToolSuspendCheckpoint = ctx->previous;
    }
    if (!gShellToolSuspendCheckpoint) {
        vmSetSuspendWaitHooks(NULL, NULL);
        vprocSetStopWaitHooks(NULL, NULL);
    }
}

void shellToolSuspendCheckpointBeforeWait(void) {
    ShellToolSuspendCheckpoint *ctx = gShellToolSuspendCheckpoint;
    if (!ctx || ctx->swapped) {
        return;
    }
    if (SHELL_TOOL_DEBUG()) {
        fprintf(stderr,
                "[tool-checkpoint] before-wait shell_state=%p shell_params=%d/%p owned=%d pid=%d\n",
                (void *)ctx->shell_state,
                ctx->shell_param_count ? *ctx->shell_param_count : -1,
                (void *)(ctx->shell_param_values ? *ctx->shell_param_values : NULL),
                (int)(ctx->shell_param_owned ? *ctx->shell_param_owned : false),
                vprocGetPidShim());
    }

    pascalPushGlobalState(&ctx->worker_state);
    ctx->worker_param_count = gParamCount;
    ctx->worker_param_values = gParamValues;
    ctx->worker_param_owned = gShellPositionalOwned;
    ctx->run_lock_depth = vmRunLockRelease(pscalRunVm());

    if (ctx->shell_state) {
        pascalPopGlobalState(ctx->shell_state);
    }
    if (ctx->shell_param_count) {
        gParamCount = *ctx->shell_param_count;
    }
    if (ctx->shell_param_values) {
        gParamValues = *ctx->shell_param_values;
    }
    if (ctx->shell_param_owned) {
        gShellPositionalOwned = *ctx->shell_param_owned;
    }
    ctx->swapped = true;
    if (SHELL_TOOL_DEBUG()) {
        fprintf(stderr,
                "[tool-checkpoint] before-wait swapped worker_params=%d/%p owned=%d pid=%d\n",
                ctx->worker_param_count,
                (void *)ctx->worker_param_values,
                (int)ctx->worker_param_owned,
                vprocGetPidShim());
    }
}

void shellToolSuspendCheckpointAfterWait(void) {
    ShellToolSuspendCheckpoint *ctx = gShellToolSuspendCheckpoint;
    if (!ctx || !ctx->swapped) {
        return;
    }
    if (SHELL_TOOL_DEBUG()) {
        fprintf(stderr,
                "[tool-checkpoint] after-wait restoring worker_params=%d/%p owned=%d pid=%d\n",
                ctx->worker_param_count,
                (void *)ctx->worker_param_values,
                (int)ctx->worker_param_owned,
                vprocGetPidShim());
    }

    if (ctx->shell_state) {
        pascalPushGlobalState(ctx->shell_state);
    }
    if (ctx->shell_param_count) {
        *ctx->shell_param_count = gParamCount;
    }
    if (ctx->shell_param_values) {
        *ctx->shell_param_values = gParamValues;
    }
    if (ctx->shell_param_owned) {
        *ctx->shell_param_owned = gShellPositionalOwned;
    }

    pascalPopGlobalState(&ctx->worker_state);
    gParamCount = ctx->worker_param_count;
    gParamValues = ctx->worker_param_values;
    gShellPositionalOwned = ctx->worker_param_owned;
    vmRunLockRetake(pscalRunVm(), ctx->run_lock_depth);
    ctx->run_lock_depth = 0;
    ctx->swapped = false;
    if (SHELL_TOOL_DEBUG()) {
        fprintf(stderr,
                "[tool-checkpoint] after-wait restored shell_params=%d/%p owned=%d pid=%d\n",
                ctx->shell_param_count ? *ctx->shell_param_count : -1,
                (void *)(ctx->shell_param_values ? *ctx->shell_param_values : NULL),
                (int)(ctx->shell_param_owned ? *ctx->shell_param_owned : false),
                vprocGetPidShim());
    }
}
#endif

static int shellRunToolInlineWithRestore(ShellToolEntryFn entry,
                                         int argc,
                                         char **argv,
                                         bool dbg,
                                         FrontendKind target_kind,
                                         bool *out_frontend_reset) {
    ShellSignalBackup sig_backup;
    ShellStdFdBackup fd_backup;
    VProcSessionStdio *prev_session = vprocSessionStdioCurrent();
    VProcSessionStdio *active_session = prev_session;
    VProc *prev_vproc = vprocCurrent();
    struct termios stdin_termios;
    bool stdin_termios_valid = false;
    bool pipeline_inline_stage =
        gShellRuntime.pipeline.active &&
        gShellRuntime.pipeline.in_process &&
        !gShellBackgroundWorkerActive;
    bool manage_process_state = !pipeline_inline_stage;
    int shell_pid_for_stop = vprocGetShellSelfPid();
    int stage_pid_for_stop = prev_vproc ? vprocPid(prev_vproc) : -1;
    bool cooperative_stop_scope = false;
    /* A shell's thread parks when it is stopped, unless that is the prompt's. */
    if (prev_vproc &&
        stage_pid_for_stop > 0 &&
        stage_pid_for_stop != shell_pid_for_stop &&
        ((pipeline_inline_stage && vprocIsShellSelfThread()) || target_kind != FRONTEND_KIND_SHELL)) {
        /* Frontend stages run inside synthetic vprocs; keep SIGTSTP
         * cooperative so Ctrl-Z can unwind to shell instead of parking the
         * stage thread in a hard-stop wait. */
        vprocSetStopUnsupported(stage_pid_for_stop, true);
        cooperative_stop_scope = true;
        shellRuntimeSetLastStatus(0);
    }
    if (manage_process_state) {
        shellSaveSignalState(&sig_backup);
        shellSaveStandardFds(&fd_backup);
    }
    if (dbg && manage_process_state) {
        int stdin_host = STDIN_FILENO;
        VProc *vp = vprocCurrent();
        if (vp) {
            int translated = vprocTranslateFd(vp, STDIN_FILENO);
            if (translated >= 0) {
                stdin_host = translated;
            }
        }
        fprintf(stderr,
                "[tool-inline] stdio save stdin=%d host=%d tty=%d vproc=%p session=%p\n",
                STDIN_FILENO,
                stdin_host,
                pscalRuntimeStdinHasRealTTY() ? 1 : 0,
                (void *)prev_vproc,
                (void *)prev_session);
    }
    if (PSCALRuntimeGetCurrentRuntimeStdio) {
        VProcSessionStdio *runtime_stdio = PSCALRuntimeGetCurrentRuntimeStdio();
        if (runtime_stdio && !vprocSessionStdioIsDefault(runtime_stdio) &&
            (!active_session || vprocSessionStdioIsDefault(active_session))) {
            active_session = runtime_stdio;
        }
    }
    if (active_session && active_session != prev_session) {
        vprocSessionStdioActivate(active_session);
    }
    if (manage_process_state && shellToolTcgetattr(STDIN_FILENO, &stdin_termios)) {
        stdin_termios_valid = true;
    }
    int status = 0;
    bool frontend_reset = false;
    ShellFrontendCleanupCtx cleanup_ctx = {
        .kind = target_kind,
        .reset_flag = &frontend_reset,
#if defined(PSCAL_TARGET_IOS)
        .vm_before = pscalRunVm(),
#endif
    };
    pthread_cleanup_push(shellFrontendCleanup, &cleanup_ctx);
    status = entry(argc, argv);
    pthread_cleanup_pop(1); /* always run cleanup, even on pthread_exit */
    if (cooperative_stop_scope && status == EXIT_SUCCESS) {
        int runtime_status = shellRuntimeLastStatus();
        if (shellToolStatusRepresentsStop(runtime_status)) {
            status = runtime_status;
        }
    }
    if (out_frontend_reset) {
        *out_frontend_reset = frontend_reset;
    }
    shellFlushStandardStreams();
    if (prev_session) {
        vprocSessionStdioActivate(prev_session);
    } else {
        vprocSessionStdioActivate(NULL);
    }
    VProc *current_vproc = vprocCurrent();
    if (prev_vproc) {
        if (current_vproc != prev_vproc) {
            if (current_vproc) {
                vprocDeactivate();
                current_vproc = vprocCurrent();
            }
            if (current_vproc != prev_vproc) {
                vprocActivate(prev_vproc);
            }
        }
    } else {
        while (vprocCurrent() != NULL) {
            vprocDeactivate();
        }
    }
    if (manage_process_state) {
        shellRestoreStandardFds(&fd_backup, dbg);
        if (stdin_termios_valid) {
            shellToolRestoreTermios(STDIN_FILENO, &stdin_termios);
        }
        shellCloseVprocStreams();
        if (dbg) {
            int stdin_host = STDIN_FILENO;
            VProc *vp = vprocCurrent();
            if (vp) {
                int translated = vprocTranslateFd(vp, STDIN_FILENO);
                if (translated >= 0) {
                    stdin_host = translated;
                }
            }
            fprintf(stderr,
                    "[tool-inline] stdio restore stdin=%d host=%d tty=%d vproc=%p session=%p\n",
                    STDIN_FILENO,
                    stdin_host,
                    pscalRuntimeStdinHasRealTTY() ? 1 : 0,
                    (void *)vprocCurrent(),
                    (void *)vprocSessionStdioCurrent());
        }
        shellRestoreSignalState(&sig_backup);
        shellRuntimeEnsureStandardFds();
        shellEnsureJobControl();
        shellJobControlRestoreForeground();
        if (dbg) {
            int shell_pid = vprocGetShellSelfPid();
            int sid = (shell_pid > 0) ? vprocGetSid(shell_pid) : -1;
            int fg = (sid > 0) ? vprocGetForegroundPgid(sid) : -1;
            fprintf(stderr,
                    "[tool-inline] restore complete shell=%d sid=%d fg=%d\n",
                    shell_pid,
                    sid,
                    fg);
        }
    } else if (dbg) {
        fprintf(stderr, "[tool-inline] pipeline-stage: skipped process stdio/signal restore\n");
    }
    if (cooperative_stop_scope && stage_pid_for_stop > 0) {
        vprocSetStopUnsupported(stage_pid_for_stop, false);
    }
    return status;
}

#define SHELL_TOOL_THREAD_STACK_SZ (8 * 1024 * 1024)

typedef struct PSCALRuntimeContext PSCALRuntimeContext;
extern PSCALRuntimeContext *PSCALRuntimeGetCurrentRuntimeContext(void) __attribute__((weak));
extern void PSCALRuntimeSetCurrentRuntimeContext(PSCALRuntimeContext *ctx) __attribute__((weak));

typedef struct {
    ShellToolEntryFn entry;
    int argc;
    char **argv;
    bool argv_owned;
    FrontendKind frontend_kind;
    bool frontend_reset_done;
    VProcSessionStdio *session_stdio;
    VProc *session_vproc;
    PSCALRuntimeContext *runtime_ctx;
#if defined(PSCAL_TARGET_IOS)
    ShellToolSuspendCheckpoint *suspend_checkpoint;
#endif
    int stdout_fd;
    int stderr_fd;
    int status;
    bool entry_returned;
    volatile int finished;
    volatile int worker_exited; /* set under end_lock before the worker ends: see shellToolReachWorker */
    /* The waiter wakes the thread that started the tool: see shellToolWaitForEnd. */
    pthread_mutex_t end_lock;
    pthread_cond_t end_cond;
    pthread_t worker_thread;
    bool use_shell_context;
#if defined(PSCAL_TARGET_IOS)
    /* Dedicated SIGINT catcher: sits in sigwait() (SIGINT blocked everywhere) so
     * a foreground Ctrl-C is dequeued reliably and turned into a SIGUSR1 poke to
     * the worker (longjmp interrupt) plus the VM abort flag. */
    pthread_t sigint_catcher_thread;
    bool sigint_catcher_active;
    pthread_t waiter_thread;
#endif
} ShellToolThreadContext;

static __thread sigjmp_buf gShellThreadJumpBuf;
static __thread int gShellThreadLastSignal = 0;

static void shellThreadSigintHandler(int signo) {
    gShellThreadLastSignal = signo;
    siglongjmp(gShellThreadJumpBuf, 1);
}

static void *shellToolThreadMain(void *arg) {
    ShellToolThreadContext *ctx = (ShellToolThreadContext *)arg;
    if (!ctx || !ctx->entry) {
        if (ctx) {
            ctx->status = 127;
            ctx->finished = 1;
        }
        return NULL;
    }
    ShellFrontendCleanupCtx cleanup_ctx = {
        .kind = ctx->frontend_kind,
        .reset_flag = &ctx->frontend_reset_done,
        .exited_flag = &ctx->worker_exited,
        .exited_lock = &ctx->end_lock,
#if defined(PSCAL_TARGET_IOS)
        .vm_before = pscalRunVm(),
#endif
    };
    pthread_cleanup_push(shellFrontendCleanup, &cleanup_ctx);
    bool dbg = SHELL_TOOL_DEBUG();
    int worker_pid = -1;
#if defined(PSCAL_TARGET_IOS)
    ShellToolSuspendCheckpoint *previous_checkpoint = gShellToolSuspendCheckpoint;
    bool installed_suspend_hooks = false;
#endif
    PSCALRuntimeContext *prev_runtime_ctx = NULL;
    if (PSCALRuntimeGetCurrentRuntimeContext) {
        prev_runtime_ctx = PSCALRuntimeGetCurrentRuntimeContext();
    }
    if (PSCALRuntimeSetCurrentRuntimeContext && ctx->runtime_ctx) {
        PSCALRuntimeSetCurrentRuntimeContext(ctx->runtime_ctx);
        if (getenv("PSCALI_VPROC_DEBUG")) {
            fprintf(stderr,
                    "[tool-thread] runtime ctx=%p\n",
                    (void *)ctx->runtime_ctx);
        }
    }
    VProcSessionStdio *prev_stdio = vprocSessionStdioCurrent();
    if (ctx->session_stdio) {
        vprocSessionStdioActivate(ctx->session_stdio);
    }
    bool vproc_active = false;
    if (ctx->session_vproc) {
        vprocRegisterThread(ctx->session_vproc, pthread_self());
        vprocActivate(ctx->session_vproc);
        vproc_active = true;
        worker_pid = vprocPid(ctx->session_vproc);
        if (worker_pid > 0 && ctx->frontend_kind != FRONTEND_KIND_SHELL) {
            /* Frontend tools run on a dedicated worker thread. Keep hard-stop
             * semantics enabled so Ctrl-Z parks the worker in-place and fg/bg
             * can resume the same execution context. */
            vprocSetStopUnsupported(worker_pid, false);
            vprocSetCooperativeStopWait(worker_pid, false);
        }
    }
#if defined(PSCAL_TARGET_IOS)
    if (ctx->suspend_checkpoint) {
        gShellToolSuspendCheckpoint = ctx->suspend_checkpoint;
        vmSetSuspendWaitHooks(shellToolSuspendCheckpointBeforeWait, shellToolSuspendCheckpointAfterWait);
        vprocSetStopWaitHooks(shellToolSuspendCheckpointBeforeWait, shellToolSuspendCheckpointAfterWait);
        installed_suspend_hooks = true;
    }
#endif
    if (dbg) {
        fprintf(stderr, "[tool-thread] worker start argc=%d entry=%p vproc=%p\n",
                ctx->argc, (void *)ctx->entry, (void *)ctx->session_vproc);
    }
    (void)ctx->stdout_fd;
    (void)ctx->stderr_fd;

    /* On iOS SIGINT is owned centrally: it stays BLOCKED on every thread and a
     * foreground Ctrl-C is dequeued by the tool-runner's dedicated sigwait
     * catcher, which sets the cooperative abort flag the VM polls
     * per-instruction (a longjmp out of a mid-instruction VM would corrupt it,
     * so we do not interrupt the worker via a signal). Keep SIGINT blocked here
     * and install no SIGINT handler. On other platforms SIGINT drives the
     * longjmp interrupt handler as before. */
    /* VM frontends abort cooperatively via the flag (a longjmp out of a
     * mid-instruction VM would corrupt it). Applets are plain read loops that
     * cannot poll the flag, so they need their blocking read() interrupted. */
    bool vm_frontend = (ctx->frontend_kind == FRONTEND_KIND_PASCAL ||
                        ctx->frontend_kind == FRONTEND_KIND_REA ||
                        ctx->frontend_kind == FRONTEND_KIND_AETHER ||
                        ctx->frontend_kind == FRONTEND_KIND_CLIKE);
    sigset_t unblock_mask;
    sigemptyset(&unblock_mask);
#if !defined(PSCAL_TARGET_IOS)
    sigaddset(&unblock_mask, SIGINT);
#else
    /* On iOS SIGINT stays BLOCKED on every worker (the sigwait catcher owns it).
     * For applets, unblock SIGUSR1 so the catcher's poke fires the longjmp
     * handler and unwinds the blocked read(). VM frontends keep SIGUSR1 blocked
     * (poke is then a harmless no-op) and rely on the flag. */
    if (!vm_frontend) {
        sigaddset(&unblock_mask, SIGUSR1);
    }
#endif
    sigaddset(&unblock_mask, SIGTSTP);
    pthread_sigmask(SIG_UNBLOCK, &unblock_mask, NULL);

    /* Install the cooperative longjmp handler. On iOS it is the SIGINT
     * disposition purely as a safety net (SIGINT stays blocked so it never
     * fires async -- it just guarantees the disposition is never SIG_DFL), and
     * for applets it is ALSO bound to SIGUSR1, which the catcher pokes to
     * interrupt a blocked read(). On other platforms it is the live SIGINT
     * interrupt handler. */
    struct sigaction sa, old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = shellThreadSigintHandler;
    sigemptyset(&sa.sa_mask);
    /* SA_RESTART is purposely omitted so we interrupt blocking calls */
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, &old_sa);
#if defined(PSCAL_TARGET_IOS)
    if (!vm_frontend) {
        struct sigaction usr1_old;
        sigaction(SIGUSR1, &sa, &usr1_old);
    }
#endif

    FrontendKind previous_kind = frontendPushKind(ctx->frontend_kind);
    ShellRuntimeState *thread_ctx = NULL;
    ShellRuntimeState *prev_ctx = NULL;
    if (ctx->use_shell_context) {
        thread_ctx = shellRuntimeCreateContext();
        prev_ctx = shellRuntimeActivateContext(thread_ctx);
    }

    gShellThreadLastSignal = 0;
    if (sigsetjmp(gShellThreadJumpBuf, 1) == 0) {
        if (ctx->stdout_fd >= 0) {
            dup2(ctx->stdout_fd, STDOUT_FILENO);
        }
        if (ctx->stderr_fd >= 0) {
            dup2(ctx->stderr_fd, STDERR_FILENO);
        }
        if (ctx->stdout_fd >= 0) {
            close(ctx->stdout_fd);
            ctx->stdout_fd = -1;
        }
        if (ctx->stderr_fd >= 0 && ctx->stderr_fd != ctx->stdout_fd) {
            close(ctx->stderr_fd);
            ctx->stderr_fd = -1;
        }
        ctx->status = ctx->entry(ctx->argc, ctx->argv);
#if defined(PSCAL_TARGET_IOS)
        /* A Ctrl-C that came where no program ran, while the source was read or a file closed: it would
         * have ended a process. */
        if (vm_frontend && vprocTakeInterrupt()) {
            ctx->status = 128 + SIGINT;
        }
#endif
    } else {
        /* Interrupted */
        ctx->status = 130;
    }
    ctx->entry_returned = true;

    if (ctx->use_shell_context) {
        shellRuntimeActivateContext(prev_ctx);
        shellRuntimeDestroyContext(thread_ctx);
    }
    frontendPopKind(previous_kind);

    if (ctx->argv_owned && ctx->argv) {
        for (int i = 0; i < ctx->argc; ++i) {
            free(ctx->argv[i]);
        }
        free(ctx->argv);
        ctx->argv = NULL;
    }

    (void)ctx->status;

    /* Restore signal handler. */
    sigaction(SIGINT, &old_sa, NULL);
    if (ctx->session_stdio) {
        vprocSessionStdioActivate(prev_stdio);
    }
    if (vproc_active) {
        vprocDeactivate();
    }
    if (PSCALRuntimeSetCurrentRuntimeContext && prev_runtime_ctx) {
        PSCALRuntimeSetCurrentRuntimeContext(prev_runtime_ctx);
    }
#if defined(PSCAL_TARGET_IOS)
    if (installed_suspend_hooks) {
        gShellToolSuspendCheckpoint = previous_checkpoint;
        if (previous_checkpoint) {
            vmSetSuspendWaitHooks(shellToolSuspendCheckpointBeforeWait, shellToolSuspendCheckpointAfterWait);
            vprocSetStopWaitHooks(shellToolSuspendCheckpointBeforeWait, shellToolSuspendCheckpointAfterWait);
        } else {
            vmSetSuspendWaitHooks(NULL, NULL);
            vprocSetStopWaitHooks(NULL, NULL);
        }
    }
#endif
    if (dbg) {
        fprintf(stderr, "[tool-thread] worker done status=%d\n", ctx->status);
    }
    pthread_cleanup_pop(1);
    return NULL;
}

static void *shellToolWaiterMain(void *arg) {
    /* In the app this thread counts as the tool's, and a kill of the tool would cancel it in the
     * join below, so finished would never be set. */
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    ShellToolThreadContext *ctx = (ShellToolThreadContext *)arg;
    void *exit_value = NULL;
    pthread_join(ctx->worker_thread, &exit_value);
    /* exit() is pthread_exit in the app, so Pascal's halt(3) ends the thread before
     * it can store a status. */
    if (!ctx->entry_returned && exit_value != PTHREAD_CANCELED) {
        ctx->status = (int)(intptr_t)exit_value & 0xff;
    }
    pthread_mutex_lock(&ctx->end_lock);
    ctx->finished = 1;
    pthread_cond_signal(&ctx->end_cond);
    pthread_mutex_unlock(&ctx->end_lock);
    if (SHELL_TOOL_DEBUG()) {
        fprintf(stderr, "[tool-thread] waiter signaled main\n");
    }
    return NULL;
}

/* Until the tool has ended, but not for longer than a moment: a Ctrl-Z is to be passed on meanwhile, and the
 * waiter may have been cancelled before it could say anything. */
static void shellToolWaitForEnd(ShellToolThreadContext *context) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 200 * 1000 * 1000;
    if (deadline.tv_nsec >= 1000 * 1000 * 1000) {
        deadline.tv_nsec -= 1000 * 1000 * 1000;
        deadline.tv_sec++;
    }
    pthread_mutex_lock(&context->end_lock);
    if (!context->finished && !context->worker_exited) {
        (void)pscalCondWait(&context->end_cond, &context->end_lock, &deadline);
    }
    pthread_mutex_unlock(&context->end_lock);
}

/* Signals the worker, or with 0 cancels it, if it hasn't ended. Once it has, the waiter joins it, and its handle is
 * another thread's or nothing's. */
static void shellToolReachWorker(ShellToolThreadContext *context, int sig) {
    pthread_mutex_lock(&context->end_lock);
    if (!context->worker_exited) {
        if (sig > 0) {
            (void)pthread_kill(context->worker_thread, sig);
        } else {
            pthread_cancel(context->worker_thread);
        }
    }
    pthread_mutex_unlock(&context->end_lock);
}

static void shellToolContextFree(ShellToolThreadContext *context) {
    /* The worker may have set its flag and still be giving back the lock. */
    pthread_mutex_lock(&context->end_lock);
    pthread_mutex_unlock(&context->end_lock);
    pthread_cond_destroy(&context->end_cond);
    pthread_mutex_destroy(&context->end_lock);
    free(context);
}

#if defined(PSCAL_TARGET_IOS)
/* Dedicated SIGINT catcher thread. With SIGINT blocked on every thread during
 * tool execution, a foreground Ctrl-C is delivered to whichever thread waits in
 * sigwait() for it -- reliably, and without ever reaching a SIG_DFL async
 * disposition that would kill the shell. Each catch (a) pokes the worker with
 * SIGUSR1 so a blocked applet read() or the VM loop unwinds via siglongjmp, and
 * (b) sets the cooperative abort flag the VM also polls per-instruction, plus a
 * poll-wake for blocked vproc waits.
 *
 * A cancel ends it, never a signal: macOS's sigwait() also takes what was sent to
 * another thread. A SIGINT that was to end one tool's catcher reached that of the
 * tool beside it, or of one in another tab, and was a Ctrl-C there. */
static void *shellToolSigintCatcherMain(void *arg) {
    ShellToolThreadContext *ctx = (ShellToolThreadContext *)arg;
    sigset_t wait_set;
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGINT);
    for (;;) {
        int caught = 0;
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
        int rc = sigwait(&wait_set, &caught);
        /* Now and then a cancel makes sigwait() return as if the signal had come. */
        pthread_testcancel();
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
        if (rc == 0 && caught == SIGINT) {
            /* Set the cooperative abort flag the VM polls per-instruction (the
             * safe path for frontends), wake any blocked vproc pipe/poll wait,
             * and poke the worker with SIGUSR1. The poke fires the longjmp
             * handler only on applet workers (which unblock SIGUSR1) to unwind a
             * blocked read(); VM-frontend workers keep SIGUSR1 blocked so the
             * poke is a harmless no-op for them. */
            pscalRuntimeRequestSigint();
            pscal_fd_poll_wakeup(NULL, 0);
            shellToolReachWorker(ctx, SIGUSR1);
        }
    }
    return NULL;
}

static void shellToolStopSigintCatcher(ShellToolThreadContext *ctx) {
    /* The join is a cancellation point, and the thread is to be joined once. */
    int cancel_state = PTHREAD_CANCEL_ENABLE;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    pthread_cancel(ctx->sigint_catcher_thread);
    pthread_join(ctx->sigint_catcher_thread, NULL);
    ctx->sigint_catcher_active = false;
    pthread_setcancelstate(cancel_state, NULL);
}
#endif

#if defined(PSCAL_TARGET_IOS)
/* The thread that started a tool has been cancelled. A kill can reach it and not the
 * worker: killing a background pipeline's subshell cancels the threads started under that
 * subshell, and the worker started under its stage. The worker's suspend checkpoint is in
 * this thread's stack, which went on its way out, and the worker's next read ended the
 * app. So the kill goes on to the worker, and this thread outlasts it. */
static void shellToolStarterCancelled(void *arg) {
    ShellToolThreadContext *context = (ShellToolThreadContext *)arg;
    shellToolReachWorker(context, 0);
    /* The worker's own flag: the same kill may have cancelled the waiter that sets finished. */
    while (!context->worker_exited) {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 10 * 1000 * 1000;
        nanosleep(&ts, NULL);
    }
    if (context->sigint_catcher_active) {
        shellToolStopSigintCatcher(context);
    }
    pthread_join(context->waiter_thread, NULL);
    shellToolContextFree(context);
}
#endif

static int shellRunToolInThread(ShellToolEntryFn entry,
                                int argc,
                                char **argv,
                                FrontendKind frontend_kind,
                                bool use_shell_context,
                                bool background,
                                bool *out_frontend_reset) {
    if (!entry) {
        return 127;
    }
    if (background) {
        ShellToolThreadContext *context =
            (ShellToolThreadContext *)calloc(1, sizeof(ShellToolThreadContext));
        if (!context) {
            return entry(argc, argv);
        }
        /* Avoid racing with shared argv if the caller frees it after return. */
        context->argv_owned = false;
        if (argv) {
            context->argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
            if (context->argv) {
                context->argv_owned = true;
                for (int i = 0; i < argc; ++i) {
                    if (argv[i]) {
                        context->argv[i] = strdup(argv[i]);
                        if (!context->argv[i]) {
                            context->argv_owned = false;
                            break;
                        }
                    }
                }
                context->argv[argc] = NULL;
            }
        }
        if (context->argv_owned == false) {
            /* Cloning failed; run synchronously to avoid use-after-free. */
            free(context->argv);
            free(context);
            return entry(argc, argv);
        }
        context->entry = entry;
        context->argc = argc;
        context->status = 0;
        context->finished = 0;
        context->frontend_kind = frontend_kind;
        context->use_shell_context = use_shell_context;
        context->session_stdio = vprocSessionStdioCurrent();
        context->session_vproc = vprocCurrent();
        context->runtime_ctx = PSCALRuntimeGetCurrentRuntimeContext
            ? PSCALRuntimeGetCurrentRuntimeContext()
            : NULL;
        pscalWaitLockInit(&context->end_lock);
        pthread_cond_init(&context->end_cond, NULL);
        /* No suspend checkpoint: it lives in the caller's frame, which ends as this returns. */
        context->stdout_fd = dup(STDOUT_FILENO);
        context->stderr_fd = dup(STDERR_FILENO);
        if (getenv("PSCALI_VPROC_DEBUG")) {
            fprintf(stderr,
                    "[tool-thread] spawn bg stdio=%p vproc=%p stdout_fd=%d stderr_fd=%d\n",
                    (void *)context->session_stdio,
                    (void *)context->session_vproc,
                    context->stdout_fd,
                    context->stderr_fd);
        }

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, SHELL_TOOL_THREAD_STACK_SZ);
        int create_rc = pthread_create(&context->worker_thread, &attr, shellToolThreadMain, context);
        pthread_attr_destroy(&attr);
        if (create_rc != 0) {
            free(context);
            return entry(argc, argv);
        }
        pthread_detach(context->worker_thread);
        return 0;
    }

    /* Heap-allocated rather than a stack local: the worker, waiter and SIGINT
     * catcher threads all receive this pointer, and on the iOS/vproc path their
     * lifetime is not strictly contained by this frame -- a stack local left
     * them dereferencing unmapped memory. The background path above already
     * heap-allocates for the same reason. Freed once the helpers are joined. */
    ShellToolThreadContext *context =
        (ShellToolThreadContext *)calloc(1, sizeof(ShellToolThreadContext));
    if (!context) {
        return entry(argc, argv);
    }
    context->entry = entry;
    context->argc = argc;
    context->argv = argv;
    context->status = 127;
    context->finished = 0;
    pscalWaitLockInit(&context->end_lock);
    pthread_cond_init(&context->end_cond, NULL);
    context->frontend_kind = frontend_kind;
    context->use_shell_context = use_shell_context;
    context->session_stdio = vprocSessionStdioCurrent();
    context->session_vproc = vprocCurrent();
    context->runtime_ctx = PSCALRuntimeGetCurrentRuntimeContext
        ? PSCALRuntimeGetCurrentRuntimeContext()
        : NULL;
#if defined(PSCAL_TARGET_IOS)
    context->suspend_checkpoint = gShellToolSuspendCheckpoint;
#endif
    /* Foreground runs keep the caller's stdio; use -1 to skip dup2. */
    context->stdout_fd = -1;
    context->stderr_fd = -1;
    if (getenv("PSCALI_VPROC_DEBUG")) {
        fprintf(stderr,
                "[tool-thread] spawn fg stdio=%p vproc=%p\n",
                (void *)context->session_stdio,
                (void *)context->session_vproc);
    }
    struct termios stdin_termios;
    bool stdin_termios_valid = shellToolTcgetattr(STDIN_FILENO, &stdin_termios);

    /* Block SIGINT and SIGURG on Main */
    sigset_t new_mask, old_mask;
    sigemptyset(&new_mask);
    sigaddset(&new_mask, SIGINT);
    sigaddset(&new_mask, SIGURG);
    pthread_sigmask(SIG_BLOCK, &new_mask, &old_mask);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, SHELL_TOOL_THREAD_STACK_SZ);
    int create_rc = pthread_create(&context->worker_thread, &attr, shellToolThreadMain, context);
    pthread_attr_destroy(&attr);
    if (create_rc != 0) {
        pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
        if (!use_shell_context) {
            int status = entry(argc, argv);
            if (stdin_termios_valid) {
                shellToolRestoreTermios(STDIN_FILENO, &stdin_termios);
            }
            shellToolContextFree(context);
            return status;
        }
        ShellRuntimeState *ctx = shellRuntimeCreateContext();
        ShellRuntimeState *prev = shellRuntimeActivateContext(ctx);
        int status = entry(argc, argv);
        shellRuntimeActivateContext(prev);
        shellRuntimeDestroyContext(ctx);
        if (stdin_termios_valid) {
            shellToolRestoreTermios(STDIN_FILENO, &stdin_termios);
        }
        shellToolContextFree(context);
        return status;
    }

    /* Spawn waiter */
    pthread_t waiter_thread;
    if (pthread_create(&waiter_thread, NULL, shellToolWaiterMain, context) != 0) {
        /* If waiter fails, just join worker directly (SIGINT won't work properly but we can't do much) */
        pthread_join(context->worker_thread, NULL);
        pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
        if (stdin_termios_valid) {
            shellToolRestoreTermios(STDIN_FILENO, &stdin_termios);
        }
        int waiter_failed_status = context->status;
        shellToolContextFree(context);
        return waiter_failed_status;
    }

#if defined(PSCAL_TARGET_IOS)
    context->waiter_thread = waiter_thread;
    /* Dedicated SIGINT catcher (sigwait): owns the foreground Ctrl-C. */
    context->sigint_catcher_active =
        (pthread_create(&context->sigint_catcher_thread, NULL,
                        shellToolSigintCatcherMain, context) == 0);
    pthread_cleanup_push(shellToolStarterCancelled, context);
#endif

    /* The worker's own flag too: the waiter may have been cancelled before it turned that off. */
    while (!context->finished && !context->worker_exited) {
        sigset_t pending;
        sigemptyset(&pending);
#if defined(PSCAL_TARGET_IOS)
        /* SIGINT is handled by the dedicated catcher thread; here only relay a
         * cooperative SIGTSTP request to vproc job control. */
        if (pscalRuntimeConsumeSigtstp()) {
            (void)vprocRequestControlSignal(SIGTSTP);
        }
#else
        if (pscalRuntimeConsumeSigint()) {
            shellToolReachWorker(context, SIGINT);
        }
        if (pscalRuntimeConsumeSigtstp()) {
            (void)vprocRequestControlSignal(SIGTSTP);
        }
        if (sigpending(&pending) == 0 && sigismember(&pending, SIGINT)) {
            shellToolReachWorker(context, SIGINT);
        }
#endif
        shellToolWaitForEnd(context);
    }

#if defined(PSCAL_TARGET_IOS)
    pthread_cleanup_pop(0);
    if (context->sigint_catcher_active) {
        shellToolStopSigintCatcher(context);
    }
#endif
    pthread_join(waiter_thread, NULL);
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    if (stdin_termios_valid) {
        shellToolRestoreTermios(STDIN_FILENO, &stdin_termios);
    }
    if (out_frontend_reset) {
        *out_frontend_reset = context->frontend_reset_done;
    }
    int final_status = context->status;
    shellToolContextFree(context);
    return final_status;
}

static const int kShellToolRunnerUnavailable = -32768;

static int __attribute__((unused)) shellSpawnToolProcess(const char *tool_name, int argc, char **argv) {
    const char *runner = getenv("PSCALI_TOOL_RUNNER_PATH");
    if (!runner || !*runner) {
        (void)tool_name;
        return kShellToolRunnerUnavailable;
    }
#if defined(PSCAL_TARGET_IOS)
    VProcSessionStdio *session = vprocSessionStdioCurrent();
    if (session && !vprocSessionStdioIsDefault(session)) {
        return kShellToolRunnerUnavailable;
    }
#endif

    size_t child_count = (size_t)argc + 1; // runner path + tool argv vector
    char **child_argv = (char **)calloc(child_count + 1, sizeof(char *));
    if (!child_argv) {
        fprintf(stderr, "%s: out of memory launching tool runner\n", tool_name);
        return 1;
    }

    child_argv[0] = (char *)runner;
    for (int i = 0; i < argc; ++i) {
        child_argv[i + 1] = argv[i];
    }

    pid_t pid = 0;
    int spawn_rc = posix_spawn(&pid, runner, NULL, NULL, child_argv, environ);
    free(child_argv);
    if (spawn_rc == EPERM || spawn_rc == ENOSYS) {
        return kShellToolRunnerUnavailable;
    }
    if (spawn_rc != 0) {
        fprintf(stderr, "%s: failed to launch tool runner: %s\n", tool_name, strerror(spawn_rc));
        return 127;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return 127;
    }

    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return 1;
}

static Value shellRunToolInEnvironment(VM *vm,
                                       const char *tool_name,
                                       ShellToolEntryFn entry,
                                       FrontendKind target_kind,
                                       int arg_count,
                                       Value *args) {
    if (SHELL_PIPE_DEBUG()) {
        fprintf(stderr, "[tool-dispatch] name=%s argc=%d\n", tool_name ? tool_name : "<null>", arg_count + 1);
    }
#if defined(PSCAL_TARGET_IOS)
    bool tool_dbg = SHELL_TOOL_DEBUG();
    /* Special-case exsh: on iOS we cannot exec a new process, so run exsh_main inline
     * with the provided arguments to preserve -c/script execution. */
    if (tool_name && strcmp(tool_name, "exsh") == 0 && entry) {
        int argc = arg_count + 1;
        char **argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
        if (!argv) {
            shellUpdateStatus(127);
            return makeVoid();
        }
        argv[0] = strdup("exsh");
        for (int i = 0; i < arg_count; ++i) {
            const Value *v = &args[i];
            const char *s = (VALUE_TYPE(*v) == TYPE_STRING && AS_STRING(*v)) ? AS_STRING(*v) : "";
            argv[i + 1] = strdup(s);
        }
        int status = entry(argc, argv);
        for (int i = 0; i <= argc; ++i) {
            free(argv[i]);
        }
        free(argv);
        shellUpdateStatus(status);
        return makeVoid();
    }
#endif
    FrontendKind previous_kind = frontendPushKind(target_kind);
    if (!entry) {
        runtimeError(vm, "%s: tool entrypoint unavailable", tool_name);
        shellUpdateStatus(127);
        frontendPopKind(previous_kind);
        return makeVoid();
    }

    PascalGlobalState pascal_state;
    pascalPushGlobalState(&pascal_state);

    int saved_param_count = gParamCount;
    char **saved_param_values = gParamValues;
    bool saved_param_owned = gShellPositionalOwned;
#if defined(PSCAL_TARGET_IOS)
    ShellToolSuspendCheckpoint suspend_checkpoint;
    shellToolSuspendCheckpointInstall(&suspend_checkpoint,
                                      &pascal_state,
                                      &saved_param_count,
                                      &saved_param_values,
                                      &saved_param_owned);
#endif

    const int argc = arg_count + 1;
    // Add one extra slot so argv[argc] stays NULL like a real C argv vector.
    char **argv = (char **)calloc((size_t)(argc + 1), sizeof(char *));
    if (!argv) {
        runtimeError(vm, "%s: out of memory", tool_name);
        shellUpdateStatus(1);
        pascalPopGlobalState(&pascal_state);
        frontendPopKind(previous_kind);
        return makeVoid();
    }

    bool ok = true;
    argv[0] = strdup(tool_name);
    if (!argv[0]) {
        ok = false;
    }

    for (int i = 0; ok && i < arg_count; ++i) {
        const Value *arg = &args[i];
        if (VALUE_TYPE(*arg) != TYPE_STRING) {
            runtimeError(vm, "%s: expected string arguments", tool_name);
            ok = false;
            break;
        }
        const char *src = AS_STRING(*arg) ? AS_STRING(*arg) : "";
        argv[i + 1] = strdup(src);
        if (!argv[i + 1]) {
            runtimeError(vm, "%s: out of memory", tool_name);
            ok = false;
        }
    }

    if (ok) {
        int status = kShellToolRunnerUnavailable;
#if !defined(PSCAL_TARGET_IOS)
        status = shellSpawnToolProcess(tool_name, argc, argv);
#endif
        if (status == kShellToolRunnerUnavailable && entry) {
            bool needs_shell_ctx = (target_kind == FRONTEND_KIND_SHELL);
            bool background = shellRuntimeCurrentBuiltinBackground();
#if defined(PSCAL_TARGET_IOS)
            if (SHELL_PIPE_DEBUG()) {
                fprintf(stderr, "[tool-dispatch] name=%s bg=%d worker=%d argc=%d\n",
                    tool_name ? tool_name : "<null>", (int)background, (int)gShellBackgroundWorkerActive, argc);
            }
            if (background && gShellBackgroundWorkerActive) {
                if (tool_dbg) {
                    fprintf(stderr, "[tool-inline] %s argc=%d (bg worker)\n", tool_name, argc);
                    for (int i = 0; i < argc; ++i) {
                        fprintf(stderr, "[tool-inline] argv[%d]=%s\n", i, argv[i] ? argv[i] : "(null)");
                    }
                }
                /* Already running inside a background worker: execute inline so redirections
                 * remain active for this thread. */
                bool frontend_reset = false;
                status = shellRunToolInlineWithRestore(entry, argc, argv, tool_dbg, target_kind, &frontend_reset);
                if (tool_dbg) {
                    fprintf(stderr, "[tool-inline] %s exit=%d\n", tool_name, status);
                }
            } else if (background || target_kind == FRONTEND_KIND_SHELL) {
                if (tool_dbg) {
                    fprintf(stderr, "[tool-thread] %s argc=%d bg=%d\n", tool_name, argc, (int)background);
                }
                bool frontend_reset = false;
                status = shellRunToolInThread(entry, argc, argv, target_kind, needs_shell_ctx, background, &frontend_reset);
                if (tool_dbg) {
                    fprintf(stderr, "[tool-thread] %s dispatched status=%d\n", tool_name, status);
                }
                if (!frontend_reset) {
                    shellInvalidateFrontendState(target_kind);
                }
            } else {
                /* Foreground non-shell frontends run on a dedicated worker so
                 * Ctrl-Z can stop/resume the frontend vproc (fg/bg) without
                 * parking the shell execution thread. */
                bool frontend_reset = false;
                status = shellRunToolInThread(entry, argc, argv, target_kind, needs_shell_ctx, false, &frontend_reset);
                if (!frontend_reset) {
                    shellInvalidateFrontendState(target_kind);
                }
            }
            /* For shell frontend, always reset in the caller because the shell
             * runtime structures are persistent. */
            if (target_kind == FRONTEND_KIND_SHELL) {
                shellInvalidateFrontendState(target_kind);
            }
            /* The frontend reset tears down its own symbol tables; reattach the saved
             * shell tables so pascalPopGlobalState does not attempt to free
             * already-destroyed structures. */
            globalSymbols = pascal_state.globalSymbols;
            constGlobalSymbols = pascal_state.constGlobalSymbols;
            localSymbols = pascal_state.localSymbols;
            procedure_table = pascal_state.procedure_table;
            current_procedure_table = pascal_state.current_procedure_table;
            type_table = pascal_state.type_table;
            /* For inline/background runs, return the actual worker status so the shell
             * prompt reflects tool success/failure. */
            gShellRuntime.last_status = status;
#else
            if (needs_shell_ctx || background) {
                status = shellRunToolInThread(entry, argc, argv, target_kind, needs_shell_ctx, background, NULL);
            } else {
                status = entry(argc, argv);
            }
            pascalInvalidateGlobalState();
#endif
        } else if (status == kShellToolRunnerUnavailable) {
            fprintf(stderr, "%s: tool runner unavailable and no builtin entry.\n", tool_name);
            status = 127;
        }
        fflush(NULL);
        shellUpdateStatus(status);
    } else {
        shellUpdateStatus(1);
    }

    for (int i = 0; i < argc; ++i) {
        free(argv[i]);
    }
    free(argv);

#if defined(PSCAL_TARGET_IOS)
    shellToolSuspendCheckpointClear(&suspend_checkpoint);
#endif
    gParamCount = saved_param_count;
    gParamValues = saved_param_values;
    gShellPositionalOwned = saved_param_owned;
    pascalPopGlobalState(&pascal_state);

    Value result = makeVoid();
    /* For synchronous iOS runs, the worker thread will set gShellRuntime.last_status.
     * Use that value when available to avoid a default 127 on success. */
    int final_status = shellRuntimeLastStatus();
    shellUpdateStatus(final_status);
    if (SHELL_PIPE_DEBUG()) {
        fprintf(stderr, "[tool-dispatch] %s final status=%d\n", tool_name ? tool_name : "<null>", final_status);
    }
    frontendPopKind(previous_kind);
    return result;
}

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} ShellStringVector;

static void shellStringVectorFree(ShellStringVector *vec) {
    if (!vec) {
        return;
    }
    for (size_t i = 0; i < vec->count; ++i) {
        free(vec->items[i]);
    }
    free(vec->items);
    vec->items = NULL;
    vec->count = 0;
    vec->capacity = 0;
}

static bool shellStringVectorPush(ShellStringVector *vec, const char *value) {
    if (!vec || !value) {
        return false;
    }
    if (vec->count == vec->capacity) {
        size_t new_cap = vec->capacity ? vec->capacity * 2 : 32;
        char **resized = (char **)realloc(vec->items, new_cap * sizeof(char *));
        if (!resized) {
            return false;
        }
        vec->items = resized;
        vec->capacity = new_cap;
    }
    vec->items[vec->count] = strdup(value);
    if (!vec->items[vec->count]) {
        return false;
    }
    vec->count++;
    return true;
}

static int shellLsCompare(const void *a, const void *b) {
    const char *const *lhs = (const char *const *)a;
    const char *const *rhs = (const char *const *)b;
    return strcasecmp(*lhs, *rhs);
}

static int shellBuiltinListDirectory(const char *path, bool show_all, bool show_almost_all) {
    DIR *dir = opendir(path);
    if (!dir) {
        fprintf(stderr, "ls: %s: %s\n", path, strerror(errno));
        return errno ? errno : 1;
    }

    ShellStringVector entries = {0};
    errno = 0;
    struct dirent *dent;
    while ((dent = readdir(dir)) != NULL) {
        if (dent->d_name[0] == '.') {
            if (!show_all) {
                if (!show_almost_all) {
                    continue;
                }
                if (strcmp(dent->d_name, ".") == 0 || strcmp(dent->d_name, "..") == 0) {
                    continue;
                }
            }
        }
        if (!shellStringVectorPush(&entries, dent->d_name)) {
            errno = ENOMEM;
            break;
        }
    }
    int err = errno;
    closedir(dir);

    if (err && err != 0) {
        shellStringVectorFree(&entries);
        fprintf(stderr, "ls: %s: %s\n", path, strerror(err));
        return err;
    }

    qsort(entries.items, entries.count, sizeof(char *), shellLsCompare);
    for (size_t i = 0; i < entries.count; ++i) {
        printf("%s\n", entries.items[i]);
    }
    shellStringVectorFree(&entries);
    return 0;
}

static int shellBuiltinListPath(const char *path, bool show_all, bool show_almost_all, bool print_header, bool needs_spacing) {
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "ls: %s: %s\n", path, strerror(errno));
        return errno ? errno : 1;
    }

    if (!S_ISDIR(st.st_mode)) {
        printf("%s\n", path);
        return 0;
    }

    if (print_header) {
        if (needs_spacing) {
            printf("\n");
        }
        printf("%s:\n", path);
    }
    return shellBuiltinListDirectory(path, show_all, show_almost_all);
}

Value vmBuiltinShellLs(VM *vm, int arg_count, Value *args) {
    bool show_all = false;
    bool show_almost_all = false;
    int index = 0;
    while (index < arg_count) {
        if (VALUE_TYPE(args[index]) != TYPE_STRING || !AS_STRING(args[index])) {
            break;
        }
        const char *word = AS_STRING(args[index]);
        if (word[0] != '-') {
            break;
        }
        if (strcmp(word, "--") == 0) {
            index++;
            break;
        }
        for (const char *opt = word + 1; *opt; ++opt) {
            if (*opt == 'a') {
                show_all = true;
                show_almost_all = false;
            } else if (*opt == 'A') {
                if (!show_all) {
                    show_almost_all = true;
                }
            } else {
                runtimeError(vm, "ls: unsupported option -%c", *opt);
                shellUpdateStatus(1);
                return makeVoid();
            }
        }
        index++;
    }

    int path_count = arg_count - index;
    const char *default_path = ".";
    const char **paths = NULL;
    if (path_count <= 0) {
        path_count = 1;
        paths = &default_path;
    } else {
        paths = (const char **)malloc(sizeof(const char *) * (size_t)path_count);
        if (!paths) {
            runtimeError(vm, "ls: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        for (int i = 0; i < path_count; ++i) {
            const Value *arg = &args[index + i];
            if (VALUE_TYPE(*arg) != TYPE_STRING || !AS_STRING(*arg)) {
                runtimeError(vm, "ls: expected string path arguments");
                free(paths);
                shellUpdateStatus(1);
                return makeVoid();
            }
            paths[i] = AS_STRING(*arg);
        }
    }

    int final_status = 0;
    for (int i = 0; i < path_count; ++i) {
        int rc = shellBuiltinListPath(paths[i], show_all, show_almost_all, path_count > 1, i > 0);
        if (rc != 0 && final_status == 0) {
            final_status = rc;
        }
    }
    if (paths != &default_path) {
        free(paths);
    }
    shellUpdateStatus(final_status);
    return makeVoid();
}

extern int pascal_main(int argc, char *argv[]);
extern int clike_main(int argc, char *argv[]);
extern int rea_main(int argc, char *argv[]);
extern int aether_main(int argc, char *argv[]);
extern int pscalvm_main(int argc, char *argv[]);
extern int pscaljson2bc_main(int argc, char **argv);
extern int exsh_main(int argc, char *argv[]);
#ifdef BUILD_DASCAL
extern int dascal_main(int argc, char *argv[]);
#endif
#ifdef BUILD_PSCALD
extern int pscald_main(int argc, char *argv[]);
extern int pscalasm_main(int argc, char *argv[]);
#endif

/* A frontend is a program, with an environment of its own on iOS. */
static Value shellRunToolBuiltin(VM *vm,
                                 const char *tool_name,
                                 ShellToolEntryFn entry,
                                 FrontendKind target_kind,
                                 int arg_count,
                                 Value *args) {
#if defined(PSCAL_TARGET_IOS)
    ShellProgramEnvScope program_env;
    shellProgramEnvEnter(&program_env, NULL);
    /* A shell runs right here with no process of its own, so it needs what a new one has. */
    bool is_shell = target_kind == FRONTEND_KIND_SHELL;
    ShellProgramScope program_scope;
    if (is_shell) {
        shellProgramScopeEnter(&program_scope);
    }
    Value result = shellRunToolInEnvironment(vm, tool_name, entry, target_kind, arg_count, args);
    int status = gShellRuntime.last_status;
    if (is_shell) {
        shellProgramScopeLeave(&program_scope);
    }
    shellProgramEnvLeave(&program_env);
    shellUpdateStatus(status);
    return result;
#else
    return shellRunToolInEnvironment(vm, tool_name, entry, target_kind, arg_count, args);
#endif
}

Value vmBuiltinShellPascal(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "pascal", pascal_main, FRONTEND_KIND_PASCAL, arg_count, args);
}

#ifdef BUILD_DASCAL
Value vmBuiltinShellDascal(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "dascal", dascal_main, FRONTEND_KIND_PASCAL, arg_count, args);
}
#endif

Value vmBuiltinShellClike(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "clike", clike_main, FRONTEND_KIND_CLIKE, arg_count, args);
}

Value vmBuiltinShellRea(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "rea", rea_main, FRONTEND_KIND_REA, arg_count, args);
}

Value vmBuiltinShellAether(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "aether", aether_main, FRONTEND_KIND_AETHER, arg_count, args);
}

Value vmBuiltinShellPscalVm(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "pscalvm", pscalvm_main, FRONTEND_KIND_PASCAL, arg_count, args);
}

Value vmBuiltinShellPscalJson2bc(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "pscaljson2bc", pscaljson2bc_main, FRONTEND_KIND_PASCAL, arg_count, args);
}

Value vmBuiltinShellExshTool(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "exsh", exsh_main, FRONTEND_KIND_SHELL, arg_count, args);
}

#ifdef BUILD_PSCALD
Value vmBuiltinShellPscald(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "pscald", pscald_main, FRONTEND_KIND_PASCAL, arg_count, args);
}

Value vmBuiltinShellPscalasm(VM *vm, int arg_count, Value *args) {
    return shellRunToolBuiltin(vm, "pscalasm", pscalasm_main, FRONTEND_KIND_PASCAL, arg_count, args);
}
#endif

#endif /* PSCAL_TARGET_IOS */

static int shellFlushBuiltinOutput(VM *vm, const char *name);

Value vmBuiltinShellFinger(VM *vm, int arg_count, Value *args) {
    const char *target_user = NULL;
    if (arg_count > 1) {
        runtimeError(vm, "finger: expected at most one username");
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (arg_count == 1) {
        if (VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0]) || !*AS_STRING(args[0])) {
            runtimeError(vm, "finger: expected username as string");
            shellUpdateStatus(1);
            return makeVoid();
        }
        target_user = AS_STRING(args[0]);
    }

    struct passwd *pw = NULL;
    if (target_user) {
        pw = getpwnam(target_user);
        if (!pw) {
            runtimeError(vm, "finger: user '%s' not found", target_user);
            shellUpdateStatus(1);
            return makeVoid();
        }
    } else {
        pw = getpwuid(getuid());
        if (!pw) {
            runtimeError(vm, "finger: unable to determine current user");
            shellUpdateStatus(1);
            return makeVoid();
        }
    }

    const char *login = (pw->pw_name && *pw->pw_name) ? pw->pw_name : "(unknown)";
    const char *gecos = (pw->pw_gecos && *pw->pw_gecos) ? pw->pw_gecos : "";
    const char *directory = (pw->pw_dir && *pw->pw_dir) ? pw->pw_dir : "(unknown)";
    const char *shell_path = (pw->pw_shell && *pw->pw_shell) ? pw->pw_shell : "(unknown)";

    char name_buffer[256];
    const char *display_name = gecos;
    if (*display_name) {
        const char *comma = strchr(display_name, ',');
        if (comma) {
            size_t copy_len = (size_t)(comma - display_name);
            if (copy_len >= sizeof(name_buffer)) {
                copy_len = sizeof(name_buffer) - 1;
            }
            memcpy(name_buffer, display_name, copy_len);
            name_buffer[copy_len] = '\0';
            display_name = name_buffer;
        }
    } else {
        display_name = "(unknown)";
    }

    printf("Login: %s\tName: %s\n", login, display_name);
    printf("Directory: %s\n", directory);
    printf("Shell: %s\n", shell_path);
    fflush(stdout);

    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellColon(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)arg_count;
    (void)args;
    shellUpdateStatus(0);
    return makeVoid();
}

static int shellEchoHexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static void shellEchoWriteString(const char *text,
                                 bool interpret,
                                 bool *stop_output,
                                 bool *emit_newline) {
    if (!text || !stop_output || !emit_newline) {
        return;
    }
    /* Once: in the apps the name looks up what the task's slot is now, which cost more than the character. */
    FILE *out = stdout;
    if (!interpret) {
        fputs(text, out);
        return;
    }
    const char *cursor = text;
    while (!*stop_output && cursor && *cursor) {
        char ch = *cursor++;
        if (ch == '\\') {
            char esc = *cursor;
            if (esc == '\0') {
                fputc('\\', out);
                break;
            }
            cursor++;
            switch (esc) {
                case 'a':
                    fputc('\a', out);
                    break;
                case 'b':
                    fputc('\b', out);
                    break;
                case 'c':
                    *emit_newline = false;
                    *stop_output = true;
                    return;
                case 'e':
                case 'E':
                    fputc(27, out);
                    break;
                case 'f':
                    fputc('\f', out);
                    break;
                case 'n':
                    fputc('\n', out);
                    break;
                case 'r':
                    fputc('\r', out);
                    break;
                case 't':
                    fputc('\t', out);
                    break;
                case 'v':
                    fputc('\v', out);
                    break;
                case '\\':
                    fputc('\\', out);
                    break;
                case '0': {
                    unsigned char value = 0;
                    int digits = 0;
                    while (digits < 3 && *cursor >= '0' && *cursor <= '7') {
                        value = (unsigned char)((value << 3) | (*cursor - '0'));
                        cursor++;
                        digits++;
                    }
                    fputc((char)value, out);
                    break;
                }
                case 'x': {
                    unsigned char value = 0;
                    int digits = 0;
                    while (digits < 2) {
                        int hex = shellEchoHexDigit(*cursor);
                        if (hex < 0) {
                            break;
                        }
                        value = (unsigned char)((value << 4) | (unsigned char)hex);
                        cursor++;
                        digits++;
                    }
                    if (digits == 0) {
                        fputs("\\x", out);
                    } else {
                        fputc((char)value, out);
                    }
                    break;
                }
                case 'u':
                case 'U': {
                    char bytes[6];
                    size_t count = 0;
                    const size_t most = esc == 'u' ? 4 : 8;
                    const size_t digits = shellScanUnicode(cursor, most, 0, most, bytes, &count);
                    if (digits > 0) {
                        fwrite(bytes, 1, count, out);
                        cursor += digits;
                        break;
                    }
                }
                    /* fall through */
                default:
                    fputc('\\', out);
                    fputc(esc, out);
                    break;
            }
        } else {
            fputc(ch, out);
        }
    }
}

/* `echo a >&-`: the write fails, the command does, and the text goes with it. */
static int shellFlushBuiltinOutput(VM *vm, const char *name) {
    /* glibc drops the text at the write that failed and keeps only the stream's flag, so the
     * flush after it succeeds. */
    if (fflush(stdout) == 0 && !ferror(stdout)) {
        return 0;
    }
    const int err = errno;
    shellDropUnwritten(stdout); /* before a trap runs, whose first output it would go out with */
    /* A reader that left: with SIGPIPE's default action the kernel has ended this shell or
     * stage by now, with no message. Ignored or trapped, it is a write error like any other. */
    int status = 128 + SIGPIPE;
#if !defined(PSCAL_TARGET_IOS)
    if (shellRuntimeEndingCame()) {
        shellRuntimeProcessPendingSignals(); /* with the reader's leaving for one: it dies here, unless in a substitution */
    }
#endif
    if (shellRuntimeSignalEndsCommand()) {
        status = 128 + SIGINT; /* the key ended the wait for a reader (shellOutputMayStop) */
    } else if (err != EPIPE || shellRuntimeGetSignalTrapAction(SIGPIPE) != SHELL_TRAP_ACTION_DEFAULT) {
        shellReportRecoverableError(vm, true, "%s: write error: %s", name, strerror(err));
        status = 1;
    }
    return status;
}

/* Bash does this after every builtin that prints. Left in the buffer, the text came out at the
 * next flush, wherever stdout was by then. */
static void shellCheckBuiltinOutput(VM *vm, const char *name) {
    int status = shellFlushBuiltinOutput(vm, name);
    if (status != 0) {
        shellUpdateStatus(status);
    }
}

Value vmBuiltinShellEcho(VM *vm, int arg_count, Value *args) {
    bool emit_newline = true;
    bool interpret_escapes = false;
    bool keep_escapes = false; /* -E, which counts for more than `shopt -s xpg_echo` */
    bool parsing_options = true;
    int first_arg = 0;

    for (int i = 0; i < arg_count; ++i) {
        if (!parsing_options) {
            first_arg = i;
            break;
        }
        Value val = args[i];
        const char *token = (VALUE_TYPE(val) == TYPE_STRING && AS_STRING(val)) ? AS_STRING(val) : "";
        if (!token) {
            token = "";
        }
        if (token[0] == '-' && token[1] != '\0') {
            bool valid = true;
            bool next_emit_newline = emit_newline;
            bool next_interpret = interpret_escapes;
            for (size_t j = 1; token[j] != '\0'; ++j) {
                char opt = token[j];
                if (opt == 'n') {
                    next_emit_newline = false;
                } else if (opt == 'e') {
                    next_interpret = true;
                } else if (opt == 'E') {
                    next_interpret = false;
                } else {
                    valid = false;
                    break;
                }
            }
            if (valid) {
                emit_newline = next_emit_newline;
                interpret_escapes = next_interpret;
                keep_escapes = !next_interpret && strpbrk(token, "eE");
                first_arg = i + 1;
                continue;
            }
        }
        parsing_options = false;
        first_arg = i;
        break;
    }
    if (parsing_options) {
        first_arg = arg_count;
    }

    /* echo -- prints the two dashes: it has no end-of-options marker. */
    bool stop_output = false;
    for (int i = first_arg; i < arg_count && !stop_output; ++i) {
        Value val = args[i];
        if (i > first_arg) {
            fputc(' ', stdout);
        }
        const char *text = (VALUE_TYPE(val) == TYPE_STRING && AS_STRING(val)) ? AS_STRING(val) : "";
        const bool interpret =
            interpret_escapes || (!keep_escapes && strchr(text, '\\') && shellShoptOptionEnabled("xpg_echo"));
        shellEchoWriteString(text, interpret, &stop_output, &emit_newline);
    }

    if (emit_newline && !stop_output) {
        fputc('\n', stdout);
    }

    shellUpdateStatus(shellFlushBuiltinOutput(vm, "echo"));
    return makeVoid();
}

Value vmBuiltinShellTrue(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)arg_count;
    (void)args;
    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellFalse(VM *vm, int arg_count, Value *args) {
    (void)vm;
    (void)arg_count;
    (void)args;
    shellUpdateStatus(1);
    return makeVoid();
}

static ssize_t shellReadSourceBytes(void *from, char *into, size_t room) {
    ssize_t got;
    do {
        got = shellSleepBeforeRead(*(int *)from) ? read(*(int *)from, into, room) : -1;
    } while (got < 0 && errno == EINTR && !shellWaitEndsHere());
    return got;
}

/* The text to source. A FIFO's other end may be long in coming, and what ends a `read` ends this: NULL then,
 * with EINTR. */
static char *shellReadSource(const char *path, size_t *length) {
    int fd;
    shellSignalsBreakCalls(true);
    do {
        fd = open(path, O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR && !shellWaitEndsHere());
    char *text = fd >= 0 ? pscalReadTextWith(shellReadSourceBytes, &fd, length) : NULL;
    int err = errno;
    shellSignalsBreakCalls(false);
    if (fd >= 0) {
        close(fd);
    }
    errno = err;
    return text;
}

Value vmBuiltinShellSource(VM *vm, int arg_count, Value *args) {
    const char *called = shellRuntimeCurrentCommandName();
    called = called && strcmp(called, ".") == 0 ? "." : "source";
    int first = 0;
    if (!shellSkipOptions(vm, called, arg_count, args, &first)) {
        return makeVoid();
    }
    args += first;
    arg_count -= first;
    const char *path = shellWordAt(arg_count, args, 0);
    if (!path) {
        shellReportRecoverableError(vm, true, "%s: filename argument required", called);
        shellUsage(vm, called);
        return makeVoid();
    }
    const char *base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    if (base && strcmp(base, ".exshrc.local") == 0 && access(path, F_OK) != 0) {
        /* ~/.exshrc.local is an optional per-device overlay; missing file should
         * not spam startup sessions that source it unconditionally. */
        shellUpdateStatus(0);
        return makeVoid();
    }
    /* A name with no slash is looked for on PATH, and then here. */
    char found_path[PATH_MAX];
    if (!strchr(path, '/')) {
        const char *search = shellSafeGetenv("PATH");
        while (search && *search) {
            const char *colon = strchr(search, ':');
            size_t n = colon ? (size_t)(colon - search) : strlen(search);
            int written = snprintf(found_path, sizeof(found_path), "%.*s/%s", (int)n, n ? search : ".", path);
            struct stat st;
            if (written > 0 && (size_t)written < sizeof(found_path) && stat(found_path, &st) == 0 &&
                S_ISREG(st.st_mode) && access(found_path, R_OK) == 0) {
                path = found_path;
                break;
            }
            search = colon ? colon + 1 : NULL;
        }
    }
    if (shellCallTooDeep(vm, path, "source", gShellTextDepth)) {
        return makeVoid();
    }
    size_t length = 0;
    char *source = shellReadSource(path, &length);
    if (!source) {
        if (errno == EINTR) {
            shellUpdateStatus(128 + SIGINT);
        } else if (errno == EISDIR) {
            shellReportRecoverableError(vm, true, "%s: %s: is a directory", called, path);
            shellUpdateStatus(1);
        } else {
            runtimeError(vm, "%s: %s", path, strerror(errno));
            shellUpdateStatus(1);
        }
        return makeVoid();
    }
    /* bash looks only at how many NULs there are here. */
    if (shellDropNulls(source, length) > 256) {
        runtimeError(vm, "source: %s: cannot execute binary file", path);
        shellUpdateStatus(126);
        free(source);
        return makeVoid();
    }

    char **saved_params = gParamValues;
    int saved_count = gParamCount;
    bool saved_owned = gShellPositionalOwned;

    int new_count = (arg_count > 1) ? (arg_count - 1) : 0;
    char **new_params = NULL;
    bool replaced_params = false;
    if (new_count > 0) {
        new_params = (char **)calloc((size_t)new_count, sizeof(char *));
        if (!new_params) {
            free(source);
            runtimeError(vm, "source: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        for (int i = 0; i < new_count; ++i) {
            if (VALUE_TYPE(args[i + 1]) != TYPE_STRING || !AS_STRING(args[i + 1])) {
                shellFreeParameterArray(new_params, i);
                free(source);
                runtimeError(vm, "source: arguments must be strings");
                shellUpdateStatus(1);
                return makeVoid();
            }
            new_params[i] = strdup(AS_STRING(args[i + 1]));
            if (!new_params[i]) {
                shellFreeParameterArray(new_params, i);
                free(source);
                runtimeError(vm, "source: out of memory");
                shellUpdateStatus(1);
                return makeVoid();
            }
        }
        gParamValues = new_params;
        gParamCount = new_count;
        gShellPositionalOwned = true;
        replaced_params = true;
    }

    ShellRunOptions opts = {0};
    opts.no_cache = 1;
    opts.quiet = true;
    const char *frontend_path = shellRuntimeGetArg0();
    opts.frontend_path = frontend_path ? frontend_path : "exsh";
    opts.exit_on_signal = shellRuntimeExitOnSignal();

    bool exit_requested = false;
    /* What it sets stays set, as for eval: `. lib.sh` with `set -e` in it. */
    opts.share_runtime_context = true;
    opts.suppress_warnings = true;
    ShellPipelineContext *caller_pipeline = &gShellRuntime.pipeline;
    ShellPipelineContext saved_pipeline = *caller_pipeline;
    bool pipeline_saved = caller_pipeline->stage_count <= 1;
    if (pipeline_saved) {
        memset(caller_pipeline, 0, sizeof(*caller_pipeline));
        caller_pipeline->pgid = -1;
    }
    bool frame_pushed = shellRuntimePushCallFrame("source", path, gShellCurrentCommandLine, false);
    int condition_depth = gShellConditionDepth;
    size_t loop_depth = gShellLoopStackSize;
    size_t case_depth = gShellCaseStack.count;
    bool err_trap_at_call = shellTrapIsLive(&gShellErrTrap);
    bool saved_trap_status_valid = gShellTrapStatusValid;
    gShellTrapStatusValid = false;
    gShellReturnScopeDepth++;
    gShellTextDepth++;
    gShellRuntime.trace_level++;
    int call_line = gShellCurrentCommandLine;
    /* Without set -T a DEBUG trap rests while the file runs, and what it does as it returns. */
    ShellTrapEntry resting = {0};
    if (gShellDebugTrap.command && !gShellRuntime.functrace_enabled) {
        resting = gShellDebugTrap;
        memset(&gShellDebugTrap, 0, sizeof(gShellDebugTrap));
    }
    int status = shellRunSource(source, path, &opts, &exit_requested);
    gShellCurrentCommandLine = call_line;
    gShellRuntime.trace_level--;
    gShellTextDepth--;
    shellUnwindChunk(loop_depth, case_depth);
    bool returned = gShellReturnPending;
    if (returned || gShellDiscardPending) {
        gShellConditionDepth = condition_depth;
    }
    gShellReturnPending = false;
    if (!exit_requested && !gShellDiscardPending) {
        shellRuntimeRunReturnTrap(returned, status);
    }
    if (resting.command) {
        if (gShellDebugTrap.action == SHELL_TRAP_ACTION_DEFAULT) {
            gShellDebugTrap = resting;
        } else {
            shellTrapClearEntry(&resting); /* the file has set its own */
        }
    }
    gShellReturnScopeDepth--;
    gShellTrapStatusValid = saved_trap_status_valid;
    if (pipeline_saved) {
        if (!shellRuntimeChunkLeftStages()) {
            shellResetPipeline();
        }
        *caller_pipeline = saved_pipeline;
    }
    if (frame_pushed) {
        shellRuntimePopCallFrame();
    }
    free(source);

    if (replaced_params) {
        if (gShellPositionalOwned) {
            shellFreeOwnedPositionalParameters();
        } else {
            gParamValues = NULL;
            gParamCount = 0;
        }
        gParamValues = saved_params;
        gParamCount = saved_count;
        gShellPositionalOwned = saved_owned;
    }

    if (exit_requested) {
        shellRuntimeRunExitTrapInPlace();
        shellRuntimeRequestExit();
        if (vm) {
            vm->exit_requested = true;
        }
    }
    if (gShellDiscardPending && vm) {
        vm->exit_requested = true;
        vm->current_builtin_name = "return";
    }

    shellUpdateStatus(exit_requested ? shellRuntimeLastStatus() : status);
    gShellErrTrapSkipOnce = !err_trap_at_call;
    return makeVoid();
}

Value vmBuiltinShellEval(VM *vm, int arg_count, Value *args) {
    int first = 0;
    if (!shellSkipOptions(vm, "eval", arg_count, args, &first)) {
        return makeVoid();
    }
    args += first;
    arg_count -= first;
    if (arg_count == 0) {
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (shellCallTooDeep(vm, "eval", "eval", gShellTextDepth)) {
        return makeVoid();
    }

    size_t total_len = 0;
    for (int i = 0; i < arg_count; ++i) {
        if (VALUE_TYPE(args[i]) != TYPE_STRING || !AS_STRING(args[i])) {
            runtimeError(vm, "eval: arguments must be strings");
            shellUpdateStatus(1);
            return makeVoid();
        }
        total_len += strlen(AS_STRING(args[i]));
        if (i + 1 < arg_count) {
            total_len += 1; // Space separator.
        }
    }

    char *script = (char *)malloc(total_len + 1);
    if (!script) {
        runtimeError(vm, "eval: out of memory");
        shellUpdateStatus(1);
        return makeVoid();
    }

    char *cursor = script;
    for (int i = 0; i < arg_count; ++i) {
        size_t len = strlen(AS_STRING(args[i]));
        memcpy(cursor, AS_STRING(args[i]), len);
        cursor += len;
        if (i + 1 < arg_count) {
            *cursor++ = ' ';
        }
    }
    *cursor = '\0';

    ShellRunOptions opts = {0};
    opts.no_cache = 1;
    opts.quiet = true;
    /* A name a script defines elsewhere is not worth a warning, here or under bash. */
    opts.suppress_warnings = true;
    const char *frontend_path = shellRuntimeGetArg0();
    opts.frontend_path = frontend_path ? frontend_path : "exsh";
    opts.exit_on_signal = shellRuntimeExitOnSignal();

    ShellSymbolTableScope table_scope;
    shellSymbolTableScopeInit(&table_scope);
    bool scope_pushed = false;
    bool can_run = true;
    if (!shellSymbolTableScopeIsActive()) {
        if (!shellSymbolTableScopePush(&table_scope)) {
            fprintf(stderr, "shell: failed to allocate symbol tables.\n");
            can_run = false;
        } else {
            scope_pushed = true;
        }
    }

    /* Its loops, options and locals are the caller's: `eval break`, `eval 'set -e'`. The
     * pipeline that called it is put aside, as for a function. */
    opts.share_runtime_context = true;
    ShellPipelineContext *caller_pipeline = &gShellRuntime.pipeline;
    ShellPipelineContext saved_pipeline = *caller_pipeline;
    bool pipeline_saved = caller_pipeline->stage_count <= 1;
    if (pipeline_saved) {
        memset(caller_pipeline, 0, sizeof(*caller_pipeline));
        caller_pipeline->pgid = -1;
    }
    bool exit_requested = false;
    int status = EXIT_FAILURE;
    bool err_trap_at_call = shellTrapIsLive(&gShellErrTrap);
    if (can_run || shellSymbolTableScopeIsActive()) {
        opts.first_line = gShellCurrentCommandLine;
        size_t loop_depth = gShellLoopStackSize;
        size_t case_depth = gShellCaseStack.count;
        gShellTextDepth++;
        gShellRuntime.trace_level++;
        status = shellRunSource(script, "<eval>", &opts, &exit_requested);
        gShellCurrentCommandLine = opts.first_line;
        gShellRuntime.trace_level--;
        gShellTextDepth--;
        shellUnwindChunk(loop_depth, case_depth);
    }
    if (pipeline_saved) {
        if (!shellRuntimeChunkLeftStages()) {
            shellResetPipeline();
        }
        *caller_pipeline = saved_pipeline;
    }

    if (scope_pushed) {
        shellSymbolTableScopePop(&table_scope);
    }

    free(script);

    if (!can_run && !shellSymbolTableScopeIsActive()) {
        shellUpdateStatus(1);
        return makeVoid();
    }

    if (exit_requested) {
        shellRuntimeRunExitTrapInPlace();
        shellRuntimeRequestExit();
        if (vm) {
            vm->exit_requested = true;
        }
        shellUpdateStatus(shellRuntimeLastStatus());
        return makeVoid();
    }

    if (gShellReturnPending || gShellDiscardPending) {
        /* `return` in the text: the caller's function ends too. */
        shellUpdateStatus(gShellReturnPending ? gShellReturnStatus : shellRuntimeLastStatus());
        if (vm) {
            vm->exit_requested = true;
            vm->current_builtin_name = "return";
        }
        return makeVoid();
    }

    shellUpdateStatus(status);
    gShellErrTrapSkipOnce = !err_trap_at_call;
    return makeVoid();
}

Value vmBuiltinShellLet(VM *vm, int arg_count, Value *args) {
    const int first = shellSkipDoubleDash(arg_count, args);
    if (first >= arg_count) {
        shellReportRecoverableError(vm, true, "let: expression expected");
        shellUpdateStatus(1);
        return makeVoid();
    }

    bool ok = true;
    long long last_value = 0;
    for (int i = first; i < arg_count; ++i) {
        Value value = args[i];
        if (VALUE_TYPE(value) != TYPE_STRING || !AS_STRING(value)) {
            runtimeError(vm, "let: arguments must be strings");
            shellMarkArithmeticError();
            ok = false;
            break;
        }
        long long expr_value = 0;
        if (!shellLetEvaluateExpression(AS_STRING(value), &expr_value)) {
            ok = false;
            break;
        }
        last_value = expr_value;
    }

    if (ok) {
        shellUpdateStatus(last_value != 0 ? 0 : 1);
    } else {
        shellUpdateStatus(1);
    }
    return makeVoid();
}

/* exit and logout. */
static Value shellLeave(VM *vm, const char *name, int arg_count, Value *args) {
    const int first = shellSkipDoubleDash(arg_count, args);
    const char *text = shellWordAt(arg_count, args, first);
    int code = shellRuntimeLastStatus();
    if (first < arg_count && IS_INTLIKE(args[first])) {
        code = (int)AS_INTEGER(args[first]);
    } else if (text && !shellParseReturnStatus(text, &code)) {
        shellReportRecoverableError(vm, true, "%s: %s: numeric argument required", name, text);
        code = 2;
    } else if (arg_count > first + 1) {
        /* And it stays, as in bash. */
        shellReportRecoverableError(vm, true, "%s: too many arguments", name);
        shellRuntimeDiscardCommand(vm);
        return makeVoid();
    }
    shellUpdateStatus(code);
    shellRuntimeRunExitTrapInPlace();
    shellRuntimeRequestExit();
    if (vm) {
        vm->exit_requested = true;
        vm->current_builtin_name = "exit";
    }
    return makeVoid();
}

Value vmBuiltinShellExit(VM *vm, int arg_count, Value *args) {
    return shellLeave(vm, "exit", arg_count, args);
}

Value vmBuiltinShellLogout(VM *vm, int arg_count, Value *args) {
    if (!shellShoptOptionEnabled("login_shell")) {
        shellReportRecoverableError(vm, true, "logout: not login shell: use `exit'");
        shellUpdateStatus(1);
        return makeVoid();
    }
    VM *previous_vm = shellSwapCurrentVm(vm);
    Value left = shellLeave(vm, "logout", arg_count, args);
    shellRestoreCurrentVm(previous_vm);
    return left;
}

Value vmBuiltinShellExecCommand(VM *vm, int arg_count, Value *args) {
    ShellCommand cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.pipeline_index = -1;

    size_t total_args = (arg_count > 0) ? (size_t)arg_count : 0;
    cmd.argv = (char **)calloc(total_args + 2, sizeof(char *));
    if (!cmd.argv) {
        runtimeError(vm, "exec: out of memory");
        shellUpdateStatus(1);
        return makeVoid();
    }

    cmd.argv[0] = strdup("exec");
    if (!cmd.argv[0]) {
        free(cmd.argv);
        runtimeError(vm, "exec: out of memory");
        shellUpdateStatus(1);
        return makeVoid();
    }
    cmd.argc = 1;
    cmd.argv[cmd.argc] = NULL;

    bool ok = true;
    for (int i = 0; i < arg_count && ok; ++i) {
        Value val = args[i];
        if (VALUE_TYPE(val) != TYPE_STRING || !AS_STRING(val)) {
            runtimeError(vm, "exec: arguments must be strings");
            shellUpdateStatus(1);
            ok = false;
            break;
        }
        char *copy = strdup(AS_STRING(val));
        if (!copy) {
            runtimeError(vm, "exec: out of memory");
            shellUpdateStatus(1);
            ok = false;
            break;
        }
        cmd.argv[cmd.argc++] = copy;
        cmd.argv[cmd.argc] = NULL;
    }

    /* `command exec cmd` and `builtin exec cmd` come this way. */
    if (ok && shellExecRunsAsCommand(&cmd)) {
        return shellRunExecAsCommand(vm, &cmd);
    }
    if (ok) {
        if (!shellExecuteExecBuiltin(vm, &cmd)) {
            shellUpdateStatus(1);
        }
    }

    shellFreeCommand(&cmd);
    return makeVoid();
}

/* What bash does with a command it cannot go on with: all that is running goes, down to what
 * the shell last read, and it reads on. In eval, source and a function that is several chunks,
 * and each one's caller stops too. */
static void shellRuntimeDiscardCommand(VM *vm) {
    shellUpdateStatus(1);
    gShellDiscardPending = true;
    if (vm) {
        vm->exit_requested = true;
        vm->current_builtin_name = "return";
    }
}

static int shellSkipDoubleDash(int arg_count, Value *args) {
    return (arg_count > 0 && VALUE_TYPE(args[0]) == TYPE_STRING && AS_STRING(args[0]) &&
            strcmp(AS_STRING(args[0]), "--") == 0) ? 1 : 0;
}

Value vmBuiltinShellReturn(VM *vm, int arg_count, Value *args) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    /* With no number it is $?, from before the trap if one is running: a trap's own commands
     * do not change it. */
    int status = gShellTrapStatusValid ? gShellTrapStatus : gShellRuntime.last_status;

    int first = shellSkipDoubleDash(arg_count, args);
    if (arg_count > first) {
        const char *text = VALUE_TYPE(args[first]) == TYPE_STRING ? AS_STRING(args[first]) : NULL;
        int parsed = 0;
        if (!text || !shellParseReturnStatus(text, &parsed)) {
            runtimeError(vm, "return: %s: numeric argument required", text ? text : "");
            status = 2;
        } else if (arg_count > first + 1) {
            runtimeError(vm, "return: too many arguments");
            shellRuntimeDiscardCommand(vm);
            shellRestoreCurrentVm(previous_vm);
            return makeVoid();
        } else {
            status = parsed;
        }
    }

    if (gShellReturnScopeDepth == 0 && gShellThreadReturnScope == 0) {
        runtimeError(vm, "return: can only `return' from a function or sourced script");
        shellUpdateStatus(2);
        shellRestoreCurrentVm(previous_vm);
        return makeVoid();
    }

    gShellReturnPriorStatus = gShellRuntime.last_status;
    shellUpdateStatus(status);
    /* An eval runs its text in a VM of its own, and has to pass this on. */
    gShellReturnPending = true;
    gShellReturnStatus = status;
    if (vm) {
        vm->exit_requested = true;
        vm->current_builtin_name = "return";
    }
    shellRestoreCurrentVm(previous_vm);
    return makeVoid();
}

/* As bash reads it: a sign, digits, a point and digits. Nothing is 0, and there is no exponent. */
static bool shellReadParseTimeout(const char *text, double *out) {
    if (!text) {
        return false;
    }
    const char *digits = text + (*text == '+' || *text == '-');
    const char *rest = digits + strspn(digits, "0123456789");
    if (*rest == '.') {
        rest += 1 + strspn(rest + 1, "0123456789");
    }
    if (*rest) {
        return false;
    }
    *out = strtod(digits, NULL);
    return *text != '-' || *out == 0;
}

/* $TMOUT is the limit of a `read` that names none. */
static double shellReadDefaultTimeout(void) {
    ShellLocalVariable *local = shellLocalScopeFind("TMOUT");
    double seconds = 0;
    return shellReadParseTimeout(local ? local->value : shellSafeGetenv("TMOUT"), &seconds) && seconds > 0 ? seconds : -1;
}

/* Up to a delimiter (-1 for none) or a number of bytes (-1 for no limit), for so many seconds in all (-1 for
 * no limit). With the time up, what has come by then is the text. */
static ShellReadLineResult shellReadUntilInner(int fd, int delimiter, long limit, double timeout, char **out_line,
                                               size_t *out_length) {
    *out_line = NULL;
    *out_length = 0;
    if (fd < 0) {
        return SHELL_READ_LINE_ERROR;
    }
    size_t capacity = 128;
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        return SHELL_READ_LINE_ERROR;
    }
    size_t length = 0;
    bool saw_any = false;
#if !defined(PSCAL_TARGET_IOS)
    const bool is_terminal = isatty(fd); /* where every key can be long in coming, and elsewhere a line's first byte */
#endif
    ShellReadLineResult result = SHELL_READ_LINE_OK;
    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);
    while (limit < 0 || (long)length < limit) {
        int ready = 1;
        double left = -1;
        if (timeout >= 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            left = timeout - (double)(now.tv_sec - started.tv_sec) - (double)(now.tv_nsec - started.tv_nsec) / 1e9;
            left = left < 0 ? 0 : left < 1e6 ? left : 1e6;
            if (timeout > 0 && left == 0) {
                result = SHELL_READ_LINE_TIMEOUT; /* However much there still is to read. */
                break;
            }
#if defined(PSCAL_TARGET_IOS)
            struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
            ready = poll(&pfd, 1, left > 0 ? (int)(left * 1000) + 1 : 0);
#endif
        }
#if !defined(PSCAL_TARGET_IOS)
        if (left >= 0 || !saw_any || is_terminal) {
            ready = shellSleepUntilReadable(fd, left, shellSignalsToActOn(true));
        }
#endif
        if (ready == 0) {
            if (left < 1e6) {
                result = SHELL_READ_LINE_TIMEOUT;
                break;
            }
            continue;
        }
        char ch = '\0';
        ssize_t n = ready > 0 ? read(fd, &ch, 1) : -1;
        if (n < 0) {
            bool interrupted = errno == EINTR;
            if (interrupted && !shellWaitEndsHere()) {
                continue;
            }
            free(buffer);
            return interrupted ? SHELL_READ_LINE_INTERRUPTED : SHELL_READ_LINE_ERROR;
        }
        if (n == 0) {
            if (!saw_any) {
                free(buffer);
                return SHELL_READ_LINE_EOF;
            }
            break;
        }
        saw_any = true;
        if (length + 2 >= capacity) {
            capacity *= 2;
            char *resized = (char *)realloc(buffer, capacity);
            if (!resized) {
                free(buffer);
                return SHELL_READ_LINE_ERROR;
            }
            buffer = resized;
        }
        buffer[length++] = ch;
        if (delimiter >= 0 && (unsigned char)ch == (unsigned char)delimiter) {
            break;
        }
    }
    buffer[length] = '\0';
    *out_line = buffer;
    *out_length = length;
    return result;
}

static ShellReadLineResult shellReadUntil(int fd, int delimiter, long limit, double timeout, char **out_line,
                                          size_t *out_length) {
    shellSignalsBreakCalls(true);
    ShellReadLineResult result = shellReadUntilInner(fd, delimiter, limit, timeout, out_line, out_length);
    shellSignalsBreakCalls(false);
    return result;
}

static const char *shellReadResolveIFS(void) {
    const char *ifs = shellCurrentIfs();
    if (!ifs) {
        return " \t\n";
    }
    return ifs;
}

static bool shellReadIsIFSDelimiter(const char *ifs, char ch) {
    if (!ifs) {
        return false;
    }
    for (const char *p = ifs; *p; ++p) {
        if (*p == ch) {
            return true;
        }
    }
    return false;
}

static bool shellReadIsIFSWhitespaceDelimiter(const char *ifs, char ch) {
    if (!ifs || *ifs == '\0') {
        return false;
    }
    if (!shellReadIsIFSDelimiter(ifs, ch)) {
        return false;
    }
    return isspace((unsigned char)ch) != 0;
}

static char *shellReadCopyValue(const char *text, bool raw_mode) {
    if (!text) {
        return strdup("");
    }

    if (raw_mode) {
        return strdup(text);
    }

    size_t length = strlen(text);
    char *copy = (char *)malloc(length + 1);
    if (!copy) {
        return NULL;
    }

    size_t out_index = 0;
    for (size_t i = 0; i < length; ++i) {
        char ch = text[i];
        if (ch == '\\' && i + 1 < length) {
            copy[out_index++] = text[++i];
        } else {
            copy[out_index++] = ch;
        }
    }
    copy[out_index] = '\0';
    return copy;
}

/* Past one field's delimiter: whitespace around it goes with it, so `1 : 2` is two fields. */
static char *shellReadSkipDelimiter(char *scan, const char *ifs) {
    if (*scan == '\0') {
        return scan;
    }
    bool white = shellReadIsIFSWhitespaceDelimiter(ifs, *scan);
    scan++;
    while (*scan && shellReadIsIFSWhitespaceDelimiter(ifs, *scan)) {
        scan++;
    }
    if (white && *scan && shellReadIsIFSDelimiter(ifs, *scan)) {
        scan++;
        while (*scan && shellReadIsIFSWhitespaceDelimiter(ifs, *scan)) {
            scan++;
        }
    }
    return scan;
}

static char *shellReadExtractField(char **cursor,
                                   bool last_field,
                                   bool raw_mode,
                                   const char *ifs) {
    if (!cursor) {
        return strdup("");
    }
    char *text = *cursor;
    if (!text) {
        return strdup("");
    }

    while (*text && shellReadIsIFSWhitespaceDelimiter(ifs, *text)) {
        text++;
    }

    char *scan = text;
    while (*scan) {
        if (!raw_mode && *scan == '\\') {
            if (scan[1] == '\0') {
                break;
            }
            scan += 2;
            continue;
        }
        if (shellReadIsIFSDelimiter(ifs, *scan)) {
            break;
        }
        scan++;
    }
    char *next = shellReadSkipDelimiter(scan, ifs);

    /* The last name takes the rest of the line, less the IFS whitespace at its end, an
     * escaped one included. If that rest is one field and what ends it, it gets the field. */
    if (last_field && *next) {
        char *end = text;
        for (char *p = text; *p; ++p) {
            bool escaped = !raw_mode && *p == '\\' && p[1];
            if (escaped) {
                p++;
            }
            if (!shellReadIsIFSWhitespaceDelimiter(ifs, *p)) {
                end = p + 1;
            }
        }
        scan = end;
        next = text + strlen(text);
    }

    char saved = *scan;
    *scan = '\0';
    char *value = shellReadCopyValue(text, raw_mode);
    *scan = saved;
    *cursor = next;
    return value;
}

/* One backslash escape of printf's format, or of a %b argument, which also reads \0NNN and stops the output at \c.
 * Returns how many bytes of the text it took. */
static size_t shellPrintfEscape(const char *text, bool argument, char bytes[6], size_t *count, bool *stop) {
    const char *plain = "a\ab\be\033E\033f\fn\nr\rt\tv\v\\\\";
    const char esc = text[1];
    *count = 1;
    for (const char *known = plain; *known; known += 2) {
        if (*known == esc) {
            bytes[0] = known[1];
            return 2;
        }
    }
    if (!argument && strchr("\"'?", esc)) {
        bytes[0] = esc;
        return 2;
    }
    if (argument && esc == 'c') {
        *count = 0;
        *stop = true;
        return 2;
    }
    if (esc >= '0' && esc <= '7') {
        /* A %b argument allows a leading zero on top of the three digits. */
        const size_t first = argument && esc == '0' ? 2 : 1;
        size_t at = first;
        int value = 0;
        for (; at < first + 3 && text[at] >= '0' && text[at] <= '7'; ++at) {
            value = value * 8 + (text[at] - '0');
        }
        bytes[0] = (char)value;
        return at;
    }
    if (esc == 'x' && isxdigit((unsigned char)text[2])) {
        const char digits[3] = {text[2], isxdigit((unsigned char)text[3]) ? text[3] : '\0', '\0'};
        bytes[0] = (char)strtol(digits, NULL, 16);
        return 2 + strlen(digits);
    }
    if (esc == 'u' || esc == 'U') {
        const size_t most = esc == 'u' ? 4 : 8;
        const size_t digits = shellScanUnicode(text + 2, most, 0, most, bytes, count);
        if (digits > 0) {
            return 2 + digits;
        }
    }
    bytes[0] = '\\';
    bytes[1] = esc;
    *count = 2;
    return 2;
}

static bool shellValueHasControlChar(const char *value);
static char *shellAnsiQuoteValue(const char *value);

/* %q: reads back as one word. */
static char *shellPrintfQuote(const char *text) {
    if (!*text) {
        return strdup("''");
    }
    if (shellValueHasControlChar(text) || !isValidUtf8Bytes(text, strlen(text))) {
        return shellAnsiQuoteValue(text);
    }
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    for (const char *cursor = text; *cursor; ++cursor) {
        unsigned char c = (unsigned char)*cursor;
        if (c < 0x80 && !isalnum(c) && !strchr("_@%+=:,./-", c)) {
            shellBufferAppendChar(&out, &length, &capacity, '\\');
        }
        shellBufferAppendChar(&out, &length, &capacity, (char)c);
    }
    return out;
}

/* printf at work: its arguments, and what it has put together. That goes out in pieces, or with -v into a variable. */
typedef struct {
    VM *vm;
    int arg_count;
    Value *args;
    int index; /* of the next argument */
    bool kept; /* -v: nothing goes out */
    bool failed;
    char *text;
    size_t length;
    size_t capacity;
    size_t gone; /* what went out before this text */
} ShellPrintf;

typedef struct {
    char flags[8];
    int width;     /* below 0, the blanks come behind */
    int precision; /* -1 without one */
    char letter;
    char *time_format; /* between the brackets of %(...)T */
} ShellPrintfSpec;

static void shellPrintfSend(ShellPrintf *p, size_t count) {
    if (p->kept || count == 0) {
        return;
    }
    fwrite(p->text, 1, count, stdout);
    p->gone += count;
    p->length -= count;
    memmove(p->text, p->text + count, p->length);
}

static void shellPrintfAdd(ShellPrintf *p, const char *bytes, size_t count) {
    shellBufferAppendSlice(&p->text, &p->length, &p->capacity, bytes, count);
    if (p->length > 65536) {
        shellPrintfSend(p, p->length);
    }
}

/* Whole lines go out before a message, and one that has begun comes behind it. */
static void shellPrintfFails(ShellPrintf *p) {
    size_t lines = p->length;
    while (lines > 0 && p->text[lines - 1] != '\n') {
        lines--;
    }
    shellPrintfSend(p, lines);
    p->failed = true;
}

static const char *shellPrintfNextArgument(ShellPrintf *p) {
    const char *text = shellWordAt(p->arg_count, p->args, p->index);
    p->index++;
    return text ? text : "";
}

/* 'c is the code of c. */
static bool shellPrintfCodeOf(const char *text, uint32_t *code) {
    if (text[0] != '\'' && text[0] != '"') {
        return false;
    }
    size_t advance = 0;
    if (!text[1] || !decodeUtf8Codepoint(text + 1, strlen(text + 1), code, &advance)) {
        *code = (unsigned char)text[1];
    }
    return true;
}

/* What comes before wrong text in a number still counts, and one without room is as large as there is room for. */
static void shellPrintfCheckNumber(ShellPrintf *p, const char *text, const char *end, int err) {
    if (*end) {
        shellPrintfFails(p);
        shellReportInvalidNumber(p->vm, "printf", text);
    } else if (err == ERANGE) {
        const bool failed = p->failed;
        shellPrintfFails(p);
        shellReportRecoverableError(p->vm, true, "printf: warning: %s: %s", text, strerror(err));
        p->failed = failed;
    }
}

static long long shellPrintfSigned(ShellPrintf *p) {
    const char *text = shellPrintfNextArgument(p);
    uint32_t code = 0;
    if (shellPrintfCodeOf(text, &code)) {
        return code;
    }
    char *end = NULL;
    errno = 0;
    const long long value = strtoll(text, &end, 0);
    shellPrintfCheckNumber(p, text, end, errno);
    return value;
}

static unsigned long long shellPrintfUnsigned(ShellPrintf *p) {
    const char *text = shellPrintfNextArgument(p);
    uint32_t code = 0;
    if (shellPrintfCodeOf(text, &code)) {
        return code;
    }
    char *end = NULL;
    errno = 0;
    const unsigned long long value = strtoull(text, &end, 0);
    shellPrintfCheckNumber(p, text, end, errno);
    return value;
}

static long double shellPrintfReal(ShellPrintf *p) {
    const char *text = shellPrintfNextArgument(p);
    uint32_t code = 0;
    if (shellPrintfCodeOf(text, &code)) {
        return code;
    }
    char *end = NULL;
    errno = 0;
    const long double value = strtold(text, &end);
    shellPrintfCheckNumber(p, text, end, errno);
    return value;
}

/* A width or a precision, from the format or from an argument. */
static const char *shellPrintfReadCount(ShellPrintf *p, const char *cursor, int *count) {
    long long value = 0;
    if (*cursor == '*') {
        value = shellPrintfSigned(p);
        cursor++;
    }
    for (; cursor[-1] != '*' && isdigit((unsigned char)*cursor); ++cursor) {
        value = value < INT_MAX ? value * 10 + (*cursor - '0') : value;
    }
    *count = value > INT_MAX ? INT_MAX : value < -INT_MAX ? -INT_MAX : (int)value;
    return cursor;
}

/* From behind the % to the letter. All numbers have the largest type there is, whatever stands in front of it. */
static const char *shellPrintfReadSpec(ShellPrintf *p, const char *cursor, ShellPrintfSpec *spec) {
    memset(spec, 0, sizeof(*spec));
    for (; *cursor && strchr("#'-+ 0", *cursor); ++cursor) {
        if (!strchr(spec->flags, *cursor)) {
            spec->flags[strlen(spec->flags)] = *cursor;
        }
    }
    cursor = shellPrintfReadCount(p, cursor, &spec->width);
    if (strchr(spec->flags, '-') && spec->width > 0) {
        spec->width = -spec->width;
    }
    spec->precision = -1;
    if (*cursor == '.') {
        cursor = shellPrintfReadCount(p, cursor + 1, &spec->precision);
    }
    cursor += strspn(cursor, "hjlLtz");
    if (*cursor == '(') {
        const char *end = cursor + 1;
        for (int open = 1; *end && (open += *end == '(' ? 1 : *end == ')' ? -1 : 0) > 0;) {
            end++;
        }
        if (*end && end[1] == 'T') {
            spec->time_format = strndup(cursor + 1, (size_t)(end - cursor - 1));
            cursor = end + 1;
        } else {
            const char wrong[2] = {*end ? end[1] : '\0', '\0'};
            shellPrintfFails(p);
            shellReportRecoverableError(p->vm, true, "printf: warning: `%s': invalid time format specification", wrong);
            return NULL;
        }
    }
    spec->letter = *cursor;
    return cursor;
}

/* A number, by libc: the width, the precision and the value are the last three. */
static void shellPrintfNumber(ShellPrintf *p, const ShellPrintfSpec *spec, const char *size, ...) {
    char format[32];
    snprintf(format, sizeof(format), "%%%s*.*%s%c", spec->flags, size, spec->letter);
    va_list measured;
    va_list written;
    va_start(measured, size);
    va_copy(written, measured);
    const int needed = vsnprintf(NULL, 0, format, measured);
    if (needed > 0 && shellBufferEnsure(&p->text, &p->length, &p->capacity, (size_t)needed)) {
        vsnprintf(p->text + p->length, (size_t)needed + 1, format, written);
        p->length += (size_t)needed;
        shellPrintfAdd(p, "", 0);
    }
    va_end(written);
    va_end(measured);
}

/* Counts bytes, as bash does. */
static void shellPrintfText(ShellPrintf *p, const ShellPrintfSpec *spec, const char *text, size_t length) {
    static const char kBlanks[] = "                                ";
    const bool behind = spec->width < 0;
    const size_t width = (size_t)(behind ? -spec->width : spec->width);
    if (spec->precision >= 0 && length > (size_t)spec->precision) {
        length = (size_t)spec->precision;
    }
    if (behind) {
        shellPrintfAdd(p, text, length);
    }
    for (size_t blanks = width > length ? width - length : 0; blanks > 0;) {
        const size_t some = blanks < sizeof(kBlanks) - 1 ? blanks : sizeof(kBlanks) - 1;
        shellPrintfAdd(p, kBlanks, some);
        blanks -= some;
    }
    if (!behind) {
        shellPrintfAdd(p, text, length);
    }
}

/* %b. False after a \c, which ends all of printf. */
static bool shellPrintfWithEscapes(ShellPrintf *p, const ShellPrintfSpec *spec, const char *text) {
    char *made = NULL;
    size_t length = 0;
    size_t capacity = 0;
    bool stop = false;
    while (*text && !stop) {
        if (*text == '\\' && text[1]) {
            char bytes[6];
            size_t count = 0;
            text += shellPrintfEscape(text, true, bytes, &count, &stop);
            shellBufferAppendSlice(&made, &length, &capacity, bytes, count);
        } else {
            shellBufferAppendChar(&made, &length, &capacity, *text++);
        }
    }
    shellPrintfText(p, spec, made ? made : "", length);
    free(made);
    return !stop;
}

/* %q, and %Q, whose precision cuts what is quoted and not the quoted text. */
static void shellPrintfQuoted(ShellPrintf *p, ShellPrintfSpec *spec, const char *text) {
    char *cut = NULL;
    if (spec->letter == 'Q' && spec->precision >= 0) {
        cut = strndup(text, (size_t)spec->precision);
        spec->precision = -1;
    }
    char *quoted = shellPrintfQuote(cut ? cut : text);
    if (quoted) {
        shellPrintfText(p, spec, quoted, strlen(quoted));
    }
    free(quoted);
    free(cut);
}

/* %(...)T: a time in seconds, as strftime writes it. -1 is now, as is no argument, and -2 when this shell began. */
static void shellPrintfTime(ShellPrintf *p, const ShellPrintfSpec *spec) {
    const long long given = p->index < p->arg_count ? shellPrintfSigned(p) : -1;
    const time_t seconds = given == -1 ? time(NULL) : given == -2 ? shellStartTime() : (time_t)given;
    char *text = shellTimeText(spec->time_format && *spec->time_format ? spec->time_format : "%X", seconds);
    if (text) {
        shellPrintfText(p, spec, text, strlen(text));
    }
    free(text);
}

/* One conversion. False if printf ends there. */
static bool shellPrintfConvert(ShellPrintf *p, ShellPrintfSpec *spec, size_t pass_start) {
    char fixed[32];
    switch (spec->letter) {
        case 'd':
        case 'i':
            shellPrintfNumber(p, spec, "ll", spec->width, spec->precision, shellPrintfSigned(p));
            return true;
        case 'u':
        case 'o':
        case 'x':
        case 'X':
            shellPrintfNumber(p, spec, "ll", spec->width, spec->precision, shellPrintfUnsigned(p));
            return true;
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A':
            shellPrintfNumber(p, spec, "L", spec->width, spec->precision, shellPrintfReal(p));
            return true;
        case 'p':
            snprintf(fixed, sizeof(fixed), "%p", (void *)(uintptr_t)shellPrintfUnsigned(p));
            shellPrintfText(p, spec, fixed, strlen(fixed));
            return true;
        case 'c':
        case 'C':
            /* Without an argument it is a NUL. */
            spec->precision = -1;
            fixed[0] = shellPrintfNextArgument(p)[0];
            shellPrintfText(p, spec, fixed, 1);
            return true;
        case 's':
        case 'S': {
            const char *text = shellPrintfNextArgument(p);
            shellPrintfText(p, spec, text, strlen(text));
            return true;
        }
        case 'T':
            if (spec->time_format) {
                shellPrintfTime(p, spec);
                return true;
            }
            break;
        case 'b':
            return shellPrintfWithEscapes(p, spec, shellPrintfNextArgument(p));
        case 'q':
        case 'Q':
            shellPrintfQuoted(p, spec, shellPrintfNextArgument(p));
            return true;
        case 'n': {
            /* Never libc's: its %n writes through the argument, and Darwin's aborts on it, which on iOS ends the
             * whole app. It counts from the start of this pass over the format, as in bash. */
            const char *name = shellPrintfNextArgument(p);
            if (!*name) {
                return true;
            }
            if (!shellIsValidEnvName(name)) {
                shellPrintfFails(p);
                shellReportRecoverableError(p->vm, true, "printf: `%s': not a valid identifier", name);
                return false;
            }
            snprintf(fixed, sizeof(fixed), "%zu", p->gone + p->length - pass_start);
            if (!shellTargetStore(p->vm, "printf", name, fixed)) {
                p->failed = true;
            }
            return !gShellExpansionFailed;
        }
        default:
            break;
    }
    shellPrintfFails(p);
    shellReportRecoverableError(p->vm, true, "printf: `%c': invalid format character", spec->letter);
    return false;
}

/* Once over the format. False if printf ends there, whatever arguments are left. */
static bool shellPrintfPass(ShellPrintf *p, const char *format) {
    const size_t pass_start = p->gone + p->length;
    for (const char *cursor = format; *cursor;) {
        if (*cursor == '\\' && cursor[1]) {
            char bytes[6];
            size_t count = 0;
            cursor += shellPrintfEscape(cursor, false, bytes, &count, NULL);
            shellPrintfAdd(p, bytes, count);
            continue;
        }
        if (*cursor != '%') {
            const size_t plain = strcspn(cursor + 1, "%\\") + 1;
            shellPrintfAdd(p, cursor, plain);
            cursor += plain;
            continue;
        }
        if (cursor[1] == '%') {
            shellPrintfAdd(p, cursor, 1);
            cursor += 2;
            continue;
        }
        ShellPrintfSpec spec;
        const char *letter = shellPrintfReadSpec(p, cursor + 1, &spec);
        if (!letter) {
            /* A time format that isn't one: the % is itself, and what follows is read again. */
            shellPrintfAdd(p, cursor++, 1);
            continue;
        }
        if (!*letter) {
            shellPrintfFails(p);
            shellReportRecoverableError(p->vm, true, "printf: `%s': missing format character", cursor);
            return false;
        }
        const bool goes_on = shellPrintfConvert(p, &spec, pass_start);
        free(spec.time_format);
        if (!goes_on) {
            return false;
        }
        cursor = letter + 1;
    }
    return true;
}

Value vmBuiltinShellPrintf(VM *vm, int arg_count, Value *args) {
    const char *variable = NULL;
    ShellOptions options = {.vm = vm, .name = "printf", .letters = "v:", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        variable = options.value;
        if (!shellTargetIsValid(vm, "printf", variable)) {
            shellUpdateStatus(2);
            return makeVoid();
        }
    }
    if (letter < 0) {
        return makeVoid();
    }
    const char *format = shellWordAt(arg_count, args, options.index);
    if (!format) {
        shellUsage(vm, "printf");
        return makeVoid();
    }
    ShellPrintf p = {
        .vm = vm, .arg_count = arg_count, .args = args, .index = options.index + 1, .kept = variable != NULL};
    /* Again for the arguments that are left, if the format takes any. */
    int before;
    do {
        before = p.index;
    } while (shellPrintfPass(&p, format) && p.index < arg_count && p.index > before);
    if (variable && !gShellExpansionFailed) {
        p.failed = !shellTargetStore(vm, "printf", variable, p.text ? p.text : "") || p.failed;
    }
    shellPrintfSend(&p, p.length);
    free(p.text);
    shellUpdateStatus(p.failed ? 1 : 0);
    return makeVoid();
}

typedef struct {
    const char *prompt;
    const char *array_name;
    bool raw;
    bool silent;
    bool exact; /* -N: no delimiter ends it, and nothing splits it */
    int delimiter;
    long limit; /* -1 without one */
    int fd;
    double timeout; /* -1 without one */
} ShellReadOptions;

/* The place of the first name, or -1 after a wrong option. */
static int shellReadParseOptions(VM *vm, int arg_count, Value *args, ShellReadOptions *out) {
    ShellOptions options = {
        .vm = vm, .name = "read", .letters = "rsea:d:i:n:N:p:t:u:", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        const char *value = options.value;
        bool ok = true;
        switch (letter) {
            case 'r': out->raw = true; break;
            case 's': out->silent = true; break;
            case 'a': out->array_name = value; break;
            case 'd': out->delimiter = (unsigned char)value[0]; break;
            case 'p': out->prompt = value; break;
            case 'n':
            case 'N':
                ok = shellParseLong(value, &out->limit) && out->limit >= 0 && out->limit <= INT_MAX;
                if (!ok) {
                    shellReportInvalidNumber(vm, "read", value);
                }
                out->exact = out->exact || letter == 'N';
                break;
            case 't':
                ok = shellReadParseTimeout(value, &out->timeout);
                if (!ok) {
                    shellReportRecoverableError(vm, true, "read: %s: invalid timeout specification", value);
                }
                break;
            case 'u': ok = shellOptionDescriptor(vm, "read", value, &out->fd); break;
            default: break; /* -e and -i are for a line editor `read` hasn't got here. */
        }
        if (!ok) {
            shellUpdateStatus(1);
            return -1;
        }
    }
    return letter < 0 ? -1 : options.index;
}

/* At a terminal, -s takes the echo away, and a read that doesn't end at the end of a line gets the keys as they come. */
static ShellReadLineResult shellReadAsAsked(const ShellReadOptions *options, char **line, size_t *length) {
    struct termios saved;
    bool changed = false;
    const bool keys = options->limit >= 0 || options->delimiter != '\n';
    if ((options->silent || keys) && shellToolTcgetattr(options->fd, &saved)) {
        struct termios wanted = saved;
        if (options->silent) {
            wanted.c_lflag &= ~(tcflag_t)ECHO;
        }
        if (keys) {
            wanted.c_lflag &= ~(tcflag_t)ICANON;
            wanted.c_cc[VMIN] = 1;
            wanted.c_cc[VTIME] = 0;
        }
        changed = shellToolTcsetattr(options->fd, TCSADRAIN, &wanted);
    }
    const ShellReadLineResult result = shellReadUntil(options->fd, options->exact ? -1 : options->delimiter, options->limit,
                                                      options->timeout, line, length);
    const int err = errno;
    if (changed) {
        shellToolTcsetattr(options->fd, TCSADRAIN, &saved);
    }
    errno = err;
    return result;
}

/* An indexed array for read -a and mapfile, or a message. */
static bool shellTargetTakesList(VM *vm, const char *builtin_name, const char *name) {
    if (shellReadonlyContains(name)) {
        shellReportRecoverableError(vm, true, "%s: readonly variable", name);
        return false;
    }
    if (shellArrayIsKeyed(shellArrayRegistryFindConst(name))) {
        shellReportRecoverableError(vm, true, "%s: %s: not an indexed array", builtin_name, name);
        return false;
    }
    return true;
}

/* All of the array at once: each element that is stored alone writes the whole of it again. */
static bool shellTargetStoreList(const char *name, const ShellLiteralArray *list) {
    char *text = shellLiteralText(name, list, false, false);
    const bool ok = text && shellAssignVariable(name, text + strlen(name) + 1, true);
    free(text);
    return ok;
}

/* Takes the value, and puts it into the list as the attributes of the array have it. */
static bool shellTargetListPut(const char *builtin_name, const char *name, ShellLiteralArray *list, long long index,
                               char *value) {
    char *attributed = value ? shellApplyVariableAttributesFor(name, value, builtin_name) : NULL;
    if (attributed) {
        free(value);
        value = attributed;
    }
    if (gShellExpansionFailed) {
        free(value);
        return false;
    }
    return shellLiteralPut(list, NULL, index, value);
}

/* -a: every field of the line. */
static bool shellReadStoreArray(VM *vm, const ShellReadOptions *options, char *line, const char *ifs) {
    if (!shellTargetTakesList(vm, "read", options->array_name)) {
        return false;
    }
    ShellLiteralArray list = {0};
    bool ok = true;
    char *cursor = line;
    while (cursor && *cursor && shellReadIsIFSWhitespaceDelimiter(ifs, *cursor)) {
        cursor++;
    }
    while (ok && cursor && *cursor) {
        char *field = shellReadExtractField(&cursor, false, options->raw, ifs);
        ok = shellTargetListPut("read", options->array_name, &list, (long long)list.count, field);
    }
    ok = ok && shellTargetStoreList(options->array_name, &list);
    shellLiteralFree(&list);
    return ok;
}

Value vmBuiltinShellRead(VM *vm, int arg_count, Value *args) {
    /* On iOS builds, shell builtins are globally registered and can shadow the
     * core VM "read" builtin. Non-shell frontends (e.g. tiny/clike bytecode)
     * pass VAR/file arguments as pointers, so route those calls to vmBuiltinRead. */
    bool from_vm = arg_count > 0;
    for (int i = 0; i < arg_count && from_vm; ++i) {
        from_vm = (VALUE_TYPE(args[i]) == TYPE_POINTER && AS_POINTER(args[i])) || VALUE_TYPE(args[i]) == TYPE_FILE;
    }
    if (from_vm) {
        return vmBuiltinRead(vm, arg_count, args);
    }

    ShellReadOptions options = {.delimiter = '\n', .limit = -1, .fd = STDIN_FILENO, .timeout = -1};
    const int first = shellReadParseOptions(vm, arg_count, args, &options);
    if (first < 0) {
        return makeVoid();
    }
    const char *first_name = shellWordAt(arg_count, args, first);
    if (options.array_name && !shellIsValidEnvName(options.array_name)) {
        shellReportRecoverableError(vm, true, "read: `%s': not a valid identifier", options.array_name);
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (first_name && !shellTargetIsValid(vm, "read", first_name)) {
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (options.timeout < 0) {
        options.timeout = shellReadDefaultTimeout();
    }
    if (options.timeout == 0) {
        /* Reads nothing: says whether there is something to read. */
        struct pollfd pfd = {.fd = options.fd, .events = POLLIN, .revents = 0};
        shellUpdateStatus(poll(&pfd, 1, 0) > 0 ? 0 : 1);
        return makeVoid();
    }
    fflush(stdout);
    struct termios unused;
    if (options.prompt && shellToolTcgetattr(options.fd, &unused)) {
        shellFdPrintf(STDERR_FILENO, "%s", options.prompt);
    }

    char *line = NULL;
    size_t length = 0;
    const ShellReadLineResult result = shellReadAsAsked(&options, &line, &length);
    bool ended = options.limit >= 0; /* or the input did, before the delimiter: the value is set and the status says so */
    if (result == SHELL_READ_LINE_OK && !options.exact && length > 0 &&
        (unsigned char)line[length - 1] == (unsigned char)options.delimiter) {
        line[--length] = '\0';
        ended = true;
    }
    if (result == SHELL_READ_LINE_ERROR) {
        shellReportRecoverableError(vm, true, "read: read error: %d: %s", options.fd, strerror(errno));
    }

    bool ok = true;
    if (result == SHELL_READ_LINE_OK || result == SHELL_READ_LINE_TIMEOUT || result == SHELL_READ_LINE_EOF) {
        /* -N and $REPLY take the text as it came: only names split it. */
        const char *ifs = options.exact || (!first_name && !options.array_name) ? "" : shellReadResolveIFS();
        char *cursor = line;
        if (options.array_name) {
            ok = shellReadStoreArray(vm, &options, line, ifs); /* and other names keep what they have */
        } else if (!first_name) {
            char *value = shellReadExtractField(&cursor, true, options.raw, ifs);
            ok = value && shellTargetStore(vm, "read", "REPLY", value);
            free(value);
        } else {
            for (int i = first; i < arg_count && ok; ++i) {
                const char *name = shellWordAt(arg_count, args, i);
                char *value = shellReadExtractField(&cursor, i + 1 == arg_count, options.raw, ifs);
                ok = value && shellTargetStore(vm, "read", name ? name : "", value);
                free(value);
            }
        }
    }
    free(line);

    if (result == SHELL_READ_LINE_TIMEOUT) {
        shellUpdateStatus(128 + SIGALRM);
    } else if (result == SHELL_READ_LINE_INTERRUPTED) {
        shellUpdateStatus(128 + SIGINT);
    } else {
        shellUpdateStatus(ok && result == SHELL_READ_LINE_OK && ended ? 0 : 1);
    }
    return makeVoid();
}

static void shellGetoptsSyncIndex(void) {
    char *text = shellLookupParameterValue("OPTIND", strlen("OPTIND"));
    if (text && !*text) {
        /* `local OPTIND` starts over, as a fresh value of 1 would. */
        gShellRuntime.getopts_index = 1;
        gShellRuntime.getopts_offset = 1;
        free(text);
    } else if (text) {
        char *end = NULL;
        long parsed = strtol(text, &end, 10);
        if (end && *end == '\0' && parsed >= 1 && parsed <= INT_MAX) {
            int previous = gShellRuntime.getopts_index;
            gShellRuntime.getopts_index = (int)parsed;
            if (gShellRuntime.getopts_index != previous || gShellRuntime.getopts_offset < 1) {
                gShellRuntime.getopts_offset = 1;
            }
        }
        free(text);
    } else if (gShellRuntime.getopts_index < 1) {
        gShellRuntime.getopts_offset = 1;
        shellGetoptsUpdateOptind(1);
    }
}

/* A letter getopts has found, or a mistake. */
typedef struct {
    char result;       /* what its variable gets: the letter, ? or : */
    char letter;       /* the wrong one */
    const char *value; /* what the letter took, NULL without */
    const char *message;
} ShellGetoptsFound;

/* From where the last call stopped; false at the end of the options. */
static bool shellGetoptsFind(const char *letters, int count, char *const *words, int *optind, ShellGetoptsFound *found) {
    int offset = gShellRuntime.getopts_offset > 1 ? gShellRuntime.getopts_offset : 1;
    gShellRuntime.getopts_offset = 1;
    const char *word = *optind <= count ? words[*optind - 1] : NULL;
    if (word && offset > 1 && (size_t)offset >= strlen(word)) {
        /* Other words than the last time. */
        offset = 1;
        word = ++(*optind) <= count ? words[*optind - 1] : NULL;
    }
    if (!word || word[0] != '-' || !word[1]) {
        return false;
    }
    if (strcmp(word, "--") == 0) {
        (*optind)++;
        return false;
    }
    const char letter = word[offset];
    const char *rest = word + offset + 1;
    const char *known = letter == ':' ? NULL : strchr(letters, letter);
    found->result = known ? letter : '?';
    found->letter = letter;
    found->message = known ? NULL : "illegal option";
    if (known && known[1] == ':') {
        (*optind)++;
        if (*rest) {
            found->value = rest;
        } else if (*optind <= count) {
            found->value = words[(*optind)++ - 1];
        } else {
            found->result = ':';
            found->message = "option requires an argument";
        }
    } else if (*rest) {
        gShellRuntime.getopts_offset = offset + 1;
    } else {
        (*optind)++;
    }
    return true;
}

Value vmBuiltinShellGetopts(VM *vm, int arg_count, Value *args) {
    int first = 0;
    if (!shellSkipOptions(vm, "getopts", arg_count, args, &first)) {
        return makeVoid();
    }
    const char *letters = shellWordAt(arg_count, args, first);
    const char *name = shellWordAt(arg_count, args, first + 1);
    if (!letters || !name) {
        shellUsage(vm, "getopts");
        return makeVoid();
    }
    /* The words behind the name, or the positional parameters. */
    int count = arg_count - first - 2;
    char **own = count > 0 ? (char **)calloc((size_t)count, sizeof(char *)) : NULL;
    for (int i = 0; i < count; ++i) {
        const char *word = shellWordAt(arg_count, args, first + 2 + i);
        if (own) {
            own[i] = (char *)(word ? word : "");
        }
    }
    char *const *words = own ? own : gParamValues;
    count = own ? count : gParamValues ? gParamCount : 0;

    /* A colon in front: the script reports the mistakes itself. */
    const bool silent = letters[0] == ':';
    letters += silent ? 1 : 0;
    shellGetoptsSyncIndex();
    int optind = gShellRuntime.getopts_index > 0 ? gShellRuntime.getopts_index : 1;
    ShellGetoptsFound found = {.result = '?'};
    const bool more = shellGetoptsFind(letters, count, words, &optind, &found);
    const char wrong[2] = {found.letter, '\0'};
    if (found.message && !silent) {
        found.result = '?';
        char *wanted = shellLookupParameterValue("OPTERR", strlen("OPTERR"));
        if (!wanted || strcmp(wanted, "0") != 0) {
            const char *script = shellRuntimeGetArg0();
            shellReportRecoverableError(vm, false, "%s: %s -- %c", script ? script : "exsh", found.message, found.letter);
        }
        free(wanted);
    }
    shellGetoptsUpdateOptind(optind);
    shellGetoptsSetOptarg(vm, found.message && silent ? wrong : found.value);

    const char result[2] = {found.result, '\0'};
    int status = more ? 0 : 1;
    if (!shellIsValidEnvName(name)) {
        shellReportRecoverableError(vm, true, "getopts: `%s': not a valid identifier", name);
        status = 1;
    } else if (!shellTargetStore(vm, "getopts", name, result)) {
        status = 2;
    }
    free(own);
    shellUpdateStatus(status);
    return makeVoid();
}


typedef struct {
    const char *called; /* mapfile or readarray */
    const char *name;
    int fd;
    int delimiter;
    bool strip;
    long most;   /* 0: all */
    long origin; /* -1: from 0, into an empty array */
    long skipped;
    const char *callback;
    long quantum;
} ShellMapfile;

static bool shellMapfileCount(VM *vm, const ShellMapfile *how, const char *text, long least, const char *what, long *out) {
    if (shellParseLong(text, out) && *out >= least && *out <= UINT_MAX) {
        return true;
    }
    shellReportRecoverableError(vm, true, "%s: %s: invalid %s", how->called, text, what);
    shellUpdateStatus(1);
    return false;
}

static bool shellMapfileParse(VM *vm, int arg_count, Value *args, ShellMapfile *how) {
    ShellOptions options = {
        .vm = vm, .name = how->called, .letters = "d:n:O:s:tu:C:c:", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        const char *value = options.value;
        bool ok = true;
        switch (letter) {
            case 'd': how->delimiter = (unsigned char)value[0]; break;
            case 't': how->strip = true; break;
            case 'C': how->callback = value; break;
            case 'n': ok = shellMapfileCount(vm, how, value, 0, "line count", &how->most); break;
            case 's': ok = shellMapfileCount(vm, how, value, 0, "line count", &how->skipped); break;
            case 'O': ok = shellMapfileCount(vm, how, value, 0, "array origin", &how->origin); break;
            case 'c': ok = shellMapfileCount(vm, how, value, 1, "callback quantum", &how->quantum); break;
            default:
                ok = shellOptionDescriptor(vm, how->called, value, &how->fd);
                shellUpdateStatus(ok ? 0 : 1);
                break;
        }
        if (!ok) {
            return false;
        }
    }
    if (letter < 0) {
        return false;
    }
    const char *name = shellWordAt(arg_count, args, options.index);
    how->name = name ? name : "MAPFILE";
    if (!*how->name) {
        shellReportRecoverableError(vm, true, "%s: empty array variable name", how->called);
        shellUpdateStatus(2);
        return false;
    }
    if (!shellIsValidEnvName(how->name)) {
        shellReportRecoverableError(vm, true, "%s: `%s': not a valid identifier", how->called, how->name);
        shellUpdateStatus(1);
        return false;
    }
    if (!shellTargetTakesList(vm, how->called, how->name)) {
        shellUpdateStatus(1);
        return false;
    }
    return true;
}

/* What the array holds now: -O keeps it, and a callback may have changed it. */
static void shellMapfileLoad(const char *name, ShellLiteralArray *list) {
    shellLiteralFree(list);
    memset(list, 0, sizeof(*list));
    const ShellArrayVariable *var = shellMakeArray(name, false) ? shellArrayRegistryFindConst(name) : NULL;
    for (size_t i = 0; var && i < var->count; ++i) {
        const long long index = var->keys && var->keys[i] ? strtoll(var->keys[i], NULL, 10) : (long long)i;
        (void)shellLiteralPut(list, NULL, index, strdup(var->values[i] ? var->values[i] : ""));
    }
}

/* -C: the command gets the index and the line that is about to go there. False if the shell doesn't go on. */
static bool shellMapfileCallBack(VM *vm, const ShellMapfile *how, long long index, const char *line) {
    char *command = NULL;
    size_t length = 0;
    size_t capacity = 0;
    char number[32];
    snprintf(number, sizeof(number), " %lld '", index);
    shellBufferAppendString(&command, &length, &capacity, how->callback);
    shellBufferAppendString(&command, &length, &capacity, number);
    for (const char *cursor = line; *cursor; ++cursor) {
        shellBufferAppendString(&command, &length, &capacity, *cursor == '\'' ? "'\\'" : "");
        shellBufferAppendChar(&command, &length, &capacity, *cursor);
    }
    shellBufferAppendChar(&command, &length, &capacity, '\'');
    Value text = makeString(command ? command : "");
    free(command);
    Value result = vmBuiltinShellEval(vm, 1, &text);
    freeValue(&result);
    freeValue(&text);
    return !gShellExitRequested && !(vm && vm->exit_requested);
}

Value vmBuiltinShellMapfile(VM *vm, int arg_count, Value *args) {
    const char *called = shellRuntimeCurrentCommandName();
    ShellMapfile how = {.called = called && strcmp(called, "readarray") == 0 ? "readarray" : "mapfile",
                        .fd = STDIN_FILENO,
                        .delimiter = '\n',
                        .origin = -1,
                        .quantum = 5000};
    if (!shellMapfileParse(vm, arg_count, args, &how)) {
        return makeVoid();
    }
    fflush(stdout);
    ShellLiteralArray list = {0};
    if (how.origin >= 0) {
        shellMapfileLoad(how.name, &list);
    }
    long long index = how.origin > 0 ? how.origin : 0;
    int status = 0;
    bool going = true;
    for (long seen = 0; going && (how.most == 0 || seen < how.skipped + how.most); ++seen) {
        char *line = NULL;
        size_t length = 0;
        const ShellReadLineResult result = shellReadUntil(how.fd, how.delimiter, -1, -1, &line, &length);
        if (result != SHELL_READ_LINE_OK) {
            free(line);
            /* What it has read by then stays, as under bash. */
            status = result == SHELL_READ_LINE_INTERRUPTED ? 128 + SIGINT : 0;
            break;
        }
        if (seen < how.skipped) {
            free(line);
            continue;
        }
        if (how.strip && length > 0 && (unsigned char)line[length - 1] == (unsigned char)how.delimiter) {
            line[--length] = '\0';
        }
        if (how.callback && (seen - how.skipped + 1) % how.quantum == 0) {
            going = shellTargetStoreList(how.name, &list) && shellMapfileCallBack(vm, &how, index, line);
            shellMapfileLoad(how.name, &list);
        }
        if (going) {
            going = shellTargetListPut(how.called, how.name, &list, index++, line);
            status = going ? 0 : 1;
        } else {
            free(line);
        }
    }
    if (!shellTargetStoreList(how.name, &list)) {
        status = 1;
    }
    shellLiteralFree(&list);
    shellUpdateStatus(status);
    return makeVoid();
}

Value vmBuiltinShellShift(VM *vm, int arg_count, Value *args) {
    const int first = shellSkipDoubleDash(arg_count, args);
    const char *text = shellWordAt(arg_count, args, first);
    long count = 1;
    if (text && !shellParseLong(text, &count)) {
        shellReportRecoverableError(vm, true, "shift: %s: numeric argument required", text);
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (arg_count > first + 1) {
        shellReportRecoverableError(vm, true, "shift: too many arguments");
        shellRuntimeDiscardCommand(vm);
        return makeVoid();
    }
    const int held = gParamValues ? gParamCount : 0;
    if (count < 0 || count > held) {
        /* Too many of them is a status and, unless the script asks for it, no message. */
        if (count < 0 || shellShoptOptionEnabled("shift_verbose")) {
            shellReportRecoverableError(vm, true, "shift: %s%sshift count out of range", text ? text : "", text ? ": " : "");
        }
        shellUpdateStatus(1);
        return makeVoid();
    }
    for (long i = 0; gShellPositionalOwned && i < count; ++i) {
        free(gParamValues[i]);
    }
    for (long i = count; count > 0 && i < held; ++i) {
        gParamValues[i - count] = gParamValues[i];
    }
    for (long i = held - count; i < held; ++i) {
        gParamValues[i] = NULL;
    }
    gParamCount = held - (int)count;
    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellSetenv(VM *vm, int arg_count, Value *args) {
    if (arg_count == 0) {
        void *walk = NULL;
        for (char **env = pscalEnvironWalkBegin(&walk); env && *env; ++env) {
            const char *eq = strchr(*env, '=');
            char *name = strndup(*env, eq ? (size_t)(eq - *env) : strlen(*env));
            if (name && !shellExportIsHidden(name) && !shellArrayRegistryFindConst(name)) {
                puts(*env);
            }
            free(name);
        }
        pscalEnvironWalkEnd(walk);
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "setenv: expected NAME [VALUE]");
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) != TYPE_STRING || !AS_STRING(args[0]) || AS_STRING(args[0])[0] == '\0') {
        runtimeError(vm, "setenv: variable name must be a non-empty string");
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (!shellIsValidEnvName(AS_STRING(args[0]))) {
        runtimeError(vm, "setenv: invalid variable name '%s'", AS_STRING(args[0]));
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (strchr(AS_STRING(args[0]), '=')) {
        runtimeError(vm, "setenv: variable name must not contain '='");
        shellUpdateStatus(1);
        return makeVoid();
    }
    const char *value = "";
    if (arg_count > 1) {
        if (VALUE_TYPE(args[1]) != TYPE_STRING || !AS_STRING(args[1])) {
            runtimeError(vm, "setenv: value must be a string");
            shellUpdateStatus(1);
            return makeVoid();
        }
        value = AS_STRING(args[1]);
    }
    if (!shellSetTrackedVariable(AS_STRING(args[0]), value, false)) {
        runtimeError(vm, "setenv: unable to set '%s': %s", AS_STRING(args[0]), strerror(errno));
        shellUpdateStatus(1);
        return makeVoid();
    }
    shellVariableSetExported(AS_STRING(args[0]), true);
    shellUpdateStatus(0);
    return makeVoid();
}

static ShellBindOption *shellBindFindOption(const char *name) {
    if (!name) {
        return NULL;
    }
    for (size_t i = 0; i < gShellBindOptionCount; ++i) {
        ShellBindOption *entry = &gShellBindOptions[i];
        if (entry->name && strcmp(entry->name, name) == 0) {
            return entry;
        }
    }
    return NULL;
}

static bool shellBindSetOptionOwned(char *name, char *value) {
    if (!name) {
        free(value);
        return false;
    }
    if (!value) {
        value = strdup("");
        if (!value) {
            free(name);
            return false;
        }
    }
    ShellBindOption *existing = shellBindFindOption(name);
    if (existing) {
        free(existing->value);
        existing->value = value;
        free(name);
        return true;
    }
    ShellBindOption *resized = (ShellBindOption *)realloc(
        gShellBindOptions, (gShellBindOptionCount + 1) * sizeof(ShellBindOption));
    if (!resized) {
        free(name);
        free(value);
        return false;
    }
    gShellBindOptions = resized;
    gShellBindOptions[gShellBindOptionCount].name = name;
    gShellBindOptions[gShellBindOptionCount].value = value;
    gShellBindOptionCount++;
    return true;
}

static void shellBindPrintOptions(void) {
    for (size_t i = 0; i < gShellBindOptionCount; ++i) {
        ShellBindOption *entry = &gShellBindOptions[i];
        if (!entry->name) {
            continue;
        }
        const char *value = entry->value ? entry->value : "";
        printf("set %s %s\n", entry->name, value);
    }
}

static ShellOptionEntry *shellShoptFindOption(const char *name) {
    if (!name) {
        return NULL;
    }
    for (size_t i = 0; i < gShellOptionCount; ++i) {
        ShellOptionEntry *entry = &gShellOptions[i];
        if (entry->name && strcmp(entry->name, name) == 0) {
            return entry;
        }
    }
    return NULL;
}

static bool shellShoptOptionEnabled(const char *name) {
    ShellOptionEntry *entry = shellShoptFindOption(name);
    return entry && entry->enabled;
}

Value vmBuiltinShellBind(VM *vm, int arg_count, Value *args) {
    bool ok = true;
    bool print_bindings = false;
    int index = 0;
    bool parsing_options = true;
    bool interactive = shellRuntimeIsInteractive();
    while (index < arg_count && parsing_options && ok) {
        Value v = args[index];
        if (VALUE_TYPE(v) != TYPE_STRING || !AS_STRING(v)) {
            runtimeError(vm, "bind: arguments must be strings");
            ok = false;
            break;
        }
        const char *token = AS_STRING(v);
        if (strcmp(token, "--") == 0) {
            parsing_options = false;
            index++;
            break;
        }
        if (token[0] == '-' && token[1] != '\0') {
            size_t len = strlen(token);
            for (size_t i = 1; i < len && ok; ++i) {
                char opt = token[i];
                if (opt == 'p') {
                    print_bindings = true;
                } else {
                    runtimeError(vm, "bind: unsupported option '-%c'", opt);
                    ok = false;
                    break;
                }
            }
            index++;
            continue;
        }
        parsing_options = false;
    }

    for (; ok && index < arg_count; ++index) {
        Value v = args[index];
        if (VALUE_TYPE(v) != TYPE_STRING || !AS_STRING(v)) {
            runtimeError(vm, "bind: arguments must be strings");
            ok = false;
            break;
        }
        const char *text = AS_STRING(v);
        if (strncmp(text, "set", 3) == 0) {
            const char *cursor = text + 3;
            if (*cursor && !isspace((unsigned char)*cursor)) {
                continue;
            }
            while (*cursor && isspace((unsigned char)*cursor)) {
                cursor++;
            }
            if (*cursor == '\0') {
                runtimeError(vm, "bind: expected readline option name");
                ok = false;
                break;
            }
            const char *name_start = cursor;
            while (*cursor && !isspace((unsigned char)*cursor)) {
                cursor++;
            }
            size_t name_len = (size_t)(cursor - name_start);
            while (*cursor && isspace((unsigned char)*cursor)) {
                cursor++;
            }
            const char *value_start = cursor;
            const char *value_end = value_start + strlen(value_start);
            while (value_end > value_start && isspace((unsigned char)value_end[-1])) {
                value_end--;
            }
            size_t value_len = (size_t)(value_end - value_start);
            char *name_copy = strndup(name_start, name_len);
            char *value_copy = strndup(value_start, value_len);
            if (!name_copy || !value_copy) {
                free(name_copy);
                free(value_copy);
                runtimeError(vm, "bind: out of memory");
                ok = false;
                break;
            }
            if (!shellBindSetOptionOwned(name_copy, value_copy)) {
                runtimeError(vm, "bind: out of memory");
                ok = false;
                break;
            }
        }
    }

    if (ok && print_bindings) {
        shellBindPrintOptions();
    }

    if (ok && !interactive) {
        const char *script = shellRuntimeGetArg0();
        if (!script || !*script) {
            script = "exsh";
        }
        int line = shellRuntimeCurrentCommandLine();
        if (line > 0) {
            fprintf(stderr, "%s: line %d: bind: warning: line editing not enabled\n", script, line);
        } else {
            fprintf(stderr, "%s: bind: warning: line editing not enabled\n", script);
        }
    }

    int status = ok ? 0 : 1;
    shellUpdateStatus(status);
    return makeVoid();
}

static void shellTextAddQuoted(ShellText *out, const char *value) {
    shellTextAdd(out, "\"");
    for (const char *cursor = value; *cursor; ++cursor) {
        if (strchr("\"\\$`", *cursor)) {
            shellTextAdd(out, "\\");
        }
        shellTextAddSlice(out, cursor, 1);
    }
    shellTextAdd(out, "\"");
}

/* Control characters only: the rest of a value prints as it is. */
static bool shellValueHasControlChar(const char *value) {
    for (const char *cursor = value; *cursor; ++cursor) {
        unsigned char c = (unsigned char)*cursor;
        if (c < 0x20 || c == 0x7f) {
            return true;
        }
    }
    return false;
}

static char *shellAnsiQuoteValue(const char *value) {
    char *quoted = (char *)malloc(strlen(value) * 4 + 4);
    if (!quoted) {
        return NULL;
    }
    char *out = quoted;
    *out++ = '$';
    *out++ = '\'';
    for (const char *cursor = value; *cursor; ++cursor) {
        unsigned char c = (unsigned char)*cursor;
        const char *escapes = "\033E\aa\bb\ff\nn\rr\tt\vv\\\\''";
        const char *found = NULL;
        for (const char *e = escapes; *e && !found; e += 2) {
            found = (unsigned char)*e == c ? e : NULL;
        }
        if (found) {
            *out++ = '\\';
            *out++ = found[1];
        } else if (c < 0x20 || c == 0x7f) {
            out += sprintf(out, "\\%03o", c);
        } else if (c < 0x80) {
            *out++ = (char)c;
        } else {
            /* A character stays, and a byte that belongs to none shows its number. */
            uint32_t codepoint = 0;
            size_t advance = 1;
            if (decodeUtf8Codepoint(cursor, strlen(cursor), &codepoint, &advance)) {
                memcpy(out, cursor, advance);
                out += advance;
                cursor += advance - 1;
            } else {
                out += sprintf(out, "\\%03o", c);
            }
        }
    }
    *out++ = '\'';
    *out = '\0';
    return quoted;
}

/* Whether the shell would read something into it. */
static bool shellValueHasMetas(const char *value) {
    for (const char *cursor = value; *cursor; ++cursor) {
        if (strchr(" '\"\\|&;()<>!{}*[?]^$`", *cursor) || (*cursor == '#' && cursor == value) ||
            (*cursor == '~' && (cursor == value || cursor[-1] == '=' || cursor[-1] == ':'))) {
            return true;
        }
    }
    return false;
}

/* A value as `set` shows it: quoted only if it has to be. */
static char *shellSetQuoteValue(const char *value) {
    if (shellValueHasControlChar(value)) {
        return shellAnsiQuoteValue(value);
    }
    if (!shellValueHasMetas(value)) {
        return strdup(value);
    }
    size_t quotes = 0;
    for (const char *cursor = value; *cursor; ++cursor) {
        quotes += *cursor == '\'' ? 1 : 0;
    }
    char *quoted = (char *)malloc(strlen(value) + quotes * 3 + 3);
    if (!quoted) {
        return NULL;
    }
    char *out = quoted;
    *out++ = '\'';
    for (const char *cursor = value; *cursor; ++cursor) {
        if (*cursor == '\'') {
            memcpy(out, "'\\''", 4);
            out += 4;
        } else {
            *out++ = *cursor;
        }
    }
    *out++ = '\'';
    *out = '\0';
    return quoted;
}

static void shellTextAddElement(ShellText *out, const char *text) {
    char *quoted = shellValueHasControlChar(text) ? shellAnsiQuoteValue(text) : NULL;
    if (quoted) {
        shellTextAdd(out, quoted);
        free(quoted);
    } else {
        shellTextAddQuoted(out, text);
    }
}

static void shellDeclarePrintElementText(const char *text) {
    ShellText out = {0};
    shellTextAddElement(&out, text);
    shellTextPrint(&out);
}

/* ([0]="x" [1]="y"), or as ${a[@]@K} has it: 0 "x" 1 "y". */
static void shellTextAddArray(ShellText *out, const ShellArrayVariable *array_var, bool declared) {
    const bool keyed = shellArrayIsKeyed(array_var);
    shellTextAdd(out, declared ? "(" : "");
    for (size_t i = 0; i < array_var->count; ++i) {
        const char *key = array_var->keys ? array_var->keys[i] : NULL;
        char number[24];
        if (!key) {
            snprintf(number, sizeof(number), "%zu", i);
        }
        shellTextAdd(out, i > 0 ? " " : "");
        shellTextAdd(out, declared ? "[" : "");
        if (key && keyed && (shellValueHasControlChar(key) || shellValueHasMetas(key) || strcmp(key, "@") == 0)) {
            shellTextAddElement(out, key);
        } else {
            shellTextAdd(out, key ? key : number);
        }
        shellTextAdd(out, declared ? "]=" : " ");
        shellTextAddElement(out, array_var->values[i] ? array_var->values[i] : "");
    }
    shellTextAdd(out, keyed && array_var->count > 0 ? " " : "");
    shellTextAdd(out, declared ? ")" : "");
}

static void shellDeclarePrintArrayValues(const ShellArrayVariable *array_var) {
    ShellText out = {0};
    shellTextAddArray(&out, array_var, true);
    shellTextPrint(&out);
}

/* The attributes declare -p shows for a name, and declare's listings choose by. */
static size_t shellDeclareFlags(const char *name, const ShellArrayVariable *array_var, char *flags) {
    size_t count = 0;
    if (array_var) {
        flags[count++] = shellArrayIsKeyed(array_var) ? 'A' : 'a';
    }
    if (shellVariableHasAttribute(name, SHELL_VAR_ATTR_INTEGER)) {
        flags[count++] = 'i';
    }
    if (shellVariableHasAttribute(name, SHELL_VAR_ATTR_NAMEREF)) {
        flags[count++] = 'n';
    }
    if (shellReadonlyContains(name)) {
        flags[count++] = 'r';
    }
    if (shellVariableIsExported(name)) {
        flags[count++] = 'x';
    }
    if (shellVariableHasAttribute(name, SHELL_VAR_ATTR_CAPITAL)) {
        flags[count++] = 'c';
    }
    if (shellVariableHasAttribute(name, SHELL_VAR_ATTR_LOWER)) {
        flags[count++] = 'l';
    }
    if (shellVariableHasAttribute(name, SHELL_VAR_ATTR_UPPER)) {
        flags[count++] = 'u';
    }
    flags[count] = '\0';
    return count;
}

/* Declared, and given no value since. */
static bool shellVariableHasNoValue(const char *name) {
    const ShellLocalVariable *local = shellLocalScopeFind(name);
    if (!local && shellOwnVariableIs(name, SHELL_OWN_IS_ARRAY)) {
        return !shellArrayRegistryFindConst(name) && strcmp(name, "PIPESTATUS") != 0;
    }
    return local ? local->no_value : shellVariableHasAttribute(name, SHELL_VAR_ATTR_DECLARED) || shellExportIsPending(name);
}

/* declare -p: a line that sets it back. False if it is not there. */
static bool shellDeclarePrintVariable(const char *name) {
    if (gShellNameRefSelfDepth == 0) {
        shellNameRefSelf(true);
        const bool printed = shellDeclarePrintVariable(name);
        shellNameRefSelf(false);
        return printed;
    }
    bool is_set = false;
    char *value = shellLookupParameterValueInternal(name, strlen(name), &is_set);
    const ShellArrayVariable *array_var = shellArrayRegistryFindConst(name);
    const bool no_value = shellVariableHasNoValue(name);
    if (!array_var && !is_set && !no_value) {
        free(value);
        return false;
    }
    char flags[8];
    size_t count = shellDeclareFlags(name, array_var, flags);
    if (!array_var && shellOwnVariableIs(name, SHELL_OWN_IS_ARRAY)) {
        flags[count++] = 'a'; /* FUNCNAME, outside of any function */
        flags[count] = '\0';
    }
    printf("declare -%s %s", count ? flags : "-", name);
    if (array_var && !no_value) {
        fputc('=', stdout);
        shellDeclarePrintArrayValues(array_var);
    } else if (is_set && !array_var) {
        fputc('=', stdout);
        shellDeclarePrintElementText(value);
    }
    fputc('\n', stdout);
    free(value);
    return true;
}

static void shellExportListAdd(char ***names, size_t *count, size_t *capacity, const char *name, size_t len);

/* Bash's byte order. A name it has set by the time a script starts counts if it has a value here, though nothing in the
 * environment holds it. `all` adds the shell's own that `set` doesn't show. */
static char **shellVariableNamesSorted(size_t *out_count, bool all) {
    static const char *const kSetAtTheStart[] = {
        "BASH", "BASH_VERSION", "HOSTNAME", "HOSTTYPE", "IFS", "MACHTYPE", "OPTERR", "OSTYPE", "PS4", "PWD", "TERM", "_"
    };
    char **names = NULL;
    size_t count = 0;
    size_t capacity = 0;
    void *walk = NULL;
    for (char **env = pscalEnvironWalkBegin(&walk); env && *env; ++env) {
        const char *eq = strchr(*env, '=');
        if (eq && strncmp(*env, "EXSH_LAST_STATUS=", 17) != 0) {
            shellExportListAdd(&names, &count, &capacity, *env, (size_t)(eq - *env));
        }
    }
    pscalEnvironWalkEnd(walk);
    SHELL_EXPORT_LOCK();
    const ShellNameSet *pending = &shellExportFlagsCurrent()->pending;
    for (size_t i = 0; i < pending->count; ++i) {
        shellExportListAdd(&names, &count, &capacity, pending->names[i], strlen(pending->names[i]));
    }
    SHELL_EXPORT_UNLOCK();
    for (size_t depth = 0; depth < gShellLocalScopeDepth; ++depth) {
        const ShellLocalScopeFrame *frame = &gShellLocalScopeStack[depth];
        for (size_t i = 0; i < frame->count; ++i) {
            if (frame->variables[i].name) {
                shellExportListAdd(&names, &count, &capacity, frame->variables[i].name,
                                   strlen(frame->variables[i].name));
            }
        }
    }
    for (int own = 0; own < SHELL_OWN_COUNT; ++own) {
        const char *name = kShellOwnVariables[own].name;
        if ((all || (kShellOwnVariables[own].ways & SHELL_OWN_LISTED)) && own != SHELL_OWN_EXSH_VERSINFO &&
            shellOwnVariableFind(name, strlen(name)) == own) {
            shellRefreshSpecialArray(name, strlen(name));
            shellExportListAdd(&names, &count, &capacity, name, strlen(name));
        }
    }
    for (size_t i = 0; i < sizeof(kSetAtTheStart) / sizeof(kSetAtTheStart[0]); ++i) {
        const char *name = kSetAtTheStart[i];
        bool is_set = false;
        free(shellLookupParameterValueInternal(name, strlen(name), &is_set));
        if (is_set) {
            shellExportListAdd(&names, &count, &capacity, name, strlen(name));
        }
    }
    for (size_t i = 0; i < gShellArrayVarCount; ++i) {
        if (gShellArrayVars[i].name) {
            shellExportListAdd(&names, &count, &capacity, gShellArrayVars[i].name, strlen(gShellArrayVars[i].name));
        }
    }
    for (size_t i = 0; i < gShellVariableAttributeCount; ++i) {
        if (gShellVariableAttributes[i].flags & SHELL_VAR_ATTR_DECLARED) {
            const char *name = gShellVariableAttributes[i].name;
            shellExportListAdd(&names, &count, &capacity, name, strlen(name));
        }
    }
    if (count > 1) {
        qsort(names, count, sizeof(char *), shellParamCompareStrings);
    }
    *out_count = count;
    return names;
}

/* declare -p: all of them. With attribute letters, those that have any of them, and with a kind of array only those. */
static void shellDeclarePrintAll(const char *wanted, char kind) {
    size_t count = 0;
    shellNameRefSelf(true);
    char **names = shellVariableNamesSorted(&count, true);
    for (size_t i = 0; i < count; ++i) {
        char flags[8];
        shellDeclareFlags(names[i], shellArrayRegistryFindConst(names[i]), flags);
        if ((!wanted || strpbrk(flags, wanted)) && (!kind || strchr(flags, kind))) {
            shellDeclarePrintVariable(names[i]);
        }
        free(names[i]);
    }
    free(names);
    shellNameRefSelf(false);
}

static void shellDeclarePrintFunctions(unsigned wanted, bool names_only, bool with_attributes);

/* `set` and `declare` alone, one line each that sets it back, then the functions. What has no value stays out. */
static void shellSetPrintAll(void) {
    size_t count = 0;
    shellNameRefSelf(true);
    char **names = shellVariableNamesSorted(&count, false);
    for (size_t i = 0; i < count; ++i) {
        const char *name = names[i];
        bool is_set = false;
        char *value = shellLookupParameterValueInternal(name, strlen(name), &is_set);
        const ShellArrayVariable *array_var = shellArrayRegistryFindConst(name);
        if (array_var) {
            printf("%s=", name);
            shellDeclarePrintArrayValues(array_var);
            fputc('\n', stdout);
        } else if (is_set && value) {
            char *quoted = shellSetQuoteValue(value);
            printf("%s=%s\n", name, quoted ? quoted : "");
            free(quoted);
        }
        free(value);
        free(names[i]);
    }
    free(names);
    shellNameRefSelf(false);
    if (!shellRuntimePosixMode()) {
        shellDeclarePrintFunctions(0, false, false);
    }
    fflush(stdout);
}

static int shellCompareEnvStrings(const void *lhs, const void *rhs) {
    const char *const *a = (const char *const *)lhs;
    const char *const *b = (const char *const *)rhs;
    if (!a || !b) {
        return 0;
    }
    if (!*a) {
        return *b ? -1 : 0;
    }
    if (!*b) {
        return 1;
    }
    return strcmp(*a, *b);
}

enum { SHELL_FUNCTION_TRACED = 1, SHELL_FUNCTION_EXPORTED = 2, SHELL_FUNCTION_READONLY = 4 };

/* NAME () and the body, as a definition. */
static void shellPrintFunction(const char *name, const ShellFunctionLook *look) {
    printf("%s () \n%s\n", name, look->text ? look->text : "{ \n    :\n}");
}

static void shellPrintFunctionAttributes(const char *name, const ShellFunctionLook *look) {
    printf("declare -f%s%s%s %s\n", look->readonly ? "r" : "", look->traced ? "t" : "", look->exported ? "x" : "", name);
}

static unsigned shellFunctionAttributes(const ShellFunctionLook *look) {
    return (look->traced ? SHELL_FUNCTION_TRACED : 0u) | (look->exported ? SHELL_FUNCTION_EXPORTED : 0u) |
           (look->readonly ? SHELL_FUNCTION_READONLY : 0u);
}

/* All those with one of the attributes asked for, or without any wish all of them, by name. */
static void shellDeclarePrintFunctions(unsigned wanted, bool names_only, bool with_attributes) {
    pthread_mutex_lock(&gShellFunctionTableMutex);
    size_t count = 0;
    char **names = (char **)calloc(gShellFunctionCount + 1, sizeof(char *));
    for (size_t i = 0; names && i < gShellFunctionCount; ++i) {
        names[count] = strdup(gShellFunctions[i].name);
        count += names[count] != NULL;
    }
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    if (count > 1) {
        qsort(names, count, sizeof(char *), shellCompareEnvStrings);
    }
    for (size_t i = 0; i < count; ++i) {
        ShellFunctionLook look = shellFunctionLookUp(names[i]);
        const unsigned has = shellFunctionAttributes(&look);
        if (look.known && (!wanted || (has & wanted))) {
            if (!names_only) {
                shellPrintFunction(names[i], &look);
            }
            if (names_only || (has && with_attributes)) {
                shellPrintFunctionAttributes(names[i], &look);
            }
        }
        shellFunctionLookFree(&look);
        free(names[i]);
    }
    free(names);
}

/* declare -f NAME, export -f and readonly -f with attributes to give or to take. Only the last two tell of a name
 * that is no function. */
static int shellFunctionsSetAttributes(VM *vm, const char *builtin_name, unsigned set, unsigned clear, int arg_count,
                                       Value *args, int index) {
    int status = 0;
    for (; index < arg_count; ++index) {
        const char *name = shellWordAt(arg_count, args, index);
        pthread_mutex_lock(&gShellFunctionTableMutex);
        ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
        const bool known = entry != NULL;
        const bool refused = entry && entry->readonly && (clear & SHELL_FUNCTION_READONLY);
        if (entry && !refused) {
            entry->traced = (entry->traced || (set & SHELL_FUNCTION_TRACED)) && !(clear & SHELL_FUNCTION_TRACED);
            entry->exported = (entry->exported || (set & SHELL_FUNCTION_EXPORTED)) && !(clear & SHELL_FUNCTION_EXPORTED);
            entry->readonly = entry->readonly || (set & SHELL_FUNCTION_READONLY);
        }
        pthread_mutex_unlock(&gShellFunctionTableMutex);
        if (known && !refused && ((set | clear) & SHELL_FUNCTION_EXPORTED)) {
            shellFunctionPutInEnvironment(name);
        }
        if (refused) {
            shellReportRecoverableError(vm, true, "%s: %s: readonly function", builtin_name, name);
        } else if (!known && (strcmp(builtin_name, "export") == 0 || strcmp(builtin_name, "readonly") == 0)) {
            shellReportRecoverableError(vm, true, "%s: %s: not a function", builtin_name, name);
        }
        status = known && !refused ? status : 1;
    }
    return status;
}

/* False if it is none of them. The name is the caller's to free either way. */
static bool shellSplitDeclareWord(const char *text, ShellDeclareWord *word) {
    size_t name_len = 0;
    size_t end = 0;
    memset(word, 0, sizeof(*word));
    if (!shellParamParseName(text, strlen(text), &name_len, &word->subscript, &word->subscript_len, &end)) {
        return false;
    }
    word->name = strndup(text, name_len);
    word->append = text[end] == '+';
    end += word->append ? 1 : 0;
    word->value = text[end] == '=' ? text + end + 1 : NULL;
    return word->name && shellIsValidEnvName(word->name) && (word->value || (!word->append && !text[end]));
}

/* What a declaration does with each of its names. */
typedef struct {
    const char *builtin_name;
    bool assigns; /* readonly and export: a plain assignment to what the name means here, and a mark */
    bool local;   /* the function's own */
    bool global;  /* -g: past the locals that hide it */
    char kind;    /* 'a', 'A' or 0 */
    unsigned set_attributes;
    unsigned clear_attributes;
    int exported; /* 1 for -x, -1 for +x */
    bool inherits; /* local -I: it begins as the one outside is */
} ShellDeclaration;

/* A function can't give a read-only local of its own a value, nor make a local that hides a read-only global. A caller's
 * local it may hide. */
static bool shellLocalIsRefused(const char *name, bool has_value) {
    const bool own = shellLocalScopeFrameFind(&gShellLocalScopeStack[gShellLocalScopeDepth - 1], name) != NULL;
    return (own ? has_value : !shellLocalScopeFind(name)) && shellReadonlyContains(name);
}

static bool shellVariableIsSet(const char *name) {
    bool is_set = false;
    free(shellLookupParameterValueInternal(name, strlen(name), &is_set));
    return is_set;
}

/* declare -a, declare -A, or a subscript on a name that is no array yet. A value it has is its element 0 from then on. */
static bool shellMakeArray(const char *name, bool keyed) {
    char *target = shellNameRefVariable(name);
    if (target) {
        const bool made = *target && shellMakeArray(target, keyed);
        free(target);
        return made;
    }
    if (shellArrayRegistryFindConst(name)) {
        return true;
    }
    bool is_set = false;
    char *held = shellLookupParameterValueInternal(name, strlen(name), &is_set);
    char *zero = "0";
    ShellLocalVariable *local = shellLocalScopeFind(name);
    const bool was_exported = !local && shellGlobalIsExported(name);
    const bool ok = shellArrayRegistryStore(name, is_set ? &held : NULL, is_set && keyed ? &zero : NULL, is_set ? 1 : 0,
                                            keyed ? SHELL_ARRAY_KIND_ASSOCIATIVE : SHELL_ARRAY_KIND_INDEXED);
    free(held);
    if (!ok) {
        return false;
    }
    if (local) {
        local->is_array_literal = true;
        local->is_associative = keyed;
    }
    shellArrayKeepText(name, shellArrayRegistryFindConst(name));
    if (local) {
        local->no_value = !is_set;
    } else {
        shellExportKeepArray(name, was_exported);
        if (!is_set) {
            shellVariableSetAttribute(name, SHELL_VAR_ATTR_DECLARED, 0);
        }
    }
    return true;
}

/* The value of a declaration's word goes where it belongs. False if it was refused, which it has said, and with
 * gShellExpansionFailed the rest of the line goes too. */
static bool shellDeclareAssign(VM *vm, const ShellDeclaration *how, const ShellDeclareWord *word, bool list, const char *value) {
    const char *name = word->name;
    const size_t name_len = strlen(name);
    char *key = NULL;
    if (word->subscript) {
        if (list) {
            shellReportRecoverableError(vm, true, "%s[%.*s]: cannot assign list to array member", name,
                                        (int)word->subscript_len, word->subscript);
            shellArithmeticExpansionFail();
            return false;
        }
        if (!shellParamSubscriptKeyChecked(name, name_len, word->subscript, word->subscript_len, &key)) {
            return false;
        }
        if (!key) {
            shellReportRecoverableError(vm, true, "%s[%.*s]: bad array subscript", name, (int)word->subscript_len,
                                        word->subscript);
            return false;
        }
    }
    char *made = NULL;
    if (list) {
        made = shellLiteralWithAttributes(name, value, how->builtin_name);
    } else {
        char *joined = NULL;
        if (word->append) {
            bool is_set = true;
            char *old_value = key ? shellElementValue(name, name_len, key)
                                  : shellLookupParameterValueInternal(name, name_len, &is_set);
            joined = shellAppendedValue(name, old_value && is_set ? old_value : "", value, how->builtin_name);
            free(old_value);
        }
        if (!gShellExpansionFailed) {
            made = shellApplyVariableAttributesFor(name, joined ? joined : value, how->builtin_name);
        }
        if (made) {
            free(joined);
        } else {
            made = joined;
        }
    }
    bool ok = !gShellExpansionFailed;
    if (ok) {
        const char *assigned = made ? made : value;
        errno = 0;
        ok = key                                                           ? shellArrayRegistrySetElement(name, key, assigned)
             : !list && shellHandleSpecialAssignment(name, assigned) ? true
                                                                           : shellAssignVariable(name, assigned, list);
        if (!ok) {
            shellReportRecoverableError(vm, true, "%s: unable to set '%s': %s", how->builtin_name, name,
                                        strerror(errno ? errno : ENOMEM));
        }
    }
    free(made);
    free(key);
    return ok;
}

/* A word that says where a builtin is to put something: NAME or NAME[SUBSCRIPT]. */
static bool shellTargetSplit(VM *vm, const char *builtin_name, const char *target, ShellDeclareWord *word) {
    if (shellSplitDeclareWord(target, word) && !word->value && !(word->subscript && word->subscript_len == 0)) {
        return true;
    }
    free(word->name);
    word->name = NULL;
    shellReportRecoverableError(vm, true, "%s: `%s': not a valid identifier", builtin_name, target);
    return false;
}

static bool shellTargetIsValid(VM *vm, const char *builtin_name, const char *target) {
    ShellDeclareWord word;
    const bool ok = shellTargetSplit(vm, builtin_name, target, &word);
    free(word.name);
    return ok;
}

/* False if it was refused, which has been said. After wrong arithmetic the rest of the line goes, too. */
static bool shellTargetStore(VM *vm, const char *builtin_name, const char *target, const char *value) {
    ShellDeclareWord word;
    bool ok = false;
    if (!shellTargetSplit(vm, builtin_name, target, &word)) {
        return false;
    }
    if (shellReadonlyContains(word.name)) {
        shellReportRecoverableError(vm, true, "%s: readonly variable", word.name);
    } else {
        const ShellDeclaration how = {.builtin_name = builtin_name};
        ok = shellDeclareAssign(vm, &how, &word, false, value);
    }
    free(word.name);
    return ok;
}

static bool shellDeclareName(VM *vm, const ShellDeclaration *how, const ShellDeclareWord *word);

/* declare -n: what it is to stand for has to be a name, and not its own. A local may name the variable that it would hide:
 * then there is no local, and the name means the outer one. */
static bool shellDeclareNameRef(VM *vm, const ShellDeclaration *how, const ShellDeclareWord *word) {
    const char *name = word->name;
    char *held = word->value ? strdup(word->value) : shellIsNameRef(name) ? NULL : shellLookupParameterValue(name, strlen(name));
    bool is_new_local = how->local && !shellLocalScopeFrameFind(&gShellLocalScopeStack[gShellLocalScopeDepth - 1], name);
    if (is_new_local && !word->value) {
        free(held);
        held = NULL;
    }
    bool ok = true;
    if (word->subscript || how->kind || (!is_new_local && shellArrayRegistryFindConst(name) && !shellIsNameRef(name))) {
        ok = !word->value && !word->subscript && how->kind && !shellArrayRegistryFindConst(name);
        if (!ok) {
            shellReportRecoverableError(vm, true, "%s: %s: reference variable cannot be an array", how->builtin_name, name);
        }
    } else if (word->value && !*word->value) {
        shellReportRecoverableError(vm, true, "%s: `': not a valid identifier", how->builtin_name);
        ok = false;
    } else if (held && *held) {
        ShellDeclareWord target;
        if (!shellSplitDeclareWord(held, &target) || target.value) {
            shellReportRecoverableError(vm, true, "%s: `%s': invalid variable name for name reference", how->builtin_name, held);
            ok = false;
        } else if (strcmp(target.name, name) == 0) {
            if (how->local) {
                shellReportRecoverableError(vm, true, "%s: warning: %s: circular name reference", how->builtin_name, name);
                free(target.name);
                free(held);
                return true;
            }
            shellReportRecoverableError(vm, true, "%s: %s: nameref variable self references not allowed", how->builtin_name, name);
            ok = false;
        }
        free(target.name);
    }
    free(held);
    if (!ok) {
        return false;
    }
    atomic_store_explicit(&gShellNameRefsMade, true, memory_order_relaxed);
    ShellDeclaration plain = *how;
    plain.kind = 0;
    shellNameRefSelf(true);
    ok = shellDeclareName(vm, &plain, word);
    shellNameRefSelf(false);
    return ok;
}

/* declare r=5, with r a reference: said of what it stands for. A local of its own is a new variable. */
static bool shellDeclareThroughNameRef(VM *vm, const ShellDeclaration *how, const ShellDeclareWord *word, char *target) {
    ShellDeclareWord there = *word;
    char *subscript = shellNameRefCutSubscript(target);
    there.name = target;
    if (subscript && !word->subscript) {
        there.subscript = subscript;
        there.subscript_len = strlen(subscript);
    }
    ShellDeclaration plain = *how;
    plain.local = how->local && shellLocalScopeFrameFind(&gShellLocalScopeStack[gShellLocalScopeDepth - 1], target) != NULL;
    return *target && shellDeclareName(vm, &plain, &there);
}

/* A local that begins with the value and the marks of the one that it hides: `local -I`, or localvar_inherit. */
static bool shellLocalInherit(ShellLocalScopeFrame *frame, const char *name) {
    static const unsigned kMarks[] = {SHELL_VAR_ATTR_INTEGER, SHELL_VAR_ATTR_LOWER, SHELL_VAR_ATTR_UPPER, SHELL_VAR_ATTR_CAPITAL};
    const ShellArrayVariable *outer = shellArrayRegistryFindConst(name);
    const bool keyed = shellArrayIsKeyed(outer);
    char *text = outer                       ? shellBuildArrayLiteral(outer)
                 : shellVariableIsSet(name) ? shellLookupParameterValue(name, strlen(name))
                                            : NULL;
    unsigned marks = 0;
    for (size_t i = 0; i < sizeof(kMarks) / sizeof(kMarks[0]); ++i) {
        marks |= shellVariableHasAttribute(name, kMarks[i]) ? kMarks[i] : 0u;
    }
    bool ok = shellLocalScopeSetOnCurrentFrame(name, outer || !text ? "" : text, false);
    ShellLocalVariable *local = ok ? shellLocalScopeFrameFind(frame, name) : NULL;
    if (local) {
        local->no_value = text == NULL;
        local->attributes = marks;
    }
    if (local && outer) {
        ok = shellMakeArray(name, keyed) && shellSetTrackedVariable(name, text ? text : "()", true);
    }
    free(text);
    return ok;
}

static bool shellDeclareName(VM *vm, const ShellDeclaration *how, const ShellDeclareWord *word) {
    const char *name = word->name;
    if (gShellNameRefSelfDepth == 0) {
        if (how->set_attributes & SHELL_VAR_ATTR_NAMEREF) {
            return shellDeclareNameRef(vm, how, word);
        }
        const bool fresh = how->local &&
                           !shellLocalScopeFrameFind(&gShellLocalScopeStack[gShellLocalScopeDepth - 1], name);
        const bool itself = fresh || (how->clear_attributes & SHELL_VAR_ATTR_NAMEREF);
        char *target = itself ? NULL : shellNameRefTarget(name);
        if (target) {
            const bool ok = shellDeclareThroughNameRef(vm, how, word, target);
            free(target);
            return ok;
        }
        if (itself && shellIsNameRef(name)) {
            shellNameRefSelf(true);
            const bool ok = shellDeclareName(vm, how, word);
            shellNameRefSelf(false);
            return ok;
        }
    }
    const bool changes = word->value || (how->clear_attributes & SHELL_VAR_ATTR_READONLY);
    if (how->local ? shellLocalIsRefused(name, changes) : changes && shellReadonlyContains(name)) {
        shellReportRecoverableError(vm, true, "%s%s%s: readonly variable", how->assigns ? "" : how->builtin_name,
                                    how->assigns ? "" : ": ", name);
        return false;
    }
    if (word->subscript && word->subscript_len == 0) {
        shellReportRecoverableError(vm, true, "%s[]: bad array subscript", name);
        return false;
    }
    if (how->local && word->value && shellOwnVariableIs(name, SHELL_OWN_NOT_LOCAL)) {
        shellReportRecoverableError(vm, true, "%s: %s: variable may not be assigned value", how->builtin_name, name);
        return false;
    }
    ShellLocalVariable *local = shellLocalScopeFind(name);
    if (how->local) {
        /* One already in this function keeps its value and its marks. */
        ShellLocalScopeFrame *frame = &gShellLocalScopeStack[gShellLocalScopeDepth - 1];
        local = shellLocalScopeFrameFind(frame, name);
        if (!local && (how->inherits || shellShoptOptionEnabled("localvar_inherit"))) {
            local = shellLocalInherit(frame, name) ? shellLocalScopeFrameFind(frame, name) : NULL;
        } else if (!local && shellLocalScopeSetOnCurrentFrame(name, "", false)) {
            local = shellLocalScopeFrameFind(frame, name);
            local->no_value = true;
        }
        if (!local) {
            runtimeError(vm, "%s: out of memory", how->builtin_name);
            return false;
        }
    }
    const ShellArrayVariable *var = shellArrayRegistryFindConst(name);
    const bool keyed = shellArrayIsKeyed(var);
    const char kind = how->assigns && !word->value ? 0 : how->kind;
    if (var && ((kind == 'A' && !keyed) || (kind == 'a' && keyed))) {
        shellReportRecoverableError(vm, true, "%s: %s: cannot convert %s array", how->builtin_name, name,
                                    keyed ? "associative to indexed" : "indexed to associative");
        return false;
    }
    const unsigned attributes = how->set_attributes & ~SHELL_VAR_ATTR_READONLY;
    if (local) {
        local->attributes = (local->attributes & ~how->clear_attributes) | attributes;
    } else {
        shellVariableSetAttribute(name, attributes, how->clear_attributes);
    }
    const bool literal = word->value && *word->value == SHELL_ARRAY_LITERAL_MARK;
    const char *value = literal ? word->value + 1 : word->value;
    /* `declare -a "a=(1 2)"`: a list too, also with quotes around it, if the name is to be an array or is one. */
    const bool list = literal || (value && !word->append && !word->subscript && (kind || var) && *value == '(' &&
                                  value[strlen(value) - 1] == ')');
    bool ok = true;
    if (kind || list || word->subscript) {
        ok = shellMakeArray(name, kind == 'A');
    }
    if (ok && value) {
        ok = shellDeclareAssign(vm, how, word, list, value);
    }
    if (!local && (!value || !ok) && !shellArrayRegistryFindConst(name) && !shellVariableIsSet(name)) {
        shellVariableSetAttribute(name, SHELL_VAR_ATTR_DECLARED, 0);
    }
    if (!ok) {
        return false;
    }
    if (how->exported) {
        shellVariableSetExported(name, how->exported > 0);
    }
    return !(how->set_attributes & SHELL_VAR_ATTR_READONLY) || shellReadonlyAdd(name);
}

/* declare -g in a function: the global comes forward for the length of it, whatever locals hide it. */
static bool shellDeclareGlobally(VM *vm, const ShellDeclaration *how, const ShellDeclareWord *word) {
    ShellLocalVariable *outermost = shellLocalScopeHide(word->name, true);
    if (outermost) {
        shellArrayRegistryRestoreVisibleValue(word->name, NULL, outermost->shadows_array, outermost->shadows_associative);
    }
    const bool ok = shellDeclareName(vm, how, word);
    if (outermost) {
        const ShellArrayVariable *var = shellArrayRegistryFindConst(word->name);
        outermost->shadows_array = var != NULL;
        outermost->shadows_associative = shellArrayIsKeyed(var);
        (void)shellLocalScopeHide(word->name, false);
        shellArrayRegistryRestoreVisibleValue(word->name, NULL, false, false);
    }
    return ok;
}

/* The names of a declaration from `index` on. One that is refused doesn't keep the next from its turn. */
static int shellDeclareWords(VM *vm, const ShellDeclaration *how, int arg_count, Value *args, int index) {
    int status = 0;
    for (; index < arg_count && !gShellExpansionFailed; ++index) {
        const char *text = VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
        text = text ? text : "";
        ShellDeclareWord word;
        bool ok = false;
        if (how->local && strcmp(text, "-") == 0 && strcmp(how->builtin_name, "local") == 0) {
            ShellLocalScopeFrame *frame = &gShellLocalScopeStack[gShellLocalScopeDepth - 1];
            frame->set_options = frame->set_options ? frame->set_options : shellSetOptionsKeep();
            continue;
        }
        if (!shellSplitDeclareWord(text, &word)) {
            const char *mark = strchr(text, SHELL_ARRAY_LITERAL_MARK);
            const size_t before = mark ? (size_t)(mark - text) : strlen(text);
            shellReportRecoverableError(vm, true, "%s: `%.*s%s': not a valid identifier", how->builtin_name, (int)before, text,
                                        mark ? mark + 1 : "");
        } else if (word.subscript && how->assigns) {
            shellReportRecoverableError(vm, true, "%s: `%s[%.*s]': not a valid identifier", how->builtin_name, word.name,
                                        (int)word.subscript_len, word.subscript);
        } else {
            ok = how->global && gShellLocalScopeDepth > 0 ? shellDeclareGlobally(vm, how, &word)
                                                          : shellDeclareName(vm, how, &word);
        }
        free(word.name);
        status = ok ? status : 1;
    }
    return gShellExpansionFailed ? 1 : status;
}

/* `local` alone: what this function has made. */
static void shellLocalPrintAll(void) {
    const ShellLocalScopeFrame *frame = &gShellLocalScopeStack[gShellLocalScopeDepth - 1];
    char **names = (char **)calloc(frame->count ? frame->count : 1, sizeof(char *));
    size_t count = 0;
    for (size_t i = 0; names && i < frame->count; ++i) {
        if (frame->variables[i].name) {
            names[count++] = frame->variables[i].name;
        }
    }
    if (count > 1) {
        qsort(names, count, sizeof(char *), shellParamCompareStrings);
    }
    for (size_t i = 0; i < count; ++i) {
        shellDeclarePrintVariable(names[i]);
    }
    free(names);
}

/* `declare -f NAME...` and `declare -F NAME...`, or `-p` with either. */
static int shellDeclarePrintFunctionNames(bool names_only, bool attributes, int arg_count, Value *args, int index) {
    int status = 0;
    for (; index < arg_count; ++index) {
        const char *name = shellWordAt(arg_count, args, index);
        ShellFunctionLook look = shellFunctionLookUp(name);
        if (!look.known) {
            status = 1;
            continue;
        }
        if (!names_only) {
            shellPrintFunction(name, &look);
        }
        if (attributes && (names_only || shellFunctionAttributes(&look))) {
            shellPrintFunctionAttributes(name, &look);
        } else if (names_only) {
            if (shellShoptOptionEnabled("extdebug")) {
                printf("%s %d %s\n", name, look.line, look.source ? look.source : "");
            } else {
                printf("%s\n", name);
            }
        }
        shellFunctionLookFree(&look);
    }
    return status;
}

/* `declare -p NAME...`, or all of them. */
static int shellDeclarePrintNames(VM *vm, const char *builtin_name, const char *wanted, int arg_count, Value *args, int index) {
    int status = 0;
    if (index >= arg_count) {
        shellDeclarePrintAll(*wanted ? wanted : NULL, 0);
    }
    for (; index < arg_count; ++index) {
        const char *name = VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
        if (!name) {
            continue;
        }
        if (!shellDeclarePrintVariable(name)) {
            shellReportRecoverableError(vm, true, "%s: %s: not found", builtin_name, name);
            status = 1;
        }
    }
    return status;
}

/* declare, typeset and local. */
static int shellDeclareBuiltin(VM *vm, const char *builtin_name, int arg_count, Value *args) {
    ShellDeclaration how;
    memset(&how, 0, sizeof(how));
    how.builtin_name = builtin_name;
    const bool is_local = strcmp(builtin_name, "local") == 0;
    bool print_mode = false;
    bool functions_mode = false;
    bool names_only = false;
    int trace_attribute = 0;
    int index = 0;
    for (; index < arg_count; ++index) {
        const char *token = VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
        if (!token || (token[0] != '-' && token[0] != '+') || !token[1]) {
            break;
        }
        if (strcmp(token, "--") == 0) {
            index++;
            break;
        }
        const bool on = token[0] == '-';
        for (const char *opt = token + 1; *opt; ++opt) {
            const unsigned attribute = *opt == 'i'   ? SHELL_VAR_ATTR_INTEGER
                                       : *opt == 'l' ? SHELL_VAR_ATTR_LOWER
                                       : *opt == 'u' ? SHELL_VAR_ATTR_UPPER
                                       : *opt == 'r' ? SHELL_VAR_ATTR_READONLY
                                       : *opt == 'n' ? SHELL_VAR_ATTR_NAMEREF
                                       : *opt == 'c' ? SHELL_VAR_ATTR_CAPITAL
                                                     : 0u;
            if (attribute && on) {
                how.set_attributes |= attribute;
                /* -l takes -u away, and -lu gives neither. */
                const unsigned cases = SHELL_VAR_ATTR_UPPER | SHELL_VAR_ATTR_LOWER | SHELL_VAR_ATTR_CAPITAL;
                how.clear_attributes |= (attribute & cases) ? cases & ~attribute : 0u;
            } else if (attribute) {
                how.clear_attributes |= attribute;
            } else if (*opt == 'a' || (*opt == 'A' && shellAssociativeArraysSupported())) {
                how.kind = on ? *opt : 0;
            } else if (*opt == 'I') {
                how.inherits = on;
            } else if (*opt == 'g') {
                how.global = on;
            } else if (*opt == 'x') {
                how.exported = on ? 1 : -1;
            } else if (*opt == 'p' && on) {
                print_mode = true;
            } else if (*opt == 'f') {
                /* `+f` is taken and means nothing, and `+ft` leaves a function traced. */
                functions_mode = functions_mode || on;
                if (!on) {
                    break;
                }
            } else if (*opt == 'F' && on) {
                functions_mode = true;
                names_only = true;
            } else if (*opt == 't') {
                /* On a function: it sees the caller's RETURN trap. */
                trace_attribute = on ? 1 : -1;
            } else {
                shellReportRecoverableError(vm, true, "%s: %c%c: invalid option", builtin_name, token[0], *opt);
                shellUsage(vm, builtin_name);
                return 2;
            }
        }
    }
    how.set_attributes &= ~how.clear_attributes;

    if (index >= arg_count && is_local) {
        shellLocalPrintAll();
        return 0;
    }
    /* No names: `declare` is `set`, and an attribute asks for those that have it. */
    char wanted[8] = "";
    if (index >= arg_count && !functions_mode && !how.global) {
        size_t count = 0;
        if (how.kind) {
            wanted[count++] = how.kind;
        }
        const unsigned masks[] = {SHELL_VAR_ATTR_INTEGER, SHELL_VAR_ATTR_LOWER, SHELL_VAR_ATTR_READONLY, SHELL_VAR_ATTR_UPPER,
                                  SHELL_VAR_ATTR_NAMEREF, SHELL_VAR_ATTR_CAPITAL};
        for (size_t i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i) {
            if (how.set_attributes & masks[i]) {
                wanted[count++] = "ilrunc"[i];
            }
        }
        if (how.exported > 0) {
            wanted[count++] = 'x';
        }
        wanted[count] = '\0';
        if (count > 0) {
            print_mode = true;
        } else if (!print_mode && how.exported == 0 && !how.clear_attributes) {
            shellSetPrintAll();
            return 0;
        }
    }
    if (functions_mode) {
        const unsigned set = (trace_attribute > 0 ? SHELL_FUNCTION_TRACED : 0u) |
                             (how.exported > 0 ? SHELL_FUNCTION_EXPORTED : 0u) |
                             ((how.set_attributes & SHELL_VAR_ATTR_READONLY) ? SHELL_FUNCTION_READONLY : 0u);
        const unsigned clear = (trace_attribute < 0 ? SHELL_FUNCTION_TRACED : 0u) |
                               (how.exported < 0 ? SHELL_FUNCTION_EXPORTED : 0u) |
                               ((how.clear_attributes & SHELL_VAR_ATTR_READONLY) ? SHELL_FUNCTION_READONLY : 0u);
        if (index >= arg_count) {
            shellDeclarePrintFunctions(set, names_only, true);
            return 0;
        }
        if (print_mode || !(set | clear)) {
            return shellDeclarePrintFunctionNames(names_only, print_mode, arg_count, args, index);
        }
        return shellFunctionsSetAttributes(vm, builtin_name, set, clear, arg_count, args, index);
    }
    if (print_mode) {
        return shellDeclarePrintNames(vm, builtin_name, wanted, arg_count, args, index);
    }
    how.local = shellLocalScopeDepth() > 0 && !how.global;
    return shellDeclareWords(vm, &how, arg_count, args, index);
}

Value vmBuiltinShellDeclare(VM *vm, int arg_count, Value *args) {
    const char *called = shellRuntimeCurrentCommandName();
    const int status = shellDeclareBuiltin(vm, called && strcmp(called, "typeset") == 0 ? "typeset" : "declare", arg_count, args);
    fflush(stdout);
    gShellRuntime.local_scope_active = false;
    shellUpdateStatus(status);
    return makeVoid();
}

Value vmBuiltinShellReadonly(VM *vm, int arg_count, Value *args) {
    ShellDeclaration how;
    memset(&how, 0, sizeof(how));
    how.builtin_name = "readonly";
    how.assigns = true;
    how.set_attributes = SHELL_VAR_ATTR_READONLY;
    ShellOptions options = {.vm = vm, .name = "readonly", .letters = "aAfp", .arg_count = arg_count, .args = args};
    int letter;
    bool functions = false;
    while ((letter = shellOptionsNext(&options)) > 0) {
        functions = functions || letter == 'f';
        how.kind = letter == 'p' || letter == 'f' ? how.kind : (char)letter;
    }
    if (letter < 0) {
        return makeVoid();
    }
    int status = 0;
    if (functions && options.index >= arg_count) {
        shellDeclarePrintFunctions(SHELL_FUNCTION_READONLY, false, true);
        fflush(stdout);
    } else if (functions) {
        status = shellFunctionsSetAttributes(vm, "readonly", SHELL_FUNCTION_READONLY, 0u, arg_count, args, options.index);
    } else if (options.index >= arg_count) {
        shellDeclarePrintAll("r", how.kind);
    } else {
        status = shellDeclareWords(vm, &how, arg_count, args, options.index);
    }
    shellUpdateStatus(status);
    return makeVoid();
}

static void shellCommandFreeResults(ShellCommandResult *results, size_t count) {
    if (!results) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(results[i].detail);
        results[i].detail = NULL;
    }
    free(results);
}

static bool shellCommandAppendResult(ShellCommandResult **results,
                                     size_t *count,
                                     ShellCommandResultKind kind,
                                     const char *detail) {
    if (!results || !count) {
        return false;
    }
    char *copy = NULL;
    if (detail && *detail) {
        copy = strdup(detail);
        if (!copy) {
            return false;
        }
    } else if (detail) {
        copy = strdup("");
        if (!copy) {
            return false;
        }
    }
    ShellCommandResult *resized =
        (ShellCommandResult *)realloc(*results, (*count + 1) * sizeof(ShellCommandResult));
    if (!resized) {
        free(copy);
        return false;
    }
    *results = resized;
    ShellCommandResult *entry = &resized[*count];
    entry->kind = kind;
    entry->detail = copy;
    (*count)++;
    return true;
}

static bool shellCommandExecutableExists(const char *path) {
    if (!path || !*path) {
        return false;
    }
    bool runnable = false;
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        return false;
    }
    runnable = (access(path, X_OK) == 0);
#if defined(PSCAL_TARGET_IOS)
    if (!runnable && (st.st_mode & 0111) != 0) {
        runnable = true;
    }
    if (!runnable && access(path, R_OK) == 0) {
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            char header[2];
            ssize_t n = read(fd, header, sizeof(header));
            close(fd);
            if (n == 2 && header[0] == '#' && header[1] == '!') {
                runnable = true;
            }
        }
    }
#endif
    return runnable;
}

static bool shellCommandResolveExecutablePath(const char *path, char *resolved, size_t resolved_size) {
    if (!resolved || resolved_size == 0 || !path || !*path) {
        return false;
    }
    if (shellCommandExecutableExists(path)) {
#if defined(PSCAL_TARGET_IOS)
        if (pathTruncateStrip(path, resolved, resolved_size)) {
            return true;
        }
#endif
        int copied = snprintf(resolved, resolved_size, "%s", path);
        return copied >= 0 && (size_t)copied < resolved_size;
    }

#if defined(PSCAL_TARGET_IOS)
    /* When PATH contains host-side container paths, also probe their
     * app-root-visible equivalent ("/..."). */
    char stripped[PATH_MAX];
    if (pathTruncateStrip(path, stripped, sizeof(stripped)) &&
        strcmp(stripped, path) != 0 &&
        shellCommandExecutableExists(stripped)) {
        int copied = snprintf(resolved, resolved_size, "%s", stripped);
        return copied >= 0 && (size_t)copied < resolved_size;
    }
#endif
    return false;
}

static bool shellCommandResultHasFilePath(const ShellCommandResult *results,
                                          size_t count,
                                          const char *path) {
    if (!results || !path) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (results[i].kind != SHELL_COMMAND_RESULT_FILE || !results[i].detail) {
            continue;
        }
        if (strcmp(results[i].detail, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool shellCommandEnumerateExecutables(const char *name,
                                             const char *path_env,
                                             bool find_all,
                                             ShellCommandResult **results,
                                             size_t *count) {
    if (!name || !*name) {
        return true;
    }
    if (strchr(name, '/')) {
        char resolved[PATH_MAX];
        if (shellCommandResolveExecutablePath(name, resolved, sizeof(resolved))) {
            if (!shellCommandAppendResult(results, count, SHELL_COMMAND_RESULT_FILE, resolved)) {
                return false;
            }
        }
        return true;
    }

    char *path_value = NULL;
    const char *env_value = path_env;
    if (!env_value) {
        path_value = shellLookupParameterValue("PATH", strlen("PATH"));
        if (path_value && *path_value) {
            env_value = path_value;
        } else {
            env_value = shellSafeGetenv("PATH");
        }
    }
    if (!env_value) {
        env_value = "";
    }
    char *copy = strdup(env_value);
    if (!copy) {
        free(path_value);
        return false;
    }

    bool ok = true;
    char *cursor = copy;
    while (true) {
        char *segment = cursor;
        char *sep = cursor ? strchr(cursor, ':') : NULL;
        if (sep) {
            *sep = '\0';
        }
        const char *dir = (segment && *segment) ? segment : ".";
        size_t dir_len = strlen(dir);
        size_t name_len = strlen(name);
        bool need_sep = dir_len > 0 && dir[dir_len - 1] != '/';
        size_t total_len = dir_len + (need_sep ? 1 : 0) + name_len;
        char *candidate = (char *)malloc(total_len + 1);
        if (!candidate) {
            ok = false;
            break;
        }
        size_t pos = 0;
        if (dir_len > 0) {
            memcpy(candidate + pos, dir, dir_len);
            pos += dir_len;
        }
        if (need_sep) {
            candidate[pos++] = '/';
        }
        memcpy(candidate + pos, name, name_len);
        pos += name_len;
        candidate[pos] = '\0';

        char resolved[PATH_MAX];
        if (shellCommandResolveExecutablePath(candidate, resolved, sizeof(resolved))) {
            if (!shellCommandResultHasFilePath(*results, *count, resolved) &&
                !shellCommandAppendResult(results, count, SHELL_COMMAND_RESULT_FILE, resolved)) {
                ok = false;
                free(candidate);
                break;
            }
            if (!find_all) {
                free(candidate);
                break;
            }
        }
        free(candidate);
        if (!sep) {
            break;
        }
        cursor = sep + 1;
        if (!cursor) {
            break;
        }
    }

#if defined(PSCAL_TARGET_IOS)
    /* Keep fallback probing in app-root namespace, not device-root paths. */
    if (find_all || *count == 0) {
        const char *fallback_dirs[] = { "/bin", "/Documents/bin" };
        for (size_t i = 0; i < sizeof(fallback_dirs) / sizeof(fallback_dirs[0]); ++i) {
            char candidate[PATH_MAX];
            int n = snprintf(candidate, sizeof(candidate), "%s/%s", fallback_dirs[i], name);
            char resolved[PATH_MAX];
            if (n > 0 && n < (int)sizeof(candidate) &&
                shellCommandResolveExecutablePath(candidate, resolved, sizeof(resolved))) {
                if (!shellCommandResultHasFilePath(*results, *count, resolved) &&
                    !shellCommandAppendResult(results, count, SHELL_COMMAND_RESULT_FILE, resolved)) {
                    free(copy);
                    free(path_value);
                    return false;
                }
            }
        }
    }
#endif

    free(copy);
    free(path_value);
    return ok;
}

static bool shellCommandCollectInfo(const char *name,
                                    bool collect_all_paths,
                                    bool use_default_path,
                                    ShellCommandResult **out_results,
                                    size_t *out_count) {
    if (out_results) {
        *out_results = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (!name || !*name) {
        return true;
    }

    ShellCommandResult *results = NULL;
    size_t count = 0;

    /* These callers ask what would run, so an alias counts only while aliases expand. */
    ShellAlias *alias = shellShoptOptionEnabled("expand_aliases") ? shellFindAlias(name) : NULL;
    if (alias) {
        const char *value = alias->value ? alias->value : "";
        if (!shellCommandAppendResult(&results, &count, SHELL_COMMAND_RESULT_ALIAS, value)) {
            goto error;
        }
    }

    static const char *const kKeywords[] = {"if", "then", "elif", "else", "fi", "for", "while", "until", "do", "done",
                                            "case", "esac", "in", "function", "time", "select", "{", "}", "!", "[[", "]]"};
    for (size_t k = 0; k < sizeof(kKeywords) / sizeof(kKeywords[0]); ++k) {
        if (strcmp(name, kKeywords[k]) == 0) {
            if (!shellCommandAppendResult(&results, &count, SHELL_COMMAND_RESULT_KEYWORD, NULL)) {
                goto error;
            }
            break;
        }
    }

    if (shellFunctionIsDefined(name)) {
        if (!shellCommandAppendResult(&results, &count, SHELL_COMMAND_RESULT_FUNCTION, NULL)) {
            goto error;
        }
    }

    bool is_runtime_builtin = shellIsRuntimeBuiltin(name);
    const char *canonical = NULL;
    bool canonical_override = false;
    if (name && *name) {
        canonical = shellBuiltinCanonicalName(name);
        if (canonical && *canonical && strcmp(canonical, name) != 0 &&
            shellIsRuntimeBuiltin(canonical)) {
            canonical_override = true;
        }
    }
#if defined(PSCAL_TARGET_IOS)
    /* Every tool is in the applet table. Some are in the VM's builtins too, and those are no
     * builtins of the shell; a name of the shell's own (echo, pwd, test) is, as under bash. */
    const SmallclueApplet *applet = smallclueFindApplet(name);
    if (applet && !canonical_override && (!is_runtime_builtin || smallclueIsRegisteredBuiltinName(name))) {
        if (!shellCommandAppendResult(&results, &count, SHELL_COMMAND_RESULT_APPLET, applet->name)) {
            goto error;
        }
        is_runtime_builtin = false;
    }
#endif

    if (is_runtime_builtin) {
        const char *builtin_name = canonical ? canonical : name;
        if (!shellCommandAppendResult(&results, &count, SHELL_COMMAND_RESULT_BUILTIN, builtin_name)) {
            goto error;
        }
    }

    const char *path_env = use_default_path ? kShellCommandDefaultPath : NULL;
    if (!shellCommandEnumerateExecutables(name,
                                          path_env,
                                          collect_all_paths,
                                          &results,
                                          &count)) {
        goto error;
    }

    if (out_results) {
        *out_results = results;
    } else {
        shellCommandFreeResults(results, count);
    }
    if (out_count) {
        *out_count = count;
    }
    return true;

error:
    shellCommandFreeResults(results, count);
    if (out_results) {
        *out_results = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    return false;
}

/* What `type -t` prints, for scripts to compare: one of bash's five words. */
static const char *shellCommandResultKindLabel(ShellCommandResultKind kind) {
    switch (kind) {
        case SHELL_COMMAND_RESULT_ALIAS:
            return "alias";
        case SHELL_COMMAND_RESULT_KEYWORD:
            return "keyword";
        case SHELL_COMMAND_RESULT_FUNCTION:
            return "function";
        case SHELL_COMMAND_RESULT_BUILTIN:
            return "builtin";
        case SHELL_COMMAND_RESULT_APPLET: // one of the app's own tools, where bash finds /bin/ls
        case SHELL_COMMAND_RESULT_FILE:
            return "file";
    }
    return "file";
}

static void shellCommandPrintVerbose(const char *name, const ShellCommandResult *result) {
    if (!name || !result) {
        return;
    }
    switch (result->kind) {
        case SHELL_COMMAND_RESULT_ALIAS:
            printf("%s is aliased to `%s'\n", name, result->detail ? result->detail : "");
            break;
        case SHELL_COMMAND_RESULT_KEYWORD:
            printf("%s is a shell keyword\n", name);
            break;
        case SHELL_COMMAND_RESULT_FUNCTION:
            printf("%s is a function\n", name);
            ShellFunctionLook look = shellFunctionLookUp(name);
            shellPrintFunction(name, &look);
            shellFunctionLookFree(&look);
            break;
        case SHELL_COMMAND_RESULT_BUILTIN:
            printf("%s is a shell builtin\n", name);
            break;
        case SHELL_COMMAND_RESULT_APPLET:
            printf("%s is a smallclue applet\n", name);
            break;
        case SHELL_COMMAND_RESULT_FILE:
            printf("%s is %s\n", name, result->detail ? result->detail : "");
            break;
    }
}

/* In a form that can be read back. Only `alias` itself puts `--` before a name starting with -. */
static void shellPrintAliasDefinition(const char *name, const char *value, bool guard_dash) {
    printf("alias %s%s='", guard_dash && name[0] == '-' ? "-- " : "", name);
    const char *rest = value ? value : "";
    const char *quote;
    while ((quote = strchr(rest, '\'')) != NULL) {
        printf("%.*s'\\''", (int)(quote - rest), rest);
        rest = quote + 1;
    }
    printf("%s'\n", rest);
}

static void shellCommandPrintShort(const char *name, const ShellCommandResult *result) {
    if (!name || !result) {
        return;
    }
    if (result->kind == SHELL_COMMAND_RESULT_FILE) {
        printf("%s\n", result->detail ? result->detail : "");
    } else if (result->kind == SHELL_COMMAND_RESULT_ALIAS) {
        shellPrintAliasDefinition(name, result->detail, false);
    } else {
        printf("%s\n", name);
    }
}

static ShellHashEntry *shellHashFindEntry(const char *name) {
    if (!name || !*name || !gShellRuntime.hash_entries) {
        return NULL;
    }
    for (size_t i = 0; i < gShellRuntime.hash_count; ++i) {
        ShellHashEntry *entry = &gShellRuntime.hash_entries[i];
        if (entry->name && strcmp(entry->name, name) == 0) {
            return entry;
        }
    }
    return NULL;
}

static bool shellHashEnsureCapacity(size_t min_capacity) {
    if (gShellRuntime.hash_capacity >= min_capacity) {
        return true;
    }
    size_t new_capacity = gShellRuntime.hash_capacity ? gShellRuntime.hash_capacity * 2 : 4;
    while (new_capacity < min_capacity) {
        size_t doubled = new_capacity * 2;
        if (doubled <= new_capacity) {
            new_capacity = min_capacity;
            break;
        }
        new_capacity = doubled;
    }
    ShellHashEntry *resized =
        (ShellHashEntry *)realloc(gShellRuntime.hash_entries, new_capacity * sizeof(ShellHashEntry));
    if (!resized) {
        return false;
    }
    for (size_t i = gShellRuntime.hash_capacity; i < new_capacity; ++i) {
        resized[i].name = NULL;
        resized[i].path = NULL;
        resized[i].hits = 0;
    }
    gShellRuntime.hash_entries = resized;
    gShellRuntime.hash_capacity = new_capacity;
    return true;
}

static void shellHashClear(void) {
    if (!gShellRuntime.hash_entries) {
        gShellRuntime.hash_count = 0;
        return;
    }
    for (size_t i = 0; i < gShellRuntime.hash_count; ++i) {
        ShellHashEntry *entry = &gShellRuntime.hash_entries[i];
        free(entry->name);
        free(entry->path);
        entry->name = NULL;
        entry->path = NULL;
        entry->hits = 0;
    }
    gShellRuntime.hash_count = 0;
}

static bool shellHashResolveExecutable(const char *name, char **out_path) {
    if (out_path) {
        *out_path = NULL;
    }
    if (!name || !*name || strchr(name, '/')) {
        return false;
    }
    ShellCommandResult *results = NULL;
    size_t count = 0;
    if (!shellCommandCollectInfo(name, false, false, &results, &count)) {
        return false;
    }
    bool success = false;
    char *path_copy = NULL;
    for (size_t i = 0; i < count; ++i) {
        ShellCommandResult *res = &results[i];
        if (res->kind == SHELL_COMMAND_RESULT_FILE && res->detail && *res->detail) {
            path_copy = strdup(res->detail);
            if (path_copy) {
                success = true;
            }
            break;
        }
    }
    shellCommandFreeResults(results, count);
    if (!success) {
        free(path_copy);
        return false;
    }
    if (out_path) {
        *out_path = path_copy;
    } else {
        free(path_copy);
    }
    return true;
}

static bool shellHashAddName(const char *name) {
    if (!name || !*name) {
        return false;
    }
    if (strchr(name, '/')) {
        return true;
    }
    ShellCommandResult *results = NULL;
    size_t count = 0;
    if (!shellCommandCollectInfo(name, false, false, &results, &count)) {
        return false;
    }
    bool hashed = false;
    bool success = true;
    for (size_t i = 0; i < count; ++i) {
        ShellCommandResult *res = &results[i];
        if (res->kind == SHELL_COMMAND_RESULT_FUNCTION || res->kind == SHELL_COMMAND_RESULT_BUILTIN ||
            res->kind == SHELL_COMMAND_RESULT_APPLET) {
            hashed = true;   /* It runs, and from no file, so there is no path to remember. */
            break;
        }
        if (res->kind == SHELL_COMMAND_RESULT_FILE && res->detail && *res->detail) {
            ShellHashEntry *entry = shellHashFindEntry(name);
            bool new_entry = (entry == NULL);
            char *path_copy = strdup(res->detail);
            if (!path_copy) {
                success = false;
                break;
            }
            if (new_entry) {
                if (!shellHashEnsureCapacity(gShellRuntime.hash_count + 1)) {
                    free(path_copy);
                    success = false;
                    break;
                }
                entry = &gShellRuntime.hash_entries[gShellRuntime.hash_count];
                char *name_copy = strdup(name);
                if (!name_copy) {
                    free(path_copy);
                    success = false;
                    break;
                }
                entry->name = name_copy;
                entry->path = path_copy;
                entry->hits = 0;
                gShellRuntime.hash_count++;
            } else {
                free(entry->path);
                entry->path = path_copy;
                entry->hits = 0;
            }
            entry->given = false; // PATH's own again, also after a hash -p
            hashed = true;
            break;
        }
    }
    shellCommandFreeResults(results, count);
    if (!success) {
        return false;
    }
    if (hashed) {
        return true;
    }
    return false;
}

static bool shellHashSetPath(const char *name, const char *path) {
    ShellHashEntry *entry = shellHashFindEntry(name);
    if (!entry) {
        if (!shellHashEnsureCapacity(gShellRuntime.hash_count + 1)) {
            return false;
        }
        entry = &gShellRuntime.hash_entries[gShellRuntime.hash_count++];
        memset(entry, 0, sizeof(*entry));
        entry->name = strdup(name);
    }
    free(entry->path);
    entry->path = strdup(path);
    entry->hits = 0;
    entry->given = true;
    return entry->name && entry->path;
}

static bool shellHashForget(const char *name) {
    ShellHashEntry *entry = shellHashFindEntry(name);
    if (!entry) {
        return false;
    }
    free(entry->name);
    free(entry->path);
    ShellHashEntry *last = &gShellRuntime.hash_entries[--gShellRuntime.hash_count];
    memmove(entry, entry + 1, (size_t)(last - entry) * sizeof(*entry));
    memset(last, 0, sizeof(*last));
    return true;
}

static void shellHashPrintTable(void) {
    if (gShellRuntime.hash_count == 0) {
        printf("hash: hash table empty\n");
        return;
    }
    printf("hits\tcommand\n");
    for (size_t i = 0; i < gShellRuntime.hash_count; ++i) {
        ShellHashEntry *entry = &gShellRuntime.hash_entries[i];
        const char *path = entry->path ? entry->path : "";
        printf("%4lu\t%s\n", entry->hits, path);
    }
}

static void shellHashRecordExecution(const char *name) {
    if (!name || !*name) {
        return;
    }
    if (strchr(name, '/')) {
        return;
    }
    ShellHashEntry *entry = shellHashFindEntry(name);
    if (entry) {
        if (entry->path && access(entry->path, X_OK) == 0) {
            if (entry->hits < ULONG_MAX) {
                entry->hits += 1;
            }
            return;
        }
        char *resolved = NULL;
        if (!shellHashResolveExecutable(name, &resolved)) {
            return;
        }
        free(entry->path);
        entry->path = resolved;
        entry->hits = 1;
        return;
    }
    char *resolved = NULL;
    if (!shellHashResolveExecutable(name, &resolved)) {
        return;
    }
    if (!shellHashEnsureCapacity(gShellRuntime.hash_count + 1)) {
        free(resolved);
        return;
    }
    ShellHashEntry *slot = &gShellRuntime.hash_entries[gShellRuntime.hash_count];
    char *name_copy = strdup(name);
    if (!name_copy) {
        free(resolved);
        return;
    }
    slot->name = name_copy;
    slot->path = resolved;
    slot->hits = 1;
    slot->given = false;
    gShellRuntime.hash_count++;
}

Value vmBuiltinShellExport(VM *vm, int arg_count, Value *args) {
    ShellDeclaration how;
    memset(&how, 0, sizeof(how));
    how.builtin_name = "export";
    how.assigns = true;
    how.exported = 1;
    bool functions_only = false;
    bool print_env = false;
    ShellOptions options = {.vm = vm, .name = "export", .letters = "fnp", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        print_env = print_env || letter == 'p';
        functions_only = functions_only || letter == 'f';
        how.exported = letter == 'n' ? -1 : how.exported;
    }
    if (letter < 0) {
        return makeVoid();
    }
    int status = 0;
    if (functions_only && options.index >= arg_count) {
        shellDeclarePrintFunctions(SHELL_FUNCTION_EXPORTED, false, true);
        fflush(stdout);
    } else if (functions_only) {
        status = shellFunctionsSetAttributes(vm, "export", how.exported > 0 ? SHELL_FUNCTION_EXPORTED : 0u,
                                             how.exported > 0 ? 0u : SHELL_FUNCTION_EXPORTED, arg_count, args, options.index);
    } else {
        if (print_env || arg_count == 0) {
            shellExportPrintEnvironment();
        }
        status = shellDeclareWords(vm, &how, arg_count, args, options.index);
    }
    shellUpdateStatus(status);
    return makeVoid();
}

static bool shellUmaskReadOctal(VM *vm, const char *text, mode_t *allowed) {
    char *end = NULL;
    errno = 0;
    const long mask = strtol(text, &end, 8);
    if (errno != 0 || *end || mask > 07777) {
        shellReportRecoverableError(vm, true, "umask: %s: octal number out of range", text);
        return false;
    }
    *allowed = (mode_t)(~mask & 0777);
    return true;
}

/* u=rwx,g+w,-x: what is allowed, which the mask is the rest of. */
static bool shellUmaskReadSymbolic(VM *vm, const char *text, mode_t *allowed) {
    const char *cursor = text;
    while (true) {
        mode_t who = 0;
        for (; *cursor && strchr("ugoa", *cursor); ++cursor) {
            who |= *cursor == 'u' ? 0700 : *cursor == 'g' ? 0070 : *cursor == 'o' ? 0007 : 0777;
        }
        who = who ? who : 0777;
        const char *how = cursor;
        if (!*how || !strchr("+-=", *how)) {
            shellReportRecoverableError(vm, true, "umask: `%.1s': invalid symbolic mode operator", how);
            return false;
        }
        mode_t bits = 0;
        for (cursor++; *cursor && strchr("rwx", *cursor); ++cursor) {
            bits |= who & (*cursor == 'r' ? 0444 : *cursor == 'w' ? 0222 : 0111);
        }
        *allowed = *how == '+' ? *allowed | bits : *how == '-' ? *allowed & ~bits : (*allowed & ~who) | bits;
        if (!*cursor) {
            return true;
        }
        if (*cursor++ != ',') {
            shellReportRecoverableError(vm, true, "umask: `%c': invalid symbolic mode character", cursor[-1]);
            return false;
        }
    }
}

static void shellUmaskFormatSymbolic(mode_t mask, char *buffer, size_t buffer_size) {
    if (!buffer || buffer_size == 0) {
        return;
    }
    const struct {
        mode_t read_bit;
        mode_t write_bit;
        mode_t exec_bit;
        char prefix;
    } classes[] = {
        {S_IRUSR, S_IWUSR, S_IXUSR, 'u'},
        {S_IRGRP, S_IWGRP, S_IXGRP, 'g'},
        {S_IROTH, S_IWOTH, S_IXOTH, 'o'},
    };

    size_t offset = 0;
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        if (offset + 6 >= buffer_size) {
            break;
        }
        buffer[offset++] = classes[i].prefix;
        buffer[offset++] = '=';
        if (!(mask & classes[i].read_bit)) {
            buffer[offset++] = 'r';
        }
        if (!(mask & classes[i].write_bit)) {
            buffer[offset++] = 'w';
        }
        if (!(mask & classes[i].exec_bit)) {
            buffer[offset++] = 'x';
        }
        if (i + 1 < sizeof(classes) / sizeof(classes[0])) {
            buffer[offset++] = ',';
        }
    }

    if (offset >= buffer_size) {
        offset = buffer_size - 1;
    }
    buffer[offset] = '\0';
}

/* Bash's list, in its order, of what this system has. Sizes count in 1024 bytes, and -p (read only)
 * in 512. */
typedef struct {
    char option;
    const char *label;
    const char *unit;
    int resource; /* -1: not one the system keeps */
    rlim_t factor;
} ShellUlimitEntry;

static const ShellUlimitEntry kShellUlimits[] = {
    {'c', "core file size", "blocks", RLIMIT_CORE, 1024},
    {'d', "data seg size", "kbytes", RLIMIT_DATA, 1024},
#ifdef RLIMIT_NICE
    {'e', "scheduling priority", NULL, RLIMIT_NICE, 1},
#endif
    {'f', "file size", "blocks", RLIMIT_FSIZE, 1024},
#ifdef RLIMIT_SIGPENDING
    {'i', "pending signals", NULL, RLIMIT_SIGPENDING, 1},
#endif
    {'l', "max locked memory", "kbytes", RLIMIT_MEMLOCK, 1024},
    {'m', "max memory size", "kbytes", RLIMIT_RSS, 1024},
    {'n', "open files", NULL, RLIMIT_NOFILE, 1},
    {'p', "pipe size", "512 bytes", -1, 512},
#ifdef RLIMIT_MSGQUEUE
    {'q', "POSIX message queues", "bytes", RLIMIT_MSGQUEUE, 1},
#endif
#ifdef RLIMIT_RTPRIO
    {'r', "real-time priority", NULL, RLIMIT_RTPRIO, 1},
#endif
#ifdef RLIMIT_RTTIME
    {'R', "real-time non-blocking time", "microseconds", RLIMIT_RTTIME, 1},
#endif
    {'s', "stack size", "kbytes", RLIMIT_STACK, 1024},
    {'t', "cpu time", "seconds", RLIMIT_CPU, 1},
    {'u', "max user processes", NULL, RLIMIT_NPROC, 1},
    {'v', "virtual memory", "kbytes", RLIMIT_AS, 1024},
#ifdef RLIMIT_LOCKS
    {'x', "file locks", NULL, RLIMIT_LOCKS, 1},
#endif
};
#define SHELL_ULIMIT_ENTRIES (sizeof(kShellUlimits) / sizeof(kShellUlimits[0]))

static const ShellUlimitEntry *shellUlimitFind(char option) {
    for (size_t i = 0; i < SHELL_ULIMIT_ENTRIES; ++i) {
        if (kShellUlimits[i].option == option) {
            return &kShellUlimits[i];
        }
    }
    return NULL;
}

/* A substitution or a nested shell runs in this process, where under bash it is one of its own:
 * what it sets ends with it. Most never set any, so this is kept only when one does. */
typedef struct ShellLimitsSaved {
    struct ShellLimitsSaved *outer;
    size_t depth;
    struct rlimit limits[SHELL_ULIMIT_ENTRIES];
} ShellLimitsSaved;

static PSCAL_THREAD_LOCAL ShellLimitsSaved *gShellLimitsSaved = NULL;

static void shellCwdScopeRestoreLimits(size_t depth) {
    while (gShellLimitsSaved && gShellLimitsSaved->depth >= depth) {
        ShellLimitsSaved *saved = gShellLimitsSaved;
        for (size_t i = 0; i < SHELL_ULIMIT_ENTRIES; ++i) {
            if (kShellUlimits[i].resource >= 0) {
                (void)vprocShellSetrlimitShim(kShellUlimits[i].resource, &saved->limits[i], true);
            }
        }
        gShellLimitsSaved = saved->outer;
        free(saved);
    }
}

static void shellCwdScopeSaveLimits(void) {
    if (gShellCwdScopeDepth == 0 || (gShellLimitsSaved && gShellLimitsSaved->depth == gShellCwdScopeDepth)) {
        return;
    }
    ShellLimitsSaved *saved = (ShellLimitsSaved *)calloc(1, sizeof(ShellLimitsSaved));
    if (!saved) {
        return;
    }
    for (size_t i = 0; i < SHELL_ULIMIT_ENTRIES; ++i) {
        if (kShellUlimits[i].resource >= 0) {
            (void)vprocGetrlimitShim(kShellUlimits[i].resource, &saved->limits[i]);
        }
    }
    saved->depth = gShellCwdScopeDepth;
    saved->outer = gShellLimitsSaved;
    gShellLimitsSaved = saved;
}

static void shellUlimitPrint(const ShellUlimitEntry *entry, bool hard, bool labelled) {
    if (labelled) {
        char what[32];
        if (entry->unit) {
            snprintf(what, sizeof(what), "(%s, -%c)", entry->unit, entry->option);
        } else {
            snprintf(what, sizeof(what), "(-%c)", entry->option);
        }
        printf("%-20s%20s ", entry->label, what);
    }
    if (entry->resource < 0) {
        printf("%ld\n", (long)(PIPE_BUF / 512));
        return;
    }
    struct rlimit limit;
    if (vprocGetrlimitShim(entry->resource, &limit) != 0) {
        printf("unlimited\n");
        return;
    }
    rlim_t value = hard ? limit.rlim_max : limit.rlim_cur;
    if (value == RLIM_INFINITY) {
        printf("unlimited\n");
    } else {
        printf("%llu\n", (unsigned long long)(value / entry->factor));
    }
}

static bool shellUlimitSet(VM *vm, const ShellUlimitEntry *entry, const char *text, bool soft, bool hard) {
    struct rlimit limit = {RLIM_INFINITY, RLIM_INFINITY};
    if (entry->resource >= 0) {
        (void)vprocGetrlimitShim(entry->resource, &limit);
    }
    rlim_t value;
    if (strcmp(text, "unlimited") == 0) {
        value = RLIM_INFINITY;
    } else if (strcmp(text, "hard") == 0) {
        value = limit.rlim_max;
    } else if (strcmp(text, "soft") == 0) {
        value = limit.rlim_cur;
    } else {
        const char *digit = text;
        while (*digit && isdigit((unsigned char)*digit)) {
            digit++;
        }
        errno = 0;
        char *end = NULL;
        unsigned long long parsed = *text ? strtoull(text, &end, 10) : 0;
        if (!*text || *digit || errno != 0 || (end && *end)) {
            runtimeError(vm, "ulimit: %s: invalid number", text);
            return false;
        }
        if (parsed > (unsigned long long)(RLIM_INFINITY / entry->factor)) {
            runtimeError(vm, "ulimit: %s: limit out of range", text);
            return false;
        }
        value = (rlim_t)parsed * entry->factor;
    }
    if (entry->resource < 0) {
        runtimeError(vm, "ulimit: %s: cannot modify limit: %s", entry->label, strerror(EINVAL));
        return false;
    }
    shellCwdScopeSaveLimits();
    if (soft) {
        limit.rlim_cur = value;
    }
#if defined(PSCAL_TARGET_IOS)
    if (hard) {
        limit.rlim_max = value;
    }
#else
    /* Not here in a substitution, which is this process: a hard limit could not come back up. */
    if (hard && gShellCwdScopeDepth == 0) {
        limit.rlim_max = value;
    }
#endif
    if (vprocShellSetrlimitShim(entry->resource, &limit, false) != 0) {
        runtimeError(vm, "ulimit: %s: cannot modify limit: %s", entry->label, strerror(errno));
        return false;
    }
    return true;
}

Value vmBuiltinShellUlimit(VM *vm, int arg_count, Value *args) {
    bool soft = false;
    bool hard = false;
    bool all = false;
    const ShellUlimitEntry *wanted[SHELL_ULIMIT_ENTRIES];
    size_t wanted_count = 0;
    int index = 0;
    for (; index < arg_count; ++index) {
        const char *text = VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
        if (!text || text[0] != '-' || !text[1]) {
            break;
        }
        if (strcmp(text, "--") == 0) {
            index++;
            break;
        }
        for (const char *flag = text + 1; *flag; ++flag) {
            const ShellUlimitEntry *entry = shellUlimitFind(*flag);
            if (*flag == 'S') {
                soft = true;
            } else if (*flag == 'H') {
                hard = true;
            } else if (*flag == 'a') {
                all = true;
            } else if (!entry) {
                shellReportRecoverableError(vm, true, "ulimit: -%c: invalid option", *flag);
                shellUsage(vm, "ulimit");
                return makeVoid();
            } else {
                bool seen = false;
                for (size_t i = 0; i < wanted_count; ++i) {
                    seen = seen || wanted[i] == entry;
                }
                if (!seen) {
                    wanted[wanted_count++] = entry;
                }
            }
        }
    }
    if (all) {
        for (size_t i = 0; i < SHELL_ULIMIT_ENTRIES; ++i) {
            shellUlimitPrint(&kShellUlimits[i], hard && !soft, true);
        }
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (wanted_count == 0) {
        wanted[wanted_count++] = shellUlimitFind('f');
    }
    const char *value = index < arg_count && VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
    if (!value) {
        for (size_t i = 0; i < wanted_count; ++i) {
            shellUlimitPrint(wanted[i], hard && !soft, wanted_count > 1);
        }
        shellUpdateStatus(0);
        return makeVoid();
    }
    bool ok = true;
    for (size_t i = 0; i < wanted_count; ++i) {
        ok = shellUlimitSet(vm, wanted[i], value, soft || !hard, hard || !soft) && ok;
    }
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellUmask(VM *vm, int arg_count, Value *args) {
    bool symbolic = false;
    bool as_command = false;
    ShellOptions options = {.vm = vm, .name = "umask", .letters = "pS", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        *(letter == 'S' ? &symbolic : &as_command) = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    mode_t mask = SHELL_UMASK(0);
    SHELL_UMASK(mask);
    const char *text = shellWordAt(arg_count, args, options.index);
    if (text) {
        mode_t allowed = ~mask & 0777;
        if (!(isdigit((unsigned char)*text) ? shellUmaskReadOctal(vm, text, &allowed)
                                            : shellUmaskReadSymbolic(vm, text, &allowed))) {
            shellUpdateStatus(1);
            return makeVoid();
        }
        mask = ~allowed & 0777;
        SHELL_UMASK(mask);
    }
    char shown[32];
    if (symbolic) {
        shellUmaskFormatSymbolic(mask, shown, sizeof(shown));
    } else {
        snprintf(shown, sizeof(shown), "%04o", (unsigned)mask);
    }
    if (!text || symbolic) {
        printf("%s%s%s\n", as_command && !text ? "umask " : "", as_command && !text && symbolic ? "-S " : "", shown);
    }
    shellUpdateStatus(0);
    return makeVoid();
}

static void shellTimesFormatValue(char *buffer, size_t buffer_size, clock_t ticks, long ticks_per_second) {
    if (!buffer || buffer_size == 0) {
        return;
    }
    if (ticks_per_second <= 0) {
        ticks_per_second = 100;
    }
    double total_seconds = (double)ticks / (double)ticks_per_second;
    if (total_seconds < 0.0) {
        total_seconds = 0.0;
    }
    long minutes = (long)(total_seconds / 60.0);
    double seconds = total_seconds - (double)minutes * 60.0;
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    double rounded = floor(seconds * 1000.0 + 0.5) / 1000.0;
    if (rounded >= 60.0) {
        minutes += 1;
        rounded = 0.0;
    }
    snprintf(buffer, buffer_size, "%ldm%0.3fs", minutes, rounded);
    buffer[buffer_size - 1] = '\0';
}

/* `time` around a pipeline. A frame belongs to the VM that started it: `return` can stop that
 * chunk before it reaches the end, and what it left is passed over. */
typedef struct {
    VM *vm;
    bool skipped;
    struct timeval wall;
    struct rusage self;
    struct rusage children;
} ShellTimeFrame;

static PSCAL_THREAD_LOCAL ShellTimeFrame *gShellTimeFrames = NULL;
static PSCAL_THREAD_LOCAL size_t gShellTimeFrameCount = 0;
static PSCAL_THREAD_LOCAL size_t gShellTimeFrameCapacity = 0;

/* The `&` that comes next was written as this. It leaves $? alone. */
Value vmBuiltinShellJobText(VM *vm, int arg_count, Value *args) {
    (void)vm;
    if (arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_STRING && AS_STRING(args[0])) {
        gShellRuntime.pending_job_text = shellJobTextIntern(AS_STRING(args[0]));
    }
    return makeVoid();
}

Value vmBuiltinShellTimeBegin(VM *vm, int arg_count, Value *args) {
    (void)arg_count;
    (void)args;
    if (gShellTimeFrameCount == gShellTimeFrameCapacity) {
        size_t capacity = gShellTimeFrameCapacity ? gShellTimeFrameCapacity * 2 : 4;
        ShellTimeFrame *grown = (ShellTimeFrame *)realloc(gShellTimeFrames, capacity * sizeof(ShellTimeFrame));
        if (!grown) {
            return makeVoid();
        }
        gShellTimeFrames = grown;
        gShellTimeFrameCapacity = capacity;
    }
    ShellTimeFrame *frame = &gShellTimeFrames[gShellTimeFrameCount++];
    frame->vm = vm;
    frame->skipped = shellLoopSkipActive();
    gettimeofday(&frame->wall, NULL);
    getrusage(RUSAGE_SELF, &frame->self);
    getrusage(RUSAGE_CHILDREN, &frame->children);
    return makeVoid();
}

static double shellTimevalSeconds(const struct timeval *end, const struct timeval *start) {
    return (double)(end->tv_sec - start->tv_sec) + (double)(end->tv_usec - start->tv_usec) / 1000000.0;
}

/* TIMEFORMAT: %% and %[p][l]R, U and S, %P. Text goes through as it is. */
static void shellTimeReport(const char *format, double real, double user, double sys) {
    char out[1024];
    size_t used = 0;
    for (const char *p = format; *p && used + 64 < sizeof(out); ++p) {
        if (*p != '%') {
            out[used++] = *p;
            continue;
        }
        p++;
        if (*p == '%') {
            out[used++] = '%';
            continue;
        }
        if (*p == 'P') {
            used += (size_t)snprintf(out + used, sizeof(out) - used, "%.2f", real > 0 ? (user + sys) * 100.0 / real : 0.0);
            continue;
        }
        int precision = 3;
        if (*p >= '0' && *p <= '9') {
            precision = *p - '0';
            if (precision > 3) {
                precision = 3;
            }
            p++;
        }
        bool long_form = false;
        if (*p == 'l') {
            long_form = true;
            p++;
        }
        double value = 0;
        if (*p == 'R') {
            value = real;
        } else if (*p == 'U') {
            value = user;
        } else if (*p == 'S') {
            value = sys;
        } else {
            if (!*p) {
                break;
            }
            out[used++] = '%';
            out[used++] = *p;
            continue;
        }
        if (long_form) {
            long minutes = (long)(value / 60.0);
            used += (size_t)snprintf(out + used, sizeof(out) - used, "%ldm%.*fs", minutes, precision, value - (double)minutes * 60.0);
        } else {
            used += (size_t)snprintf(out + used, sizeof(out) - used, "%.*f", precision, value);
        }
    }
    out[used] = '\0';
    shellFdPrintf(STDERR_FILENO, "%s\n", out);
}

/* One argument, its letters: p for -p, e for `time` with no pipeline after it. */
Value vmBuiltinShellTimeEnd(VM *vm, int arg_count, Value *args) {
    const char *mode = (arg_count > 0 && VALUE_TYPE(args[0]) == TYPE_STRING && AS_STRING(args[0])) ? AS_STRING(args[0]) : "";
    while (gShellTimeFrameCount > 0 && gShellTimeFrames[gShellTimeFrameCount - 1].vm != vm) {
        gShellTimeFrameCount--;
    }
    if (gShellTimeFrameCount == 0) {
        return makeVoid();
    }
    ShellTimeFrame frame = gShellTimeFrames[--gShellTimeFrameCount];
    if (frame.skipped) {
        return makeVoid();
    }
    if (strchr(mode, 'e')) {
        shellUpdateStatus(0);
    }
    struct timeval now;
    struct rusage self;
    struct rusage children;
    gettimeofday(&now, NULL);
    getrusage(RUSAGE_SELF, &self);
    getrusage(RUSAGE_CHILDREN, &children);
    double real = shellTimevalSeconds(&now, &frame.wall);
    double user = shellTimevalSeconds(&self.ru_utime, &frame.self.ru_utime) +
                  shellTimevalSeconds(&children.ru_utime, &frame.children.ru_utime);
    double sys = shellTimevalSeconds(&self.ru_stime, &frame.self.ru_stime) +
                 shellTimevalSeconds(&children.ru_stime, &frame.children.ru_stime);
    const char *format = "\nreal\t%3lR\nuser\t%3lU\nsys\t%3lS";
    if (strchr(mode, 'p')) {
        format = "real %2R\nuser %2U\nsys %2S";
    } else {
        ShellLocalVariable *local = shellLocalScopeFind("TIMEFORMAT");
        const char *custom = local ? (local->no_value ? NULL : local->value) : shellSafeGetenv("TIMEFORMAT");
        if (custom) {
            if (!*custom) {
                return makeVoid();
            }
            format = custom;
        }
    }
    shellFlushStandardStreams();
    shellTimeReport(format, real, user, sys);
    return makeVoid();
}

Value vmBuiltinShellTimes(VM *vm, int arg_count, Value *args) {
    int first = 0;
    if (!shellSkipOptions(vm, "times", arg_count, args, &first)) {
        return makeVoid();
    }
    struct tms time_info;
    clock_t result = times(&time_info);
    if (result == (clock_t)-1) {
        runtimeError(vm, "times: %s", strerror(errno));
        shellUpdateStatus(1);
        return makeVoid();
    }
    long ticks_per_second = sysconf(_SC_CLK_TCK);
    char shell_user[32];
    char shell_system[32];
    char child_user[32];
    char child_system[32];
    shellTimesFormatValue(shell_user, sizeof(shell_user), time_info.tms_utime, ticks_per_second);
    shellTimesFormatValue(shell_system, sizeof(shell_system), time_info.tms_stime, ticks_per_second);
    shellTimesFormatValue(child_user, sizeof(child_user), time_info.tms_cutime, ticks_per_second);
    shellTimesFormatValue(child_system, sizeof(child_system), time_info.tms_cstime, ticks_per_second);
    printf("%s %s\n", shell_user, shell_system);
    printf("%s %s\n", child_user, child_system);
    shellUpdateStatus(0);
    return makeVoid();
}

Value vmBuiltinShellCommand(VM *vm, int arg_count, Value *args) {
    bool list_all = false;
    bool print_short = false;
    bool print_verbose = false;
    bool use_default_path = false;
    ShellOptions options = {.vm = vm, .name = "command", .letters = "apvV", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        list_all = list_all || letter == 'a';
        use_default_path = use_default_path || letter == 'p';
        if (letter == 'v' || letter == 'V') {
            print_short = letter == 'v';
            print_verbose = letter == 'V';
        }
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int first_name = options.index;

    if (!print_short && !print_verbose) {
        if (first_name == arg_count) {
            shellUpdateStatus(0);
            return makeVoid();
        }
        size_t exec_argc = (size_t)(arg_count - first_name);
        ShellCommand cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.argc = exec_argc;
        cmd.argv = (char **)calloc(exec_argc + 1, sizeof(char *));
        if (!cmd.argv) {
            runtimeError(vm, "command: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        bool ok = true;
        for (size_t i = 0; i < exec_argc; ++i) {
            const char *source = AS_STRING(args[first_name + (int)i]);
            cmd.argv[i] = strdup(source ? source : "");
            if (!cmd.argv[i]) {
                ok = false;
                for (size_t j = 0; j < i; ++j) {
                    free(cmd.argv[j]);
                }
                free(cmd.argv);
                cmd.argv = NULL;
                break;
            }
        }
        if (!ok) {
            runtimeError(vm, "command: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        /* Only -p looks anywhere but where the command would look by itself. */
        if (use_default_path && cmd.argv && cmd.argv[0] && cmd.argv[0][0] != '\0') {
            ShellCommandResult *results = NULL;
            size_t count = 0;
            if (!shellCommandCollectInfo(cmd.argv[0], false, use_default_path, &results, &count)) {
                runtimeError(vm, "command: out of memory");
                shellUpdateStatus(1);
                for (size_t j = 0; j < exec_argc; ++j) {
                    free(cmd.argv[j]);
                }
                free(cmd.argv);
                return makeVoid();
            }
            for (size_t idx = 0; idx < count; ++idx) {
                ShellCommandResult *entry = &results[idx];
                if (entry->kind == SHELL_COMMAND_RESULT_BUILTIN || entry->kind == SHELL_COMMAND_RESULT_APPLET) {
                    break;
                }
                if (entry->kind == SHELL_COMMAND_RESULT_FILE && entry->detail && entry->detail[0] != '\0') {
                    char *replacement = strdup(entry->detail);
                    if (replacement) {
                        free(cmd.argv[0]);
                        cmd.argv[0] = replacement;
                    }
                    break;
                }
            }
            shellCommandFreeResults(results, count);
        }
        cmd.ignore_functions = true;
        cmd.argv[exec_argc] = NULL;
        VM *previous_vm = shellSwapCurrentVm(vm);
        Value result = shellExecuteCommand(vm, &cmd);
        shellRestoreCurrentVm(previous_vm);
        return result;
    }

    if (first_name == arg_count) {
        shellUpdateStatus(0);
        return makeVoid();
    }

    bool overall_ok = true;
    bool collect_all_paths = list_all;

    for (int i = first_name; i < arg_count; ++i) {
        const char *name = AS_STRING(args[i]);
        ShellCommandResult *results = NULL;
        size_t count = 0;
        if (!shellCommandCollectInfo(name, collect_all_paths, use_default_path, &results, &count)) {
            runtimeError(vm, "command: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }

        if (count == 0) {
            overall_ok = false;
            if (print_verbose) {
                runtimeError(vm, "command: %s: not found", name);
            }
            shellUpdateStatus(1);
            shellCommandFreeResults(results, count);
            continue;
        }

        if (print_verbose) {
            if (list_all) {
                for (size_t j = 0; j < count; ++j) {
                    shellCommandPrintVerbose(name, &results[j]);
                }
            } else {
                shellCommandPrintVerbose(name, &results[0]);
            }
        } else if (print_short) {
            if (list_all) {
                for (size_t j = 0; j < count; ++j) {
                    shellCommandPrintShort(name, &results[j]);
                }
            } else {
                shellCommandPrintShort(name, &results[0]);
            }
        }

        shellCommandFreeResults(results, count);
    }

    shellUpdateStatus(overall_ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellWhich(VM *vm, int arg_count, Value *args) {
    bool parsing_options = true;
    bool list_all = false;
    bool silent = false;
    bool use_default_path = false;
    int first_name = arg_count;

    for (int i = 0; i < arg_count; ++i) {
        Value v = args[i];
        if (VALUE_TYPE(v) != TYPE_STRING || !AS_STRING(v)) {
            runtimeError(vm, "which: arguments must be strings");
            shellUpdateStatus(1);
            return makeVoid();
        }
        const char *text = AS_STRING(v);
        if (parsing_options) {
            if (strcmp(text, "--") == 0) {
                parsing_options = false;
                continue;
            }
            if (text[0] == '-' && text[1] != '\0') {
                for (const char *opt = text + 1; *opt; ++opt) {
                    switch (*opt) {
                        case 'a':
                            list_all = true;
                            break;
                        case 's':
                            silent = true;
                            break;
                        case 'p':
                            use_default_path = true;
                            break;
                        default:
                            runtimeError(vm, "which: invalid option -- '%c'", *opt);
                            shellUpdateStatus(1);
                            return makeVoid();
                    }
                }
                continue;
            }
            parsing_options = false;
        }
        if (first_name == arg_count) {
            first_name = i;
        }
    }

    if (first_name == arg_count) {
        runtimeError(vm, "which: expected name");
        shellUpdateStatus(1);
        return makeVoid();
    }

    bool overall_ok = true;
    bool collect_all_paths = list_all;

    for (int i = first_name; i < arg_count; ++i) {
        const char *name = AS_STRING(args[i]);
        ShellCommandResult *results = NULL;
        size_t count = 0;
        if (!shellCommandCollectInfo(name, collect_all_paths, use_default_path, &results, &count)) {
            runtimeError(vm, "which: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }

        bool printed = false;
        for (size_t j = 0; j < count; ++j) {
            ShellCommandResult *res = &results[j];
            const char *detail = res->detail ? res->detail : "";
            switch (res->kind) {
                case SHELL_COMMAND_RESULT_ALIAS:
                    if (!silent) {
                        printf("%s: aliased to `%s'\n", name, detail);
                    }
                    printed = true;
                    break;
                case SHELL_COMMAND_RESULT_KEYWORD:
                    if (!silent) {
                        printf("%s: shell keyword\n", name);
                    }
                    printed = true;
                    break;
                case SHELL_COMMAND_RESULT_FUNCTION:
                    if (!silent) {
                        printf("%s: shell function\n", name);
                    }
                    printed = true;
                    break;
                case SHELL_COMMAND_RESULT_BUILTIN:
                    if (!silent) {
                        printf("%s: shell builtin\n", name);
                    }
                    printed = true;
                    break;
                case SHELL_COMMAND_RESULT_APPLET:
                    if (!silent) {
                        printf("%s: smallclue applet\n", name);
                    }
                    printed = true;
                    break;
                case SHELL_COMMAND_RESULT_FILE:
                    if (!silent) {
                        printf("%s\n", detail);
                    }
                    printed = true;
                    break;
            }
            if (printed && !list_all) {
                break;
            }
        }

        if (!printed) {
            overall_ok = false;
            if (!silent) {
                fprintf(stderr, "%s: not found\n", name);
            }
        }
        shellCommandFreeResults(results, count);
    }

    shellUpdateStatus(overall_ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellHash(VM *vm, int arg_count, Value *args) {
    bool reset_table = false;
    bool print_paths = false;
    bool forget = false;
    bool as_commands = false;
    const char *given = NULL;
    ShellOptions options = {.vm = vm, .name = "hash", .letters = "rtdlp:", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        if (letter == 'p') {
            given = options.value;
        } else {
            *(letter == 'r' ? &reset_table : letter == 't' ? &print_paths : letter == 'd' ? &forget : &as_commands) = true;
        }
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int first_name = options.index;

    if (reset_table) {
        shellHashClear();
    }

    if (first_name == arg_count) {
        if (print_paths || forget) {
            runtimeError(vm, "hash: -%c: option requires an argument", print_paths ? 't' : 'd');
            shellUpdateStatus(1);
            return makeVoid();
        }
        for (size_t i = 0; as_commands && i < gShellRuntime.hash_count; ++i) {
            printf("builtin hash -p %s %s\n", gShellRuntime.hash_entries[i].path, gShellRuntime.hash_entries[i].name);
        }
        if (!reset_table && !as_commands) {
            shellHashPrintTable();
        }
        shellUpdateStatus(0);
        return makeVoid();
    }

    bool overall_ok = true;
    for (int i = first_name; i < arg_count; ++i) {
        const char *name = AS_STRING(args[i]) ? AS_STRING(args[i]) : "";
        if (print_paths) {
            ShellHashEntry *entry = shellHashFindEntry(name);
            if (!entry || !entry->path || !*entry->path) {
                runtimeError(vm, "hash: %s: not found", name);
                overall_ok = false;
                continue;
            }
            if (as_commands) {
                printf("builtin hash -p %s %s\n", entry->path, name);
            } else if (arg_count - first_name > 1) {
                printf("%s\t%s\n", name, entry->path);
            } else {
                printf("%s\n", entry->path);
            }
            continue;
        }
        if (given || forget) {
            struct stat info;
            const bool folder = given && stat(given, &info) == 0 && S_ISDIR(info.st_mode);
            if (folder) {
                runtimeError(vm, "hash: %s: %s", given, strerror(EISDIR));
                overall_ok = false;
            } else if (given) {
                overall_ok = shellHashSetPath(name, given) && overall_ok;
            } else if (gShellRuntime.hash_count > 0 && !shellHashForget(name)) {
                runtimeError(vm, "hash: %s: not found", name);
                overall_ok = false;
            }
            continue;
        }
        if (strchr(name, '/') || shellIsBuiltinName(name) || shellFunctionIsDefined(name)) {
            continue; /* There is nothing to look for. */
        }
        if (!shellHashAddName(name)) {
            runtimeError(vm, "hash: %s: not found", name);
            overall_ok = false;
        }
    }

    shellUpdateStatus(overall_ok ? 0 : 1);
    return makeVoid();
}

static bool shellBuiltinIsInternal(const char *name) {
    return name && name[0] == '_' && name[1] == '_';
}

typedef struct {
    bool list_all;
    bool list_disabled_only;
    bool special_only;
    const char *names[256];
    size_t count;
} ShellEnableListContext;

/* POSIX's special builtins. */
static bool shellBuiltinIsSpecial(const char *name) {
    static const char *const kSpecial[] = {".",      ":",      "break", "continue", "eval",  "exec", "exit",  "export",
                                           "readonly", "return", "set",   "shift",    "source", "times", "trap", "unset"};
    for (size_t i = 0; i < sizeof(kSpecial) / sizeof(kSpecial[0]); ++i) {
        if (strcmp(name, kSpecial[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void shellEnableListVisitor(const char *name,
                                   const char *canonical,
                                   int id,
                                   void *ctx_void) {
    (void)id;
    ShellEnableListContext *ctx = (ShellEnableListContext *)ctx_void;
    if (!ctx) {
        return;
    }
    if (!canonical || !*canonical) {
        canonical = name;
    }
    if (!name) {
        name = canonical;
    }
    if (!canonical || !*canonical) {
        return;
    }
    if (shellBuiltinIsInternal(canonical)) {
        return;
    }
    if (strcasecmp(name, canonical) != 0 && strcmp(name, ".") != 0 && strcmp(name, "[") != 0) {
        return;
    }
    if (ctx->special_only && !shellBuiltinIsSpecial(name)) {
        return;
    }
    bool disabled = shellRuntimeBuiltinDisabled(canonical);
    if (!ctx->list_all) {
        if (ctx->list_disabled_only) {
            if (!disabled) {
                return;
            }
        } else if (disabled) {
            return;
        }
    }
    if (ctx->count < sizeof(ctx->names) / sizeof(ctx->names[0])) {
        ctx->names[ctx->count++] = name;
    }
}

Value vmBuiltinShellEnable(VM *vm, int arg_count, Value *args) {
    bool disable_mode = false;
    bool list_all = false;
    ShellOptions options = {.vm = vm, .name = "enable", .letters = "anps", .arg_count = arg_count, .args = args};
    int letter;
    bool special_only = false;
    while ((letter = shellOptionsNext(&options)) > 0) {
        /* -p is what it does anyway. */
        special_only = special_only || letter == 's';
        disable_mode = disable_mode || letter == 'n';
        list_all = list_all || letter == 'a';
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int operand_start = options.index;
    if (operand_start >= arg_count) {
        ShellEnableListContext ctx = {.list_all = list_all, .list_disabled_only = disable_mode && !list_all,
                                     .special_only = special_only};
        shellVisitBuiltins(shellEnableListVisitor, &ctx);
        qsort(ctx.names, ctx.count, sizeof(ctx.names[0]), shellCompareEnvStrings);
        for (size_t i = 0; i < ctx.count; ++i) {
            printf("enable %s%s\n", shellRuntimeBuiltinDisabled(shellBuiltinCanonicalName(ctx.names[i])) ? "-n " : "", ctx.names[i]);
        }
        shellUpdateStatus(0);
        return makeVoid();
    }

    bool ok = true;
    for (int i = operand_start; i < arg_count; ++i) {
        Value v = args[i];
        const char *name = (VALUE_TYPE(v) == TYPE_STRING) ? AS_STRING(v) : NULL;
        if (!name || !*name) {
            runtimeError(vm, "enable: : not a shell builtin");
            ok = false;
            continue;
        }
        if (!shellIsBuiltinName(name)) {
            runtimeError(vm, "enable: %s: not a shell builtin", name);
            ok = false;
            continue;
        }
        if (shellBuiltinIsInternal(name)) {
            runtimeError(vm, "enable: %s: not a shell builtin", name);
            ok = false;
            continue;
        }
        bool success = false;
        if (disable_mode) {
            success = shellRuntimeDisableBuiltin(name);
        } else {
            success = shellRuntimeEnableBuiltin(name);
        }
        if (!success) {
            runtimeError(vm, "enable: out of memory");
            ok = false;
            break;
        }
    }

    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellType(VM *vm, int arg_count, Value *args) {
    bool list_all = false;
    bool print_type = false;
    bool print_path = false;
    bool force_path = false;
    bool skip_functions = false;
    ShellOptions options = {.vm = vm, .name = "type", .letters = "afptP", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        list_all = list_all || letter == 'a';
        skip_functions = skip_functions || letter == 'f';
        print_type = print_type || letter == 't';
        print_path = print_path || letter == 'p' || letter == 'P';
        force_path = force_path || letter == 'P';
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int first_name = options.index;
    if (first_name == arg_count) {
        shellUpdateStatus(0);
        return makeVoid();
    }

    bool descriptive = !print_type && !print_path;
    bool overall_ok = true;
    bool collect_all_paths = list_all || print_path;

    for (int i = first_name; i < arg_count; ++i) {
        const char *word = shellWordAt(arg_count, args, i);
        const char *name = word ? word : "";
        ShellCommandResult *results = NULL;
        size_t count = 0;
        if (!shellCommandCollectInfo(name, collect_all_paths, false, &results, &count)) {
            runtimeError(vm, "type: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }

        if (skip_functions) {
            size_t kept = 0;
            for (size_t j = 0; j < count; ++j) {
                if (results[j].kind == SHELL_COMMAND_RESULT_FUNCTION) {
                    free(results[j].detail);
                    continue;
                }
                results[kept++] = results[j];
            }
            count = kept;
        }

        if (count == 0) {
            overall_ok = false;
            if (descriptive) {
                shellReportRecoverableError(vm, true, "type: %s: not found", name);
            }
            shellUpdateStatus(1);
            shellCommandFreeResults(results, count);
            continue;
        }

        if (print_path) {
            /* -p names the file that would run, so nothing when something else comes first.
             * -P looks only for a file. */
            bool found = !force_path;
            for (size_t j = 0; j < count; ++j) {
                if (results[j].kind == SHELL_COMMAND_RESULT_FILE) {
                    printf("%s\n", results[j].detail ? results[j].detail : "");
                    found = true;
                    if (!list_all) {
                        break;
                    }
                } else if (!force_path && !list_all) {
                    break;
                }
            }
            if (!found) {
                overall_ok = false;
                shellUpdateStatus(1);
            }
            shellCommandFreeResults(results, count);
            continue;
        }

        if (print_type) {
            if (list_all) {
                for (size_t j = 0; j < count; ++j) {
                    printf("%s\n", shellCommandResultKindLabel(results[j].kind));
                }
            } else {
                printf("%s\n", shellCommandResultKindLabel(results[0].kind));
            }
            shellCommandFreeResults(results, count);
            continue;
        }

        if (list_all) {
            for (size_t j = 0; j < count; ++j) {
                shellCommandPrintVerbose(name, &results[j]);
            }
        } else {
            shellCommandPrintVerbose(name, &results[0]);
        }
        shellCommandFreeResults(results, count);
    }

    shellUpdateStatus(overall_ok ? 0 : 1);
    return makeVoid();
}

/* A global's attributes go with it. In front of a command it only steps aside (shellUnsetTrackedVariable). */
static void shellUnsetVariable(const char *name) {
    char *target = shellNameRefVariable(name);
    if (target) {
        if (*target) {
            shellUnsetVariable(target);
        }
        free(target);
        return;
    }
    if (!shellLocalScopeFind(name)) {
        shellVariableSetAttribute(name, 0, ~0u);
    }
    shellUnsetTrackedVariable(name);
}

/* unset 'a[1]', which only quotes keep from being a pattern. False if it was refused, which it has said. */
static bool shellUnsetElement(VM *vm, const ShellDeclareWord *word) {
    const char *name = word->name;
    const ShellArrayVariable *var = shellArrayRegistryFindConst(name);
    const bool all = word->subscript_len == 1 && strchr("@*", *word->subscript);
    if (!var && !shellVariableIsSet(name)) {
        return true;
    }
    if (var && all && !shellArrayIsKeyed(var)) {
        return shellAssignVariable(name, "()", true);
    }
    char *key = NULL;
    if ((var || !all) &&
        !shellParamSubscriptKeyChecked(name, strlen(name), word->subscript, word->subscript_len, &key)) {
        return false;
    }
    if (var && !key) {
        shellReportRecoverableError(vm, true, "unset: [%.*s]: bad array subscript", (int)word->subscript_len, word->subscript);
        return false;
    }
    /* A plain variable is its own element 0. */
    const bool there = var || (key && strcmp(key, "0") == 0);
    if (var) {
        shellArrayRegistryUnsetElement(name, key);
    } else if (there) {
        shellUnsetVariable(name);
    } else {
        shellReportRecoverableError(vm, true, "unset: %s: not an array variable", name);
    }
    free(key);
    return there;
}

Value vmBuiltinShellUnset(VM *vm, int arg_count, Value *args) {
    bool ok = true;
    bool functions = false;
    bool variables = false;
    bool itself = false;
    ShellOptions options = {.vm = vm, .name = "unset", .letters = "fvn", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        functions = functions || letter == 'f';
        variables = variables || letter == 'v';
        itself = itself || letter == 'n';
    }
    if (letter < 0) {
        return makeVoid();
    }
    if (functions && variables) {
        shellReportRecoverableError(vm, true, "unset: cannot simultaneously unset a function and a variable");
        shellUpdateStatus(1);
        return makeVoid();
    }
    for (int index = options.index; index < arg_count && !gShellExpansionFailed; ++index) {
        const char *text = VALUE_TYPE(args[index]) == TYPE_STRING ? AS_STRING(args[index]) : NULL;
        text = text ? text : "";
        if (functions || (!variables && shellFunctionIsReadonly(text) && !shellSafeGetenv(text) &&
                          !shellLocalScopeFind(text) && !shellArrayRegistryFindConst(text))) {
            if (shellFunctionIsReadonly(text)) {
                shellReportRecoverableError(vm, true, "unset: %s: cannot unset: readonly function", text);
                ok = false;
            } else {
                shellRemoveFunction(text);
            }
            continue;
        }
        ShellDeclareWord word;
        const bool named = shellSplitDeclareWord(text, &word) && !word.value;
        char *target = named && !itself ? shellNameRefTarget(word.name) : NULL;
        if (itself) {
            shellNameRefSelf(true);
        }
        if (target) {
            char *subscript = shellNameRefCutSubscript(target);
            free(word.name);
            word.name = target;
            text = word.subscript ? text : target;
            if (subscript && !word.subscript) {
                word.subscript = subscript;
                word.subscript_len = strlen(subscript);
            }
        }
        if (target && !*target) {
            ok = false; /* a circle, which is reported */
        } else if (!named && variables) {
            shellReportRecoverableError(vm, true, "unset: `%s': not a valid identifier", text);
            ok = false;
        } else if (named && shellReadonlyContains(word.name)) {
            shellReportRecoverableError(vm, true, "unset: %s: cannot unset: readonly variable", word.name);
            ok = false;
        } else if (named && shellOwnVariableIs(word.name, SHELL_OWN_STAYS)) {
            shellReportRecoverableError(vm, true, "unset: %s: cannot unset", word.name);
            ok = false;
        } else if (named && word.subscript) {
            ok = shellUnsetElement(vm, &word) && ok;
        } else if (!variables && shellFunctionIsDefined(text) &&
                   !(named && (shellArrayRegistryFindConst(text) || shellLocalScopeFind(text) || shellSafeGetenv(text)))) {
            /* With neither option, a variable first and then a function of that name. */
            shellRemoveFunction(text);
        } else if (named) {
            shellUnsetVariable(text);
        }
        if (itself) {
            shellNameRefSelf(false);
        }
        free(word.name);
    }
    shellUpdateStatus(ok && !gShellExpansionFailed ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellUnsetenv(VM *vm, int arg_count, Value *args) {
    return vmBuiltinShellUnset(vm, arg_count, args);
}

static bool shellParseLoopLevel(const char *text, long *out_level) {
    if (!text || !out_level) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (errno != 0 || !end || end == text) {
        return false;
    }
    while (isspace((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0') {
        return false;
    }
    *out_level = value;
    return true;
}

static bool shellIsValidEnvName(const char *name) {
    if (!name || !*name) {
        return false;
    }
    size_t len = strlen(name);
    size_t consumed = 0;
    return consumeShellIdentifier(name, len, &consumed, false) && consumed == len;
}

static void shellExportListAdd(char ***names, size_t *count, size_t *capacity, const char *name, size_t len) {
    for (size_t i = 0; i < *count; ++i) {
        if (strlen((*names)[i]) == len && strncmp((*names)[i], name, len) == 0) {
            return;
        }
    }
    if (*count == *capacity) {
        size_t grown = *capacity ? *capacity * 2 : 64;
        char **resized = (char **)realloc(*names, grown * sizeof(char *));
        if (!resized) {
            return;
        }
        *names = resized;
        *capacity = grown;
    }
    /* The environment can hold more than variables: BASH_FUNC_name%% is a function. */
    char *copy = strndup(name, len);
    if (copy && shellIsValidEnvName(copy)) {
        (*names)[(*count)++] = copy;
    } else {
        free(copy);
    }
}

static void shellExportPrintEnvironment(void) {
    char **names = NULL;
    size_t count = 0;
    size_t capacity = 0;
    void *walk = NULL;
    for (char **env = pscalEnvironWalkBegin(&walk); env && *env; ++env) {
        const char *eq = strchr(*env, '=');
        if (eq) {
            shellExportListAdd(&names, &count, &capacity, *env, (size_t)(eq - *env));
        }
    }
    pscalEnvironWalkEnd(walk);
    SHELL_EXPORT_LOCK();
    const ShellNameSet *pending = &shellExportFlagsCurrent()->pending;
    for (size_t i = 0; i < pending->count; ++i) {
        shellExportListAdd(&names, &count, &capacity, pending->names[i], strlen(pending->names[i]));
    }
    SHELL_EXPORT_UNLOCK();
    for (size_t depth = 0; depth < gShellLocalScopeDepth; ++depth) {
        const ShellLocalScopeFrame *frame = &gShellLocalScopeStack[depth];
        for (size_t i = 0; i < frame->count; ++i) {
            if (frame->variables[i].name && frame->variables[i].exported) {
                shellExportListAdd(&names, &count, &capacity, frame->variables[i].name,
                                   strlen(frame->variables[i].name));
            }
        }
    }
    if (count > 1) {
        qsort(names, count, sizeof(char *), shellCompareEnvStrings);
    }
    for (size_t i = 0; i < count; ++i) {
        const char *name = names[i];
        if (shellArrayRegistryFindConst(name)) {
            if (shellVariableIsExported(name)) {
                shellDeclarePrintVariable(name);
            }
        } else if (strcmp(name, "EXSH_LAST_STATUS") != 0) {
            ShellLocalVariable *local = shellLocalScopeFind(name);
            if (local ? local->exported : shellGlobalIsExported(name)) {
                shellDeclarePrintVariable(name);
            }
        }
        free(names[i]);
    }
    free(names);
}

static bool shellParseReturnStatus(const char *text, int *out_status) {
    if (!text || !out_status || *text == '\0') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (errno != 0 || !end || end == text) {
        return false;
    }
    while (isspace((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0') {
        return false;
    }
    int status = (int)((unsigned long)value & 0xFFu);
    *out_status = status;
    return true;
}

typedef struct {
    const char *name;
    bool *flag;    /* NULL if the shell does nothing with it but remember it */
    bool inverted; /* the flag says that it is off; without a flag, it is on until a script turns it off */
} ShellSetOption;

/* The names `set -o` knows. */
static size_t shellSetOptionTable(ShellSetOption *out) {
    ShellSetOption table[] = {
        {"allexport", &gShellRuntime.allexport_enabled, false},
        {"braceexpand", &gShellRuntime.braceexpand_disabled, true},
        {"emacs", NULL, false},
        {"errexit", &gShellRuntime.errexit_enabled, false},
        {"errtrace", &gShellRuntime.errtrace_enabled, false},
        {"functrace", &gShellRuntime.functrace_enabled, false},
        {"hashall", NULL, true},
        {"histexpand", NULL, false},
        {"history", NULL, false},
        {"ignoreeof", NULL, false},
        {"interactive-comments", NULL, true},
        {"keyword", NULL, false},
        {"monitor", &gShellRuntime.monitor_enabled, false},
        {"noclobber", &gShellRuntime.noclobber_enabled, false},
        {"noexec", NULL, false},
        {"noglob", &gShellRuntime.noglob_enabled, false},
        {"nolog", NULL, false},
        {"notify", NULL, false},
        {"nounset", &gShellRuntime.nounset_enabled, false},
        {"onecmd", NULL, false},
        {"physical", NULL, false},
        {"pipefail", &gShellRuntime.pipefail_enabled, false},
        {"posix", NULL, false},
        {"privileged", NULL, false},
        {"verbose", &gShellRuntime.verbose_enabled, false},
        {"vi", NULL, false},
        {"xtrace", &gShellRuntime.xtrace_enabled, false},
    };
    size_t count = sizeof(table) / sizeof(table[0]);
    if (out) {
        memcpy(out, table, sizeof(table));
    }
    return count;
}

/* How an option without a flag is until a script changes it. What is remembered is that it did. */
static bool shellSetOptionUsual(const ShellSetOption *option) {
    return option->inverted || (shellRuntimeIsInteractive() && (strcmp(option->name, "histexpand") == 0 ||
                                                                strcmp(option->name, "history") == 0));
}

static bool shellSetOptionByName(const char *name, bool enable) {
    ShellSetOption table[32];
    size_t count = shellSetOptionTable(table);
    for (size_t i = 0; i < count; ++i) {
        if (strcasecmp(table[i].name, name) != 0) {
            continue;
        }
        if (strcmp(table[i].name, "posix") == 0) {
            shellRuntimeSetPosixMode(enable);
            return true;
        }
        if (strcmp(table[i].name, "ignoreeof") == 0) {
            /* The option is the variable. */
            if (enable) {
                shellRuntimeSetVariable("IGNOREEOF", "10");
            } else {
                shellUnsetVariable("IGNOREEOF");
            }
            return true;
        }
        if (strcmp(table[i].name, "monitor") == 0) {
            /* What a command's group follows, and what fg and bg ask. */
            gShellRuntime.monitor_request = enable ? 1 : -1;
            gShellRuntime.monitor_inherited = false;
            gShellRuntime.monitor_enabled = enable;
            if (enable) {
                gShellRuntime.job_control_gone = false;
#if !defined(PSCAL_TARGET_IOS)
                if (!shellIsThePrompts()) {
                    gShellRuntime.job_control_initialized = false; /* Its terminal isn't where the prompt's is. */
                }
#endif
                shellEnsureJobControl();
            }
            return true;
        }
        if (!table[i].flag) {
            /* At a prompt there is always a next command. */
            const bool ignored = enable && strcmp(table[i].name, "noexec") == 0 && shellRuntimeIsInteractive();
            gShellRuntime.set_remembered[i] = !ignored && enable != shellSetOptionUsual(&table[i]);
            return true;
        }
        *table[i].flag = table[i].inverted ? !enable : enable;
        if (strcmp(table[i].name, "errexit") == 0) {
            gShellRuntime.errexit_pending = false;
            gShellRuntime.errexit_defer_active = false;
        }
        return true;
    }
    return false;
}

static bool shellSetOptionEntryIsOn(const ShellSetOption *table, size_t i) {
    if (table[i].flag) {
        return table[i].inverted ? !*table[i].flag : *table[i].flag;
    }
    if (strcmp(table[i].name, "posix") == 0) {
        return shellRuntimePosixMode();
    }
    if (strcmp(table[i].name, "ignoreeof") == 0) {
        return shellVariableIsSet("IGNOREEOF");
    }
    return gShellRuntime.set_remembered[i] != shellSetOptionUsual(&table[i]);
}

/* `local -`: each option as it is now, NULL without memory. */
static bool *shellSetOptionsKeep(void) {
    ShellSetOption table[32];
    const size_t count = shellSetOptionTable(table);
    bool *kept = (bool *)calloc(count, sizeof(bool));
    for (size_t i = 0; kept && i < count; ++i) {
        kept[i] = shellSetOptionEntryIsOn(table, i);
    }
    return kept;
}

static void shellSetOptionsPutBack(bool *kept) {
    ShellSetOption table[32];
    const size_t count = kept ? shellSetOptionTable(table) : 0;
    for (size_t i = 0; i < count; ++i) {
        if (shellSetOptionEntryIsOn(table, i) != kept[i]) {
            (void)shellSetOptionByName(table[i].name, kept[i]);
        }
    }
}

/* test -o: a name `set -o` does not know is simply not on. */
static bool shellSetOptionIsOn(const char *name) {
    ShellSetOption table[32];
    size_t count = shellSetOptionTable(table);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(table[i].name, name) == 0) {
            return shellSetOptionEntryIsOn(table, i);
        }
    }
    return false;
}

/* `set -o` and `set +o`. */
static void shellSetPrintOptions(bool as_table) {
    ShellSetOption table[32];
    size_t count = shellSetOptionTable(table);
    for (size_t i = 0; i < count; ++i) {
        bool on = shellSetOptionEntryIsOn(table, i);
        if (as_table) {
            printf("%-15s\t%s\n", table[i].name, on ? "on" : "off");
        } else {
            printf("set %co %s\n", on ? '-' : '+', table[i].name);
        }
    }
    fflush(stdout);
}

static const char *shellSetOptionOfLetter(char letter) {
    switch (letter) {
        case 'a': return "allexport";
        case 'b': return "notify";
        case 'e': return "errexit";
        case 'f': return "noglob";
        case 'h': return "hashall";
        case 'k': return "keyword";
        case 'm': return "monitor";
        case 'n': return "noexec";
        case 'p': return "privileged";
        case 't': return "onecmd";
        case 'u': return "nounset";
        case 'H': return "histexpand";
        case 'P': return "physical";
        case 'x': return "xtrace";
        case 'v': return "verbose";
        case 'C': return "noclobber";
        case 'B': return "braceexpand";
        case 'E': return "errtrace";
        case 'T': return "functrace";
        default: return NULL;
    }
}

static bool shellSetLetterIsOn(char letter) {
    const char *name = shellSetOptionOfLetter(letter);
    return name && shellSetOptionIsOn(name);
}

bool shellRuntimeOptionIsOn(const char *name) {
    return shellSetOptionIsOn(name) || shellShoptOptionEnabled(name);
}

/* The shell's own command line, as in `exsh -eu script`: false when there is no such option. */
bool shellRuntimeSetOption(const char *name, bool enable) {
    return shellSetOptionByName(name, enable);
}

bool shellRuntimeSetOptionLetter(char letter, bool enable) {
    const char *name = shellSetOptionOfLetter(letter);
    return name && shellSetOptionByName(name, enable);
}

bool shellRuntimeSetShopt(const char *name, bool enable) {
    ShellOptionEntry *entry = shellShoptFindOption(name);
    if (entry) {
        entry->enabled = enable;
    }
    return entry != NULL;
}

/* One option: a line of the list, or the command that sets it back. */
static void shellShoptPrint(bool of_set, const char *name, bool on, bool as_command) {
    if (!as_command) {
        printf("%-15s\t%s\n", name, on ? "on" : "off");
    } else if (of_set) {
        printf("set %co %s\n", on ? '-' : '+', name);
    } else {
        printf("shopt -%c %s\n", on ? 's' : 'u', name);
    }
}

/* What there is, or what of it is on or off if only that is asked for. */
static void shellShoptPrintList(bool of_set, bool only_on, bool only_off, bool as_commands) {
    ShellSetOption table[32];
    const size_t count = of_set ? shellSetOptionTable(table) : gShellOptionCount;
    for (size_t i = 0; i < count; ++i) {
        const bool on = of_set ? shellSetOptionEntryIsOn(table, i) : gShellOptions[i].enabled;
        if (on ? !only_off : !only_on) {
            shellShoptPrint(of_set, of_set ? table[i].name : gShellOptions[i].name, on, as_commands);
        }
    }
}

/* shopt, and with -o the options of `set -o`. */
Value vmBuiltinShellShopt(VM *vm, int arg_count, Value *args) {
    bool turn_on = false;
    bool turn_off = false;
    bool of_set = false;
    bool quiet = false;
    bool as_commands = false;
    ShellOptions options = {.vm = vm, .name = "shopt", .letters = "suoqp", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        bool *flag = letter == 's'   ? &turn_on
                     : letter == 'u' ? &turn_off
                     : letter == 'o' ? &of_set
                     : letter == 'q' ? &quiet
                                     : &as_commands;
        *flag = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    if (turn_on && turn_off) {
        shellReportRecoverableError(vm, true, "shopt: cannot set and unset shell options simultaneously");
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (options.index >= arg_count && !quiet) {
        shellShoptPrintList(of_set, turn_on, turn_off, as_commands);
    }
    bool ok = true;
    for (int i = options.index; i < arg_count; ++i) {
        const char *word = shellWordAt(arg_count, args, i);
        const char *name = word ? word : "";
        ShellSetOption table[32];
        const size_t count = of_set ? shellSetOptionTable(table) : 0;
        size_t at = 0;
        while (at < count && strcmp(table[at].name, name) != 0) {
            at++;
        }
        ShellOptionEntry *entry = of_set ? NULL : shellShoptFindOption(name);
        if (!entry && at == count) {
            shellReportRecoverableError(vm, true, "shopt: %s: invalid %soption name", name, of_set ? "" : "shell ");
            ok = ok && of_set && (turn_on || turn_off); /* bash has no status for that. */
        } else if (!turn_on && !turn_off) {
            const bool on = entry ? entry->enabled : shellSetOptionEntryIsOn(table, at);
            ok = ok && on;
            if (!quiet) {
                shellShoptPrint(of_set, name, on, as_commands);
            }
        } else if (entry) {
            entry->enabled = turn_on;
        } else {
            (void)shellSetOptionByName(name, turn_on);
        }
    }
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

/* Every letter is known before the first one counts. */
static bool shellSetKnowsLetters(VM *vm, int arg_count, Value *args) {
    for (int i = 0; i < arg_count; ++i) {
        const char *word = shellWordAt(arg_count, args, i);
        if (!word || (word[0] != '+' && (word[0] != '-' || !word[1] || strcmp(word, "--") == 0))) {
            return true;
        }
        for (const char *letter = word + 1; *letter; ++letter) {
            if (*letter == 'o') {
                i++;
            } else if (!shellSetOptionOfLetter(*letter)) {
                shellReportRecoverableError(vm, true, "set: %c%c: invalid option", word[0], *letter);
                shellUsage(vm, "set");
                return false;
            }
        }
    }
    return true;
}

Value vmBuiltinShellSet(VM *vm, int arg_count, Value *args) {
    if (arg_count == 0) {
        shellSetPrintAll();
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (!shellSetKnowsLetters(vm, arg_count, args)) {
        return makeVoid();
    }
    bool ok = true;
    bool parsing_options = true;
    bool replace_positional = false;
    int positional_start = arg_count;
    for (int i = 0; i < arg_count && ok; ++i) {
        Value v = args[i];
        if (VALUE_TYPE(v) != TYPE_STRING || !AS_STRING(v)) {
            runtimeError(vm, "set: expected string argument");
            ok = false;
            break;
        }
        const char *token = AS_STRING(v);
        if (!parsing_options) {
            continue;
        }
        if (strcmp(token, "--") == 0) {
            /* With nothing after it this empties them: `set --`. */
            positional_start = i + 1;
            replace_positional = true;
            parsing_options = false;
            break;
        }
        if (strcmp(token, "-") == 0) {
            /* `set -` also ends a `set -x`. */
            gShellRuntime.xtrace_enabled = false;
            gShellRuntime.verbose_enabled = false;
            positional_start = i + 1;
            parsing_options = false;
            break;
        }
        if (token[0] == '-' || token[0] == '+') {
            /* Letters combine, as in `set -eu` and `set -euo pipefail`, and each `o`
             * takes the next word. */
            bool enable = (token[0] == '-');
            for (const char *flag = token + 1; *flag && ok; ++flag) {
                const char *name = shellSetOptionOfLetter(*flag);
                if (*flag == 'o') {
                    if (i + 1 >= arg_count) {
                        shellSetPrintOptions(enable);
                        shellUpdateStatus(0);
                        return makeVoid();
                    }
                    Value name_val = args[++i];
                    if (VALUE_TYPE(name_val) != TYPE_STRING || !AS_STRING(name_val)) {
                        runtimeError(vm, "set: option name must be a string");
                        ok = false;
                        break;
                    }
                    name = AS_STRING(name_val);
                    if (!shellSetOptionByName(name, enable)) {
                        runtimeError(vm, "set: %s: invalid option name", name);
                        ok = false;
                    }
                } else if (name) {
                    (void)shellSetOptionByName(name, enable);
                }
            }
        } else {
            positional_start = i;
            parsing_options = false;
            break;
        }
    }

    if (ok && (positional_start < arg_count || replace_positional)) {
        int new_count = arg_count - positional_start;
        char **new_params = NULL;
        if (new_count > 0) {
            new_params = (char **)calloc((size_t)new_count, sizeof(char *));
            if (!new_params) {
                runtimeError(vm, "set: out of memory");
                ok = false;
            } else {
                for (int i = 0; i < new_count && ok; ++i) {
                    Value val = args[positional_start + i];
                    if (VALUE_TYPE(val) != TYPE_STRING || !AS_STRING(val)) {
                        runtimeError(vm, "set: positional arguments must be strings");
                        ok = false;
                        break;
                    }
                    new_params[i] = strdup(AS_STRING(val));
                    if (!new_params[i]) {
                        runtimeError(vm, "set: out of memory");
                        ok = false;
                        break;
                    }
                }
            }
        }

        if (ok) {
            if (gShellPositionalOwned) {
                shellFreeOwnedPositionalParameters();
            } else {
                gParamValues = NULL;
                gParamCount = 0;
            }
            if (new_count > 0) {
                gParamValues = new_params;
                gParamCount = new_count;
                gShellPositionalOwned = true;
                new_params = NULL;
            } else {
                gShellPositionalOwned = false;
            }
        }

        if (new_params) {
            shellFreeParameterArray(new_params, new_count);
        }
    }

    shellUpdateStatus(ok ? 0 : 2);
    if (ok && shellSetOptionIsOn("noexec")) {
        /* `set -n`: nothing that comes behind it runs, the EXIT trap included. */
        (void)shellRuntimeSetExitTrap(SHELL_TRAP_ACTION_DEFAULT, NULL);
        shellRuntimeRefreshTrapEnabled();
        shellRuntimeRequestExit();
        if (vm) {
            vm->exit_requested = true;
            vm->current_builtin_name = "exit";
        }
    }
    return makeVoid();
}

/* ERR, DEBUG and RETURN are bash's own, and no signal stands behind them. */
static ShellTrapEntry *shellTrapPseudoEntry(const char *name) {
    if (strcasecmp(name, "ERR") == 0) {
        return &gShellErrTrap;
    }
    if (strcasecmp(name, "DEBUG") == 0) {
        return &gShellDebugTrap;
    }
    if (strcasecmp(name, "RETURN") == 0) {
        return &gShellReturnTrap;
    }
    return NULL;
}

static void shellTrapPrintEntry(const ShellTrapEntry *entry, const char *label) {
    if (entry->action == SHELL_TRAP_ACTION_DEFAULT) {
        return;
    }
    FILE *out = stdout;
    fputs("trap -- '", out);
    const char *command = (entry->action == SHELL_TRAP_ACTION_COMMAND && entry->command) ? entry->command : "";
    for (const char *cursor = command; *cursor; ++cursor) {
        if (*cursor == '\'') {
            fputs("'\\''", out);
        } else {
            fputc(*cursor, out);
        }
    }
    fprintf(out, "' %s\n", label);
}

static void shellTrapPrintAll(void) {
    shellTrapPrintEntry(&gShellExitTrap, "EXIT");
    for (int signo = 1; signo < NSIG; ++signo) {
        char label[32];
        if (shellRuntimeSignalName(signo, true, label, sizeof(label))) {
            shellTrapPrintEntry(&gShellSignalTraps[signo], label);
        }
    }
    shellTrapPrintEntry(&gShellDebugTrap, "DEBUG");
    shellTrapPrintEntry(&gShellErrTrap, "ERR");
    shellTrapPrintEntry(&gShellReturnTrap, "RETURN");
    fflush(stdout);
}

/* False if there is no such signal. */
static bool shellTrapPrintOne(const char *name) {
    char label[32];
    int signo = 0;
    const ShellTrapEntry *entry = shellTrapPseudoEntry(name);
    if (entry) {
        snprintf(label, sizeof(label), "%s", entry == &gShellErrTrap ? "ERR" : entry == &gShellDebugTrap ? "DEBUG" : "RETURN");
    } else if (!shellRuntimeParseSignal(name, &signo)) {
        return false;
    } else if (signo == 0) {
        entry = &gShellExitTrap;
        snprintf(label, sizeof(label), "EXIT");
    } else if (shellRuntimeSignalName(signo, true, label, sizeof(label))) {
        entry = &gShellSignalTraps[signo];
    }
    if (entry) {
        shellTrapPrintEntry(entry, label);
    }
    fflush(stdout);
    return true;
}

/* For `trap -l` and `kill -l`: five to a line, with tabs, as bash has them. */
static void shellPrintSignalTable(void) {
    FILE *out = stdout;
    int count = 0;
    for (int signo = 1; signo < NSIG; ++signo) {
        char name[32];
        if (shellRuntimeSignalName(signo, true, name, sizeof(name))) {
            fprintf(out, "%2d) %s%s", signo, name, ++count % 5 != 0 ? "\t" : "\n");
        }
    }
    if (count % 5 != 0) {
        fputc('\n', out);
    }
    fflush(out);
}

/* False if there is no such signal. */
static bool shellTrapSetOne(const char *name, ShellTrapAction action, const char *command) {
    ShellTrapEntry *pseudo = shellTrapPseudoEntry(name);
    int signo = 0;
    if (pseudo) {
        shellTrapClearEntry(pseudo);
        if (action == SHELL_TRAP_ACTION_COMMAND) {
            return shellTrapSetCommand(pseudo, command);
        }
        pseudo->action = action;
        return true;
    }
    if (!shellRuntimeParseSignal(name, &signo)) {
        return false;
    }
    return signo == 0 ? shellRuntimeSetExitTrap(action, command) : shellRuntimeSetSignalTrap(signo, action, command);
}

Value vmBuiltinShellTrap(VM *vm, int arg_count, Value *args) {
    bool print = false;
    bool list = false;
    ShellOptions options = {.vm = vm, .name = "trap", .letters = "lp", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        *(letter == 'l' ? &list : &print) = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    int index = options.index;
    if (list || index >= arg_count) {
        if (list) {
            shellPrintSignalTable();
        } else {
            shellTrapPrintAll();
        }
        shellUpdateStatus(0);
        return makeVoid();
    }

    const char *first = shellWordAt(arg_count, args, index);
    first = first ? first : "";
    const char *command = NULL;
    ShellTrapAction action = SHELL_TRAP_ACTION_DEFAULT;
    if (!print) {
        /* A signal alone, and one given as a number whatever comes behind it, resets instead of being a command. */
        int signo = 0;
        const bool digits = *first && !first[strspn(first, "0123456789")];
        const bool alone = index + 1 >= arg_count;
        const bool resets = (digits || (alone && !shellRuntimePosixMode())) &&
                            (shellTrapPseudoEntry(first) || shellRuntimeParseSignal(first, &signo));
        if (alone && !resets) {
            shellUsage(vm, "trap");
            return makeVoid();
        }
        if (!resets) {
            index++;
            command = first;
            action = strcmp(first, "-") == 0 ? SHELL_TRAP_ACTION_DEFAULT
                     : *first                ? SHELL_TRAP_ACTION_COMMAND
                                             : SHELL_TRAP_ACTION_IGNORE;
        }
    }
    bool ok = true;
    for (; index < arg_count; ++index) {
        const char *name = shellWordAt(arg_count, args, index);
        name = name ? name : "";
        if (!(print ? shellTrapPrintOne(name)
                    : shellTrapSetOne(name, action, action == SHELL_TRAP_ACTION_COMMAND ? command : NULL))) {
            shellReportRecoverableError(vm, true, "trap: %s: invalid signal specification", name);
            ok = false;
        }
    }
    shellRuntimeRefreshTrapEnabled();
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellLocal(VM *vm, int arg_count, Value *args) {
    int status = 1;
    if (shellLocalScopeDepth() == 0) {
        shellReportRecoverableError(vm, true, "local: can only be used in a function");
    } else {
        status = shellDeclareBuiltin(vm, "local", arg_count, args);
        fflush(stdout);
    }
    gShellRuntime.local_scope_active = false;
    shellUpdateStatus(status);
    return makeVoid();
}

/* Asked to leave a loop around a command substitution: it ends there, and the loop goes on. */
static void shellLoopControlEndSubstitution(VM *vm, int status) {
    shellUpdateStatus(status);
    gShellRuntime.left_for_loops_around = true;
    shellRuntimeRequestExit();
    if (vm) {
        vm->exit_requested = true;
        vm->current_builtin_name = "exit";
    }
}

/* What break and continue say about their argument. False means it is dealt with. */
static bool shellLoopControlLevels(VM *vm, const char *name, int arg_count, Value *args, int *levels) {
    *levels = 1;
    size_t loops_around = gShellRuntime.loops_around;
    size_t loops = gShellLoopStackSize - gShellCallersLoops;
    if (loops == 0 && loops_around == 0) {
        runtimeError(vm, "%s: only meaningful in a `for', `while', or `until' loop", name);
        shellUpdateStatus(0);
        return false;
    }
    int first = shellSkipDoubleDash(arg_count, args);
    if (arg_count <= first) {
        if (loops == 0) {
            shellLoopControlEndSubstitution(vm, 0);
            return false;
        }
        return true;
    }
    const char *text = VALUE_TYPE(args[first]) == TYPE_STRING ? AS_STRING(args[first]) : NULL;
    long value = 0;
    if (!text || !shellParseLoopLevel(text, &value)) {
        /* The shell ends here, without running the rest of the line. */
        runtimeError(vm, "%s: %s: numeric argument required", name, text ? text : "");
        shellUpdateStatus(2);
        shellRuntimeRequestExit();
        if (vm) {
            vm->exit_requested = true;
            vm->current_builtin_name = "exit";
        }
        return false;
    }
    if (arg_count > first + 1) {
        runtimeError(vm, "%s: too many arguments", name);
        shellRuntimeDiscardCommand(vm);
        return false;
    }
    if (value <= 0) {
        /* Every loop ends, continue or not. */
        runtimeError(vm, "%s: %s: loop count out of range", name, text);
        if (loops_around > 0) {
            shellLoopControlEndSubstitution(vm, 1);
            return false;
        }
        gShellRuntime.break_requested = true;
        gShellRuntime.break_requested_levels = (int)loops;
        shellLoopRequestBreakLevels((int)loops);
        shellUpdateStatus(1);
        return false;
    }
    if (value > (long)loops && loops_around > 0) {
        shellLoopControlEndSubstitution(vm, 0);
        return false;
    }
    /* More than there are means them all. What is left over would stay asked for. */
    *levels = value > (long)loops ? (int)loops : (int)value;
    return true;
}

Value vmBuiltinShellBreak(VM *vm, int arg_count, Value *args) {
    int levels = 1;
    if (!shellLoopControlLevels(vm, "break", arg_count, args, &levels)) {
        return makeVoid();
    }
    shellUpdateStatus(0);
    gShellRuntime.break_requested = true;
    gShellRuntime.break_requested_levels = levels;
    shellLoopRequestBreakLevels(levels);
    return makeVoid();
}

Value vmBuiltinShellContinue(VM *vm, int arg_count, Value *args) {
    int levels = 1;
    if (!shellLoopControlLevels(vm, "continue", arg_count, args, &levels)) {
        return makeVoid();
    }
    gShellRuntime.continue_requested = true;
    gShellRuntime.continue_requested_levels = levels;
    shellLoopRequestContinueLevels(levels);
    shellUpdateStatus(0);
    return makeVoid();
}

#if defined(PSCAL_TARGET_IOS)
#define gShellAliases (*(SC()->has_private_tables ? &SC()->private_aliases : &gShellAliasTable))
#define gShellAliasCount (*(SC()->has_private_tables ? &SC()->private_alias_count : &gShellAliasTableCount))
#else
#define gShellAliases gShellAliasTable
#define gShellAliasCount gShellAliasTableCount
#endif

static bool shellWriteAllFd(int fd, const char *buf, size_t len) {
    if (fd < 0 || !buf) {
        return false;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static void shellFdVprintf(int fd, const char *fmt, va_list ap) {
    if (!fmt) {
        return;
    }
    char stack_buf[768];
    va_list ap2;
    va_copy(ap2, ap);
    int needed = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap2);
    va_end(ap2);
    if (needed < 0) {
        return;
    }
    if ((size_t)needed < sizeof(stack_buf)) {
        shellWriteAllFd(fd, stack_buf, (size_t)needed);
        return;
    }
    size_t cap = (size_t)needed + 1;
    char *heap = (char *)malloc(cap);
    if (!heap) {
        shellWriteAllFd(fd, stack_buf, strlen(stack_buf));
        return;
    }
    vsnprintf(heap, cap, fmt, ap);
    shellWriteAllFd(fd, heap, (size_t)needed);
    free(heap);
}

static void shellFdPrintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    shellFdVprintf(fd, fmt, ap);
    va_end(ap);
}

static void shellReportRecoverableError(VM *vm, bool with_location, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    char fixed[512];
    char *message = fixed;
    va_list measure;
    va_copy(measure, args);
    int needed = vsnprintf(fixed, sizeof(fixed), fmt, measure);
    va_end(measure);
    /* An expression can be any length. */
    if (needed >= (int)sizeof(fixed)) {
        char *grown = (char *)malloc((size_t)needed + 1);
        if (grown) {
            vsnprintf(grown, (size_t)needed + 1, fmt, args);
            message = grown;
        }
    }
    va_end(args);

    fflush(stdout); /* What came before it stays in front of it. */
    /* As bash's: the file and the line, and at a prompt the shell's name alone. */
    const char *script = NULL;
    int line = 0;
    if (with_location) {
        script = "exsh";
        if (!shellRuntimeIsInteractive()) {
            script = shellRuntimeCurrentSourceName();
            line = shellRuntimeCurrentCommandLine();
        }
    }

    if (script && line > 0) {
        shellFdPrintf(STDERR_FILENO, "%s: line %d: %s\n", script, line, message);
    } else if (script) {
        shellFdPrintf(STDERR_FILENO, "%s: %s\n", script, message);
    } else {
        shellFdPrintf(STDERR_FILENO, "%s\n", message);
    }
    if (message != fixed) {
        free(message);
    }

    if (vm) {
        vm->abort_requested = false;
    }
}

/* The parser asks: `time` is a keyword unless an alias comes first. */
bool shellRuntimeAliasExpands(const char *name) {
    return shellShoptOptionEnabled("expand_aliases") && shellFindAlias(name) != NULL;
}

static void shellFreeAlias(ShellAlias *alias) {
    if (!alias) {
        return;
    }
    free(alias->name);
    free(alias->value);
    alias->name = NULL;
    alias->value = NULL;
}

static ShellAlias *shellFindAlias(const char *name) {
    if (!name) {
        return NULL;
    }
    for (size_t i = 0; i < gShellAliasCount; ++i) {
        if (strcmp(gShellAliases[i].name, name) == 0) {
            return &gShellAliases[i];
        }
    }
    return NULL;
}

static void shellRemoveAliasAt(size_t index) {
    if (index >= gShellAliasCount) {
        return;
    }
    shellFreeAlias(&gShellAliases[index]);
    if (index + 1 < gShellAliasCount) {
        gShellAliases[index] = gShellAliases[gShellAliasCount - 1];
    }
    gShellAliasCount--;
    if (gShellAliasCount == 0) {
        free(gShellAliases);
        gShellAliases = NULL;
    }
}

static bool shellRemoveAlias(const char *name) {
    if (!name) {
        return false;
    }
    for (size_t i = 0; i < gShellAliasCount; ++i) {
        if (strcmp(gShellAliases[i].name, name) == 0) {
            shellRemoveAliasAt(i);
            return true;
        }
    }
    return false;
}

static void shellClearAliases(void) {
    for (size_t i = 0; i < gShellAliasCount; ++i) {
        shellFreeAlias(&gShellAliases[i]);
    }
    free(gShellAliases);
    gShellAliases = NULL;
    gShellAliasCount = 0;
}

static bool shellSetAlias(const char *name, const char *value) {
    if (!name || !value) {
        return false;
    }
    ShellAlias *existing = shellFindAlias(name);
    if (existing) {
        char *copy = strdup(value);
        if (!copy) {
            return false;
        }
        free(existing->value);
        existing->value = copy;
        return true;
    }
    ShellAlias *new_aliases = realloc(gShellAliases, sizeof(ShellAlias) * (gShellAliasCount + 1));
    if (!new_aliases) {
        return false;
    }
    gShellAliases = new_aliases;
    ShellAlias *alias = &gShellAliases[gShellAliasCount++];
    alias->name = strdup(name);
    alias->value = strdup(value);
    if (!alias->name || !alias->value) {
        free(alias->name);
        free(alias->value);
        gShellAliasCount--;
        return false;
    }
    return true;
}

/* The usage is bash's own line where exsh has all that it names, for scripts and people that know it. A wrong option
 * prints it. */
typedef struct {
    const char *name;
    const char *other_name;
    const char *summary;
    const char *usage;
    const char *detail;
} ShellHelpTopic;

static const ShellHelpTopic kShellHelpTopics[] = {
    {":", NULL, "Do nothing, and succeed.", ": [arg ...]",
     "Its arguments are still expanded: `: ${NAME:=value}` gives NAME a default."},
    {"[[", NULL, "Test a condition by the shell's own rules.", "[[ expression ]]",
     "Words are not split and not matched against files, so variables need no quotes.\n"
     "== and != compare with a pattern, =~ with a regular expression, whose groups\n"
     "BASH_REMATCH then holds. && || ! and ( ) join conditions."},
    {"((", NULL, "Calculate.", "(( expression ))",
     "Succeeds when the result is not 0. `let` does the same with a word."},
    {"{", NULL, "Group commands.", "{ COMMANDS ; }",
     "They run in the shell itself, and a redirection behind the } is for all of them."},
    {"alias", NULL, "Give a command another name, or print these names.", "alias [-p] [name[=value] ... ]",
     "NAME=VALUE defines one and NAME alone prints it. With -p, or without a name, all\n"
     "are printed in a form that the shell can read again."},
    {"bg", NULL, "Let a stopped job go on in the background.", "bg [job_spec ...]",
     "JOB_SPEC is %N, %NAME for how its command begins, %?TEXT for what is in it, %+ for\n"
     "the current job or %- for the one before. Without one it is the current job."},
    {"bind", NULL, "Remember readline settings.", "bind [-p] ['set name value' ...]",
     "The keys of exsh's line editor are fixed. The settings are kept, and -p prints them,\n"
     "so that a start-up file written for bash does no harm."},
    {"break", NULL, "Leave a loop.", "break [n]", "With N, that many loops, from the inside out."},
    {"builtin", NULL, "Run a command of the shell or a routine of the VM.", "builtin [shell-builtin [arg ...]]",
     "A command of the shell runs even if a function has its name. Any routine of the VM\n"
     "can be called too, and what it returns is printed: `builtin upcase a`. Arguments are\n"
     "texts; int:5, real:2.5, bool:true, str:5 and nil: say what else one is."},
    {"caller", NULL, "Show where the running function was called.", "caller [expr]",
     "Prints the line and the file. With a number, prints the line, the function and the\n"
     "file of the call that many levels further out, and fails when there is none."},
    {"case", NULL, "Choose commands by patterns.", "case WORD in [PATTERN [| PATTERN]...) COMMANDS ;;]... esac",
     "The first PATTERN that WORD matches decides. ;& goes on with the commands of the next one,\n"
     "and ;;& looks at the patterns behind it as well."},
    {"cd", NULL, "Change the current directory.", "cd [-L|[-P [-e]]] [dir]",
     "Without DIR goes to $HOME, and `cd -` goes back to $OLDPWD. -P takes the path without\n"
     "its symbolic links, which `set -P` makes the rule. A DIR that doesn't begin with / or .\n"
     "is looked for in the folders of $CDPATH too."},
    {"command", NULL, "Run what a function hides, or say what a name is.", "command [-pVv] command [arg ...]",
     "-v prints what would run, -V says it in words, and -p looks in the standard\n"
     "directories instead of PATH. exsh also has -a: everything of that name."},
    {"continue", NULL, "Go on with a loop's next round.", "continue [n]", "With N, of the loop that many levels out."},
    {"declare", "typeset", "Declare variables, or print them.",
     "declare [-aAfFgiIlnrtux] [name[=value] ...] or declare -p [-aAfFilnrtux] [name ...]",
     "-a is an array, -A one whose keys are texts, -i calculates each value, -l and -u\n"
     "change letters to small and to capital ones, -r protects, -x exports; + instead of -\n"
     "takes that back. Inside a function the variable is the function's own, unless -g is\n"
     "given, and -I has it begin with the value that it hides. -n makes NAME another name for\n"
     "the variable that its value names. -p prints declarations that the shell can read again,\n"
     "-f functions and -F only their names."},
    {"dirs", NULL, "Print the directory stack, the newest entry first.", 
     "dirs [-clpv] [+N] [-N]",
     "pushd adds to it and popd takes from it. -p prints one a line, -v with its number, -l\n"
     "with the whole of what ~ stands for, and -c empties the stack. +N is the entry N from\n"
     "the left, which is 0, and -N from the right."},
    {"disown", NULL, "Forget jobs.", "disown [-h] [-ar] [jobspec ... | pid ...]",
     "jobs, fg, bg and wait then don't know them. -a means all, -r those that run, and -h\n"
     "leaves them in the list. Without any of these it is the current job."},
    {"echo", NULL, "Print arguments.", "echo [-neE] [arg ...]",
     "-n leaves out the newline. -e reads escapes such as \\n, \\t, \\0101 and \\u00e9; -E\n"
     "doesn't, which is the rule unless `shopt -s xpg_echo` is on."},
    {"enable", NULL, "Switch commands of the shell on and off, or list them.", "enable [-a] [-nps] [name ...]",
     "-n switches NAME off, so that the program of that name in PATH runs. Without a name,\n"
     "prints the commands that are on, with -n those that are off, with -a both, and with -s\n"
     "only those that POSIX calls special."},
    {"eval", NULL, "Run arguments as a command.", "eval [arg ...]",
     "They are joined with blanks and read as a line of the script, with all expansions."},
    {"exec", NULL, "Replace the shell by a command, or redirect the shell.",
     "exec [-cl] [-a name] [command [argument ...]] [redirection ...]",
     "Without a command the redirections stay: `exec 3< file`. -a gives the command another\n"
     "name, -l puts a dash in front of it, as for a login, -c starts it with an empty\n"
     "environment."},
    {"exit", NULL, "Leave the shell.", "exit [n]",
     "The status is N, or that of the last command. A trap on EXIT runs first."},
    {"export", NULL, "Pass variables on to commands, or list those.",
     "export [-fn] [name[=value] ...] or export -p",
     "-n takes that back. -f means functions, for a script that exsh or bash runs. Arrays stay\n"
     "in the shell."},
    {"false", NULL, "Fail.", "false", "The status is 1."},
    {"fg", NULL, "Bring a job to the front.", "fg [job_spec]",
     "JOB_SPEC is %N, %NAME for how its command begins, %?TEXT for what is in it, %+ for\n"
     "the current job or %- for the one before. Without one it is the current job."},
    {"finger", NULL, "Describe an account.", "finger [user]",
     "Login, name, home directory and shell; without USER, your own."},
    {"getopts", NULL, "Read a script's options, one with each call.", "getopts optstring name [arg ...]",
     "OPTSTRING has the letters, with a colon behind each that takes an argument. The next\n"
     "letter goes into NAME and its argument into OPTARG; at the end the status is 1 and\n"
     "OPTIND the number of the first word that is no option. With a colon in front of\n"
     "OPTSTRING mistakes are the script's to report: NAME is ? or : and OPTARG the letter."},
    {"for", NULL, "Run commands for each word.",
     "for NAME [in WORDS ... ] ; do COMMANDS; done",
     "Without `in` the words are $1, $2 and so on. for (( START; TEST; STEP )) counts as C does."},
    {"hash", NULL, "Show or forget where commands were found.", 
     "hash [-lr] [-p pathname] [-dt] [name ...]",
     "NAME is looked up and remembered. -p says where it is, -t prints its place, -d forgets\n"
     "it and -r all of them. -l prints them in a form that the shell can read again."},
    {"help", NULL, "Describe the shell's commands.", "help [-dlms] [pattern ...]",
     "PATTERN is a name, the beginning of one, or a pattern such as 'sh*'. -l lists them all.\n"
     "-d prints one line about each, -s how it is called, and -m lays it out as a manual page."},
    {"history", NULL, "Print or change the history.",
     "history [-c] [-d offset] [n] or history -anrw [filename] or history -ps arg [arg...]",
     "With N, prints the last N entries. -c forgets all of them, -d the one of that number\n"
     "(from the end if it is negative) or a range such as 3-5. -w writes the history to the\n"
     "file, -a adds this session's new entries to it, -r reads all of it and -n what is new\n"
     "in it; the file is $HISTFILE unless you name one. -s stores the arguments as one\n"
     "entry, -p prints what history expansion makes of them."},
    {"if", NULL, "Run commands if others succeed.",
     "if COMMANDS; then COMMANDS; [ elif COMMANDS; then COMMANDS; ]... [ else COMMANDS; ] fi", NULL},
    {"jobs", NULL, "List the jobs.", "jobs [-lnprs] [jobspec ...] or jobs -x command [args]",
     "-l adds their process numbers and -p prints nothing else, -r shows those that run, -s\n"
     "those that are stopped, -n what has changed since the last list. -x runs a command\n"
     "in which each %N is replaced by the process number of that job."},
    {"kill", NULL, "Send a signal to processes or jobs.",
     "kill [-s sigspec | -n signum | -sigspec] pid | jobspec ... or kill -l [sigspec]",
     "It is TERM unless you name another or give its number. A process number below 0 means a\n"
     "whole group. -l lists the signals, or gives the number of a name and the name of a\n"
     "number."},
    {"let", NULL, "Calculate.", "let arg [arg ...]",
     "Each argument is an expression, as between (( and )). The status is 0 if the last one\n"
     "isn't zero."},
    {"local", NULL, "Give a function a variable of its own.", "local [option] name[=value] ...",
     "The functions that it calls see it too. The options are those of declare. `local -`\n"
     "keeps what `set` changes to the function."},
    {"logout", NULL, "Leave a login shell.", "logout [n]", "As exit does; any other shell refuses it."},
    {"mapfile", "readarray", "Read lines into an array.",
     "mapfile [-d delim] [-n count] [-O origin] [-s count] [-t] [-u fd] [-C callback] [-c quantum] [array]",
     "The array is MAPFILE unless you name one. -t leaves out the newlines, -d ends lines at\n"
     "another character, -s skips lines, -n takes only so many, -O starts at that index and\n"
     "keeps what the array has, -u reads a descriptor. -C runs a command with an index and a\n"
     "line, once for every 5000 lines or for as many as -c says."},
    {"popd", NULL, "Go back to the directory that pushd left.", "popd [-n] [+N | -N]",
     "Takes the newest entry off the directory stack, or the one of that number, and prints the\n"
     "others. -n stays where the shell is."},
    {"printf", NULL, "Print by a format.", "printf [-v var] format [arguments]",
     "The format is that of C and is used again while there are arguments. %b reads the\n"
     "escapes in its argument, %q quotes it for the shell, and 'a as a number is the code of\n"
     "that character. %(FORMAT)T prints a time given in seconds as date does; -1 is now. -v puts\n"
     "the text into VAR."},
    {"pushd", NULL, "Go to a directory and remember this one.", 
     "pushd [-n] [+N | -N | dir]",
     "Without DIR, swaps the two newest entries of the directory stack. +N and -N turn it until\n"
     "that entry is the first. -n stays where the shell is. popd goes back."},
    {"pwd", NULL, "Print the current directory.", "pwd [-LP]",
     "-P prints it without symbolic links, which `set -P` makes the rule."},
    {"read", NULL, "Read a line into variables.",
     "read [-ers] [-a array] [-d delim] [-i text] [-n nchars] [-N nchars] [-p prompt] [-t timeout] [-u fd] [name ...]",
     "Each NAME gets a word and the last one the rest; without a name, REPLY gets the line.\n"
     "-r keeps backslashes, -a puts the words into an array, -d ends at another character,\n"
     "-n after so many characters, -N not before. -p prints a prompt at a terminal, -s\n"
     "doesn't show what is typed, -t gives up after so many seconds, with a status above\n"
     "128, -u reads a descriptor. -e and -i are taken without effect."},
    {"readonly", NULL, "Protect variables, or print those that are.",
     "readonly [-aAf] [name[=value] ...] or readonly -p",
     "Nothing changes or removes them as long as the shell runs. -f means functions."},
    {"return", NULL, "Leave a function, or a file that source runs.", "return [n]",
     "The status is N, or that of the last command."},
    {"select", NULL, "Let the user choose from a menu.", "select NAME [in WORDS ... ;] do COMMANDS; done",
     "Prints the words with numbers and the prompt $PS3, and reads a line into REPLY. NAME is the\n"
     "word of that number, or empty. It goes on until `break` or the end of the input."},
    {"set", NULL, "Set the shell's options and the positional parameters.",
     "set [-abefhkmnptuvxBCEHPT] [-o option-name] [--] [-] [arg ...]",
     "-e ends the script when a command fails, -u when a variable has no value, -x prints\n"
     "each command before it runs, -f leaves patterns alone, -C keeps > from overwriting a\n"
     "file, -a exports every variable, -P leaves out symbolic links, -n runs nothing, and\n"
     "-o pipefail makes a pipeline fail with any of its commands. + instead of - switches\n"
     "off, and `set -o` lists them all. ARGs become $1, $2 and so on; `set --` removes\n"
     "those. Without anything, prints the variables."},
    {"setenv", NULL, "Set and export a variable, as in csh.", "setenv [name [value]]",
     "Without a name prints the environment."},
    {"shift", NULL, "Drop the first positional parameters.", "shift [n]", "One, or N: $2 becomes $1 and so on."},
    {"shopt", NULL, "Set the shell's further options.", "shopt [-pqsu] [-o] [optname ...]",
     "-s switches on and -u off. Without a name lists them, with -p as commands. -q prints\n"
     "nothing, so that only the status says whether they are on. -o means `set -o`'s."},
    {"source", ".", "Run a file in this shell.", "source filename [arguments]",
     "Its variables and functions stay. A name without a slash is looked for in PATH. The\n"
     "arguments are its $1, $2 and so on."},
    {"stdioinfo", NULL, "Show where input and output go.", "stdioinfo",
     "The descriptors, which of them are terminals and, in the apps, the tab's session."},
    {"test", "[", "Test a condition.", "test [expr]",
     "-e -f -d -r -w -x -s FILE, F1 -nt F2, -n and -z TEXT, A = B, A != B, A -eq B (-ne -lt\n"
     "-le -gt -ge), -v NAME; ! means not, -a and, -o or. [ wants a ] at the end."},
    {"ThreadGetResult", NULL, "Take what a routine on a thread returned.", "ThreadGetResult thread",
     "Call it through builtin, as the others: `builtin ThreadGetResult \"$tid\"`."},
    {"ThreadGetStatus", NULL, "Say whether a routine on a thread succeeded.", "ThreadGetStatus thread", NULL},
    {"ThreadSpawnBuiltin", NULL, "Run a routine of the PSCAL VM on a thread.", "ThreadSpawnBuiltin name [arg ...]",
     "The result is the thread's number: `tid=$(builtin ThreadSpawnBuiltin delay int:100)`."},
    {"times", NULL, "Print the time used.", "times",
     "User and system time, first those of the shell, then those of its commands."},
    {"trap", NULL, "Run a command when a signal comes.", "trap [-lp] [[arg] signal_spec ...]",
     "A signal is a name or a number. EXIT means the end of the shell, ERR a command that\n"
     "fails, DEBUG each command and RETURN the end of a function. An empty ARG ignores the\n"
     "signal; - or a signal alone gives back its usual effect. Without arguments, or with\n"
     "-p, prints the traps. -l lists the signals."},
    {"true", NULL, "Succeed.", "true", "The status is 0."},
    {"type", NULL, "Say what a name would run.", "type [-afptP] name [name ...]",
     "-t says it in one word: alias, keyword, function, builtin or file. -a shows everything\n"
     "of that name, -p the file that would run, -P the one in PATH whatever else there is;\n"
     "-f leaves out functions."},
    {"ulimit", NULL, "Show or set limits.", "ulimit [-SHabcdefiklmnpqrstuvxPRT] [limit]",
     "-a lists them with their letters. Without a letter it is -f, how large a file may get.\n"
     "LIMIT is a number, soft, hard or unlimited. -S and -H mean only the soft or the hard\n"
     "limit."},
    {"umask", NULL, "Show or set what new files don't allow.", "umask [-p] [-S] [mode]",
     "MODE is a number such as 022, or says what is allowed: u=rwx,go=rx. -S prints it that\n"
     "way, -p as a command."},
    {"until", NULL, "Repeat commands until others succeed.", "until COMMANDS; do COMMANDS-2; done", NULL},
    {"unalias", NULL, "Remove aliases.", "unalias [-a] name [name ...]", "-a removes them all."},
    {"unset", NULL, "Remove variables, elements and functions.", "unset [-f] [-v] [-n] [name ...]",
     "NAME is a variable or else a function; -v and -f say which. 'NAME[KEY]' is an element."},
    {"unsetenv", NULL, "Remove variables, as in csh.", "unsetenv name [name ...]", NULL},
    {"wait", NULL, "Wait for background commands.", "wait [-fn] [-p var] [id ...]",
     "ID is a process number or a job; without one it is all of them. The status is that of\n"
     "the last ID. -n waits for the next one that ends and -p puts its number into VAR. -f\n"
     "goes on waiting when a job only stops."},
    {"while", NULL, "Repeat commands as long as others succeed.", "while COMMANDS; do COMMANDS-2; done", NULL},
    {"WaitForThread", NULL, "Wait for a thread.", "WaitForThread thread",
     "The status is 0 if the routine that ran there succeeded."},
#if defined(PSCAL_TARGET_IOS)
    {"lps", "ps", "List what runs in the app.", "lps", NULL},
    {"ps-threads", NULL, "List the PSCAL VM's worker threads, as JSON.", "ps-threads", NULL},
    {"smallclue-help", NULL, "List the app's own tools, or describe one.", "smallclue-help [name]", NULL},
    {"which", NULL, "Say what a name would run.", "which [-asp] name ...",
     "-a shows everything of that name, -s only gives the status, -p looks in the standard\n"
     "directories instead of PATH."},
#endif
#if defined(PSCAL_TAB_TITLE_SUPPORT)
    {"tabname", "tname", "Give this tab a title.", "tabname title", NULL},
    {"tscommand", "tabscommand", "Set the command that this tab starts with.", "tscommand command", NULL},
#endif
};

static const ShellHelpTopic *shellHelpFindTopic(const char *name) {
    for (size_t i = 0; name && i < sizeof(kShellHelpTopics) / sizeof(kShellHelpTopics[0]); ++i) {
        const ShellHelpTopic *topic = &kShellHelpTopics[i];
        if (strcasecmp(name, topic->name) == 0 || (topic->other_name && strcasecmp(name, topic->other_name) == 0)) {
            return topic;
        }
    }
    return NULL;
}

#if defined(PSCAL_TARGET_IOS)
/* PSCAL's own programs are commands of the shell here, and describe themselves. */
#define SHELL_HELP_PROGRAM(name, other, summary, usage) {name, other, summary, usage, "`" name " --help' lists its options."}
static const ShellHelpTopic kShellHelpPrograms[] = {
    SHELL_HELP_PROGRAM("aether", NULL, "Compile a program in Aether and run it.",
                       "aether [options] program.aether [arguments...]"),
    SHELL_HELP_PROGRAM("clike", NULL, "Compile a CLike program and run it.", "clike [options] program.cl [arguments...]"),
    SHELL_HELP_PROGRAM("exsh", "sh", "Run a script, or the commands given, in a shell of its own.",
                       "exsh [options] [script [arguments...] | -c 'commands' [name [arguments...]]]"),
    SHELL_HELP_PROGRAM("bash", NULL, "Run a script, or the commands given, in a shell of its own: this shell, which runs bash's scripts.",
                       "bash [options] [script [arguments...] | -c 'commands' [name [arguments...]]]"),
    SHELL_HELP_PROGRAM("pascal", NULL, "Compile a Pascal program and run it.",
                       "pascal [options] program.pas [arguments...]"),
    SHELL_HELP_PROGRAM("rea", NULL, "Compile a program in Rea and run it.", "rea [options] program.rea [arguments...]"),
    SHELL_HELP_PROGRAM("pscalvm", NULL, "Run a bytecode file.", "pscalvm [options] program.bc [arguments...]"),
    SHELL_HELP_PROGRAM("pscaljson2bc", NULL, "Make bytecode of a program's syntax tree in JSON.",
                       "pscaljson2bc [options] [program.json]"),
#ifdef BUILD_PSCALD
    SHELL_HELP_PROGRAM("pscald", NULL, "Print the instructions of a bytecode file.", "pscald [options] program.bc"),
    SHELL_HELP_PROGRAM("pscalasm", NULL, "Make a bytecode file of the text that pscald writes.",
                       "pscalasm program.asm program.bc"),
#endif
};
#undef SHELL_HELP_PROGRAM

static const ShellHelpTopic *shellHelpFindProgram(const char *name) {
    for (size_t i = 0; i < sizeof(kShellHelpPrograms) / sizeof(kShellHelpPrograms[0]); ++i) {
        const ShellHelpTopic *topic = &kShellHelpPrograms[i];
        if (strcasecmp(name, topic->name) == 0 || (topic->other_name && strcasecmp(name, topic->other_name) == 0)) {
            return topic;
        }
    }
    return NULL;
}
#endif

/* What stands behind the command's name in its usage line, from the blank on. */
static const char *shellHelpUsageOf(const char *command) {
    const ShellHelpTopic *topic = shellHelpFindTopic(command);
    return topic ? strchr(topic->usage, ' ') : NULL;
}

/* As wide as the window, and at most 79 columns: a phone has far fewer. */
static void shellHelpPrintText(const char *text);

static int shellHelpWidth(void) {
    struct winsize size;
#if defined(PSCAL_TARGET_IOS)
    const bool known = vprocIoctlShim(STDOUT_FILENO, TIOCGWINSZ, &size) == 0;
#else
    const bool known = ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0;
#endif
    return known && size.ws_col > 20 && size.ws_col < 80 ? size.ws_col - 1 : 79;
}

/* Fills the lines anew. An empty line in the text stays, and so does a line that begins with a blank. */
static void shellHelpPrintIndented(const char *text, int indent) {
    const int width = shellHelpWidth() - indent;
    int column = 0;
    bool stays = false;
    printf("%*s", indent, "");
    while (*text) {
        if (*text == '\n') {
            if (stays || text[1] == '\n' || text[1] == ' ') {
                printf("%s%*s", text[1] == '\n' ? "\n\n" : "\n", indent, "");
                column = 0;
                stays = false;
            }
            text += text[1] == '\n' ? 2 : 1;
        }
        const size_t blanks = column == 0 ? strspn(text, " ") : 0;
        stays = stays || blanks > 0;
        column += printf("%.*s", (int)blanks, text);
        text += strspn(text, " ");
        const size_t length = strcspn(text, " \n");
        if (length == 0) {
            continue;
        }
        if (column > (int)blanks && column + 1 + (int)length > width) {
            printf("\n%*s", indent, "");
            column = 0;
        } else if (column > (int)blanks) {
            putchar(' ');
            column++;
        }
        column += printf("%.*s", (int)length, text);
        text += length;
        if (*text == ' ' && text[1] == ' ') {
            const size_t gap = strspn(text, " ") - 1; /* between the columns of a table */
            column += printf("%.*s", (int)gap, text);
            text += gap;
        }
    }
    putchar('\n');
}

static void shellHelpPrintOverview(void) {
    shellHelpPrintText("exsh is PSCAL's shell. It runs scripts written for bash, and routines of the PSCAL VM.\n\n"
                       "  help -l      lists the shell's own commands\n"
                       "  help NAME    describes one of them\n"
                       "  exsh --help  lists the options of exsh itself\n\n"
                       "~/.exshrc is read at the start of an interactive shell: the place for aliases, "
                       "functions and PS1. Tab completes a name, the arrow keys go through the history and "
                       "Ctrl-R searches it.\n\n"
                       "Compiled scripts are kept in ~/.pscal/bc_cache. `exsh --no-cache` does without, and "
                       "`exsh --prune-cache` removes those whose script is gone.\n\n"
                       "The manual also says what bash has and exsh doesn't:\n"
#if defined(PSCAL_TARGET_IOS)
                       "  ~/Docs/exsh_overview.md\n"
#else
                       "  https://github.com/emkey1/exsh/blob/main/docs/exsh_overview.md\n"
#endif
                       "Mistakes and wishes:\n"
                       "  https://github.com/emkey1/pscal/issues");
}

/* NAME, or NAME (OTHER NAME); gives its length. */
static void shellHelpPrintText(const char *text) {
    shellHelpPrintIndented(text, 0);
}

static int shellHelpTitle(const ShellHelpTopic *topic, char title[64]) {
    return topic->other_name ? snprintf(title, 64, "%s (%s)", topic->name, topic->other_name)
                             : snprintf(title, 64, "%s", topic->name);
}

static void shellHelpPrintCatalog(void) {
    const size_t count = sizeof(kShellHelpTopics) / sizeof(kShellHelpTopics[0]);
    char title[64];
    int width = 0;
    for (size_t i = 0; i < count; ++i) {
        const int length = shellHelpTitle(&kShellHelpTopics[i], title);
        width = length > width ? length : width;
    }
    for (size_t i = 0; i < count; ++i) {
        (void)shellHelpTitle(&kShellHelpTopics[i], title);
        printf("%-*s  %s\n", width, title, kShellHelpTopics[i].summary);
    }
}

/* All of it, or with -d and -s only that line. */
static void shellHelpPrintTopic(const ShellHelpTopic *topic, int form) {
    char title[64];
    (void)shellHelpTitle(topic, title);
    if (form == 'm') {
        printf("NAME\n    %s - %s\n\nSYNOPSIS\n", title, topic->summary);
        shellHelpPrintIndented(topic->usage, 4);
        printf("\nDESCRIPTION\n");
        shellHelpPrintIndented(topic->summary, 4);
        if (topic->detail) {
            putchar('\n');
            shellHelpPrintIndented(topic->detail, 4);
        }
        printf("\nSEE ALSO\n    exsh(1)\n");
        return;
    }
    if (form != 's') {
        printf("%s - %s\n", title, topic->summary);
    }
    if (form == 's') {
        printf("%s\n", topic->usage);
    } else if (!form) {
        char usage[256];
        snprintf(usage, sizeof(usage), "Usage: %s", topic->usage);
        shellHelpPrintText(usage);
    }
    if (!form && topic->detail) {
        putchar('\n');
        shellHelpPrintText(topic->detail);
    }
}

/* Those that a pattern matches, or that begin with a word that isn't one. */
static bool shellHelpPrintMatches(const char *wanted, int form) {
    const bool is_pattern = strpbrk(wanted, "*?[") != NULL;
    size_t found = 0;
    for (size_t i = 0; *wanted && i < sizeof(kShellHelpTopics) / sizeof(kShellHelpTopics[0]); ++i) {
        const ShellHelpTopic *topic = &kShellHelpTopics[i];
        if (is_pattern ? shellPatternMatch(wanted, topic->name) != 0
                       : strncmp(wanted, topic->name, strlen(wanted)) != 0) {
            continue;
        }
        if (found++ > 0 && !form) {
            putchar('\n');
        }
        shellHelpPrintTopic(topic, form);
    }
    return found > 0;
}

#if defined(PSCAL_TARGET_IOS)
static void shellHelpPrintSmallclueAppletTopic(const SmallclueApplet *applet) {
    if (!applet || !applet->name || !*applet->name) {
        return;
    }
    printf("%s - %s\n",
           applet->name,
           (applet->description && *applet->description) ? applet->description : "smallclue applet");
    const char *usage = smallclueLookupAppletUsage(applet->name);
    if (usage && *usage) {
        printf("Usage: %s\n", usage);
    } else {
        printf("Usage: smallclue-help %s\n", applet->name);
    }
}
#endif

Value vmBuiltinShellHelp(VM *vm, int arg_count, Value *args) {
    ShellOptions options = {.vm = vm, .name = "help", .letters = "dlms", .arg_count = arg_count, .args = args};
    int form = 0;
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        form = letter;
    }
    if (letter < 0) {
        return makeVoid();
    }
    if (form == 'l') {
        shellHelpPrintCatalog();
    } else if (options.index >= arg_count) {
        shellHelpPrintOverview();
    }
    bool ok = true;
    for (int i = options.index; form != 'l' && i < arg_count; ++i) {
        const char *word = shellWordAt(arg_count, args, i);
        const char *name = word ? word : "";
        const ShellHelpTopic *topic = shellHelpFindTopic(name);
#if defined(PSCAL_TARGET_IOS)
        topic = topic ? topic : shellHelpFindProgram(name);
#endif
        if (i > options.index && !form) {
            putchar('\n');
        }
        if (topic) {
            shellHelpPrintTopic(topic, form);
            continue;
        }
#if defined(PSCAL_TARGET_IOS)
        const SmallclueApplet *applet = smallclueFindApplet(name);
        applet = applet ? applet : smallclueFindApplet(shellBuiltinCanonicalName(name));
        if (applet) {
            shellHelpPrintSmallclueAppletTopic(applet);
            continue;
        }
#endif
        if (shellHelpPrintMatches(name, form)) {
            continue;
        }
        shellReportRecoverableError(vm, true, "help: no help topics match `%s'; `help -l' lists them", name);
        ok = false;
    }
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

static void shellPrintAlias(const ShellAlias *alias) {
    shellPrintAliasDefinition(alias->name, alias->value, true);
}

static int shellCompareAliasNames(const void *lhs, const void *rhs) {
    const ShellAlias *left = *(const ShellAlias *const *)lhs;
    const ShellAlias *right = *(const ShellAlias *const *)rhs;
    return strcmp(left->name, right->name);
}

static void shellPrintAllAliases(void) {
    size_t count = gShellAliasCount;
    if (count == 0) {
        return;
    }
    const ShellAlias **sorted = (const ShellAlias **)malloc(count * sizeof(*sorted));
    if (sorted) {
        for (size_t i = 0; i < count; ++i) {
            sorted[i] = &gShellAliases[i];
        }
        qsort(sorted, count, sizeof(*sorted), shellCompareAliasNames);
        for (size_t i = 0; i < count; ++i) {
            shellPrintAlias(sorted[i]);
        }
        free(sorted);
    } else {
        for (size_t i = 0; i < count; ++i) {
            shellPrintAlias(&gShellAliases[i]);
        }
    }
}

Value vmBuiltinShellAlias(VM *vm, int arg_count, Value *args) {
    bool list_all = false;
    ShellOptions options = {.vm = vm, .name = "alias", .letters = "p", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        list_all = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int first_name = options.index;
    if (list_all || first_name >= arg_count) {
        shellPrintAllAliases();
        shellUpdateStatus(0);
        return makeVoid();
    }
    bool ok = true;
    for (int i = first_name; i < arg_count; ++i) {
        if (VALUE_TYPE(args[i]) != TYPE_STRING || !AS_STRING(args[i])) {
            runtimeError(vm, "alias: expected name=value");
            shellUpdateStatus(1);
            return makeVoid();
        }
        const char *assignment = AS_STRING(args[i]);
        const char *eq = strchr(assignment, '=');
        if (!eq || eq == assignment) {
            /* Not a definition, so a question: print this one if there is one. */
            const ShellAlias *found = shellFindAlias(assignment);
            if (found) {
                shellPrintAlias(found);
            } else {
                shellReportRecoverableError(vm, true, "alias: %s: not found", assignment);
                ok = false;
            }
            continue;
        }
        size_t name_len = (size_t)(eq - assignment);
        char *name = strndup(assignment, name_len);
        const char *value = eq + 1;
        if (!name) {
            runtimeError(vm, "alias: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        if (strpbrk(name, " \t\n$/\"'`;|&<>()\\")) {
            shellReportRecoverableError(vm, true, "alias: `%s': invalid alias name", name);
            free(name);
            ok = false;
            continue;
        }
        if (!shellSetAlias(name, value)) {
            free(name);
            runtimeError(vm, "alias: failed to store alias");
            shellUpdateStatus(1);
            return makeVoid();
        }
        free(name);
    }
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellUnalias(VM *vm, int arg_count, Value *args) {
    bool clear_all = false;
    ShellOptions options = {.vm = vm, .name = "unalias", .letters = "a", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        clear_all = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    if (clear_all) {
        shellClearAliases();
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (options.index >= arg_count) {
        shellUsage(vm, "unalias");
        return makeVoid();
    }

    bool ok = true;
    for (int index = options.index; index < arg_count; ++index) {
        const char *word = shellWordAt(arg_count, args, index);
        const char *name = word ? word : "";
        if (!shellRemoveAlias(name)) {
            shellReportRecoverableError(vm, true, "unalias: %s: not found", name);
            ok = false;
        }
    }

    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

/* An entry of the list the three arrays show: the frames, then the script under them. */
static bool shellCallStackEntry(size_t index, const char **function, const char **source, int *line) {
    const ShellCallFrame *frame = shellRuntimeCallFrameAtDepth(index);
    if (frame) {
        *function = frame->function;
        *source = frame->source;
        *line = frame->line;
        return true;
    }
    if (index == shellRuntimeCallStackDepth() && gShellScriptName) {
        *function = "main";
        *source = gShellScriptName;
        *line = 0;
        return true;
    }
    return false;
}

/* A line and a file for no operand; a line, a name and a file for how far out to look. So at the
 * top of a script it is `0 NULL`, and nothing at all in a -c string or at a prompt. */
Value vmBuiltinShellCaller(VM *vm, int arg_count, Value *args) {
    int first = 0;
    if (!shellSkipOptions(vm, "caller", arg_count, args, &first)) {
        return makeVoid();
    }
    bool has_depth = arg_count > first;
    long depth = 0;
    if (has_depth) {
        const char *text = shellWordAt(arg_count, args, first);
        if (!text || !shellParseLong(text, &depth)) {
            shellReportRecoverableError(vm, true, "caller: %s: invalid number", text ? text : "");
            shellUsage(vm, "caller");
            return makeVoid();
        }
    }

    const char *function = NULL;
    const char *source = NULL;
    int line = 0;
    if (depth < 0 || !shellCallStackEntry((size_t)depth, &function, &source, &line)) {
        shellUpdateStatus(1);
        return makeVoid();
    }
    const char *outer_function = NULL;
    const char *outer_source = NULL;
    int outer_line = 0;
    bool outer = shellCallStackEntry((size_t)depth + 1, &outer_function, &outer_source, &outer_line);
    if (!has_depth) {
        printf("%d %s\n", line, outer ? outer_source : "NULL");
    } else if (outer) {
        printf("%d %s %s\n", line, outer_function, outer_source);
    } else {
        shellUpdateStatus(1);
        return makeVoid();
    }

    shellUpdateStatus(0);
    return makeVoid();
}

/* A -d position: 1 is the oldest entry as `history` numbers them, -1 the newest. */
static bool shellHistoryParsePosition(const char *text, size_t *out_index) {
    if (!text || !*text) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long long value = strtoll(text, &end, 10);
    if (errno != 0 || !end || *end != '\0' || end == text) {
        return false;
    }
    long long count = (long long)gShellHistory.count;
    long long index;
    if (value < 0) {
        index = count + value;
    } else {
        index = value - 1 - (long long)gShellHistory.dropped;
    }
    if (index < 0 || index >= count) {
        return false;
    }
    *out_index = (size_t)index;
    return true;
}

static bool shellHistoryIsNumber(const char *text) {
    if (!text || !*text) {
        return false;
    }
    const char *p = text;
    if (*p == '-' || *p == '+') {
        ++p;
    }
    if (!*p) {
        return false;
    }
    for (; *p; ++p) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

static int shellHistoryDelete(VM *vm, const char *arg) {
    /* start-end, either of which may count from the end: 2-4, -3--1. */
    const char *dash = strchr(arg[0] == '-' ? arg + 1 : arg, '-');
    if (dash) {
        size_t start_len = (size_t)(dash - arg);
        char *start_text = strndup(arg, start_len);
        size_t start = 0;
        size_t stop = 0;
        bool ok_start = start_text && shellHistoryParsePosition(start_text, &start);
        bool ok_stop = ok_start && shellHistoryParsePosition(dash + 1, &stop);
        if (!ok_start) {
            bool numeric = start_text && shellHistoryIsNumber(start_text);
            shellReportRecoverableError(vm, true, "history: %s: history position out of range",
                                        numeric ? start_text : arg);
            free(start_text);
            return 1;
        }
        free(start_text);
        if (!ok_stop || stop < start) {
            shellReportRecoverableError(vm, true, "history: %s: history position out of range",
                                        shellHistoryIsNumber(dash + 1) ? dash + 1 : arg);
            return 1;
        }
        for (size_t i = stop + 1; i > start; --i) {
            shellHistoryDeleteAt(i - 1);
        }
        return 0;
    }
    size_t index = 0;
    if (!shellHistoryParsePosition(arg, &index)) {
        shellReportRecoverableError(vm, true, "history: %s: history position out of range", arg);
        return 1;
    }
    shellHistoryDeleteAt(index);
    return 0;
}

static char *shellHistoryFileFor(VM *vm, const char *arg) {
    if (arg) {
        char *resolved = shellHistoryResolvePath(arg);
        return resolved ? resolved : strdup(arg);
    }
    char *value = shellLookupParameterValue("HISTFILE", strlen("HISTFILE"));
    if (!value || !*value) {
        free(value);
        shellReportRecoverableError(vm, true, "history: HISTFILE: parameter null or not set");
        return NULL;
    }
    char *resolved = shellHistoryResolvePath(value);
    free(value);
    return resolved;
}

/* The file's lines from `skip` on, as history entries. Returns how many lines it has. */
static bool shellHistoryWriteFile(const char *path, size_t from, bool append) {
    FILE *fp = fopen(path, append ? "a" : "w");
    if (!fp) {
        return false;
    }
    const bool with_time = shellHistoryKeepsTimes();
    for (size_t i = from; i < gShellHistory.count; ++i) {
        shellHistoryPutEntry(fp, i, with_time);
    }
    bool ok = fflush(fp) == 0;
    ok = fclose(fp) == 0 && ok;
    return ok;
}

/* `history` with HISTTIMEFORMAT: what stands before each line. */
static char *shellHistoryTimeText(const char *format, time_t when) {
    return when != 0 ? shellTimeText(format, when) : strdup("??");
}

/* bash's history builtin: list (all or the last n), -c, -d, -anrw [file], -s and -p. */
Value vmBuiltinShellHistory(VM *vm, int arg_count, Value *args) {
    bool opt_c = false, opt_a = false, opt_n = false, opt_r = false, opt_w = false;
    bool opt_s = false, opt_p = false;
    const char *delete_arg = NULL;
    ShellOptions options = {.vm = vm, .name = "history", .letters = "canrwspd:", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        switch (letter) {
            case 'c': opt_c = true; break;
            case 'a': opt_a = true; break;
            case 'n': opt_n = true; break;
            case 'r': opt_r = true; break;
            case 'w': opt_w = true; break;
            case 's': opt_s = true; break;
            case 'p': opt_p = true; break;
            default: delete_arg = options.value; break;
        }
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int index = options.index;
    const char *rest[2] = {NULL, NULL};
    int rest_count = arg_count - index;
    for (int i = 0; i < rest_count && i < 2; ++i) {
        Value v = args[index + i];
        rest[i] = (VALUE_TYPE(v) == TYPE_STRING && AS_STRING(v)) ? AS_STRING(v) : "";
    }
    if ((opt_a ? 1 : 0) + (opt_n ? 1 : 0) + (opt_r ? 1 : 0) + (opt_w ? 1 : 0) > 1) {
        shellReportRecoverableError(vm, true, "history: cannot use more than one of -anrw");
        shellUpdateStatus(1);
        return makeVoid();
    }
    /* At a prompt the line that ran -s or -p is the newest entry, and bash drops it. */
    bool drop_own_line = shellRuntimeIsInteractive() && gShellHistory.newest_is_prompt_line &&
                         gShellHistory.count > 0;

    if (opt_c) {
        shellHistoryClear();
        if (rest_count == 0) {
            shellUpdateStatus(0);
            return makeVoid();
        }
    }
    if (delete_arg) {
        shellUpdateStatus(shellHistoryDelete(vm, delete_arg));
        return makeVoid();
    }
    if (opt_s) {
        if (rest_count > 0) {
            if (drop_own_line) {
                shellHistoryDeleteAt(gShellHistory.count - 1);
            }
            size_t len = 0;
            for (int i = index; i < arg_count; ++i) {
                len += strlen(AS_STRING(args[i]) ? AS_STRING(args[i]) : "") + 1;
            }
            char *joined = (char *)malloc(len + 1);
            if (joined) {
                joined[0] = '\0';
                for (int i = index; i < arg_count; ++i) {
                    if (i > index) {
                        strcat(joined, " ");
                    }
                    strcat(joined, AS_STRING(args[i]) ? AS_STRING(args[i]) : "");
                }
                shellHistoryAddEntry(joined);
                free(joined);
            }
        }
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (opt_p) {
        if (rest_count == 0) {
            shellUpdateStatus(0);
            return makeVoid();
        }
        if (drop_own_line) {
            shellHistoryDeleteAt(gShellHistory.count - 1);
        }
        int status = 0;
        for (int i = index; i < arg_count; ++i) {
            const char *word = AS_STRING(args[i]) ? AS_STRING(args[i]) : "";
            char *expanded = NULL;
            char *bad = NULL;
            if (!shellRuntimeExpandHistoryReference(word, &expanded, NULL, &bad)) {
                shellReportRecoverableError(vm, true, "history: %s: history expansion failed", bad ? bad : word);
                free(bad);
                free(expanded);
                status = 1;
                break;
            }
            printf("%s\n", expanded ? expanded : word);
            free(expanded);
        }
        fflush(stdout);
        shellUpdateStatus(status);
        return makeVoid();
    }
    if (!opt_a && !opt_n && !opt_r && !opt_w) {
        size_t start = 0;
        if (rest_count > 1) {
            shellReportRecoverableError(vm, true, "history: too many arguments");
            shellUpdateStatus(1);
            return makeVoid();
        }
        if (rest_count == 1) {
            char *end = NULL;
            errno = 0;
            long long limit = strtoll(rest[0], &end, 10);
            if (!shellHistoryIsNumber(rest[0]) || errno != 0 || !end || *end != '\0') {
                shellReportRecoverableError(vm, true, "history: %s: numeric argument required", rest[0]);
                shellUpdateStatus(2);
                return makeVoid();
            }
            if (limit < 0) {
                limit = -limit;
            }
            if ((unsigned long long)limit < gShellHistory.count) {
                start = gShellHistory.count - (size_t)limit;
            }
        }
        char *format = shellSetVariableValue("HISTTIMEFORMAT");
        for (size_t i = start; i < gShellHistory.count; ++i) {
            char *when = format && *format ? shellHistoryTimeText(format, gShellHistory.times[i]) : NULL;
            printf("%5zu  %s%s\n", i + 1 + gShellHistory.dropped, when ? when : "", gShellHistory.entries[i]);
            free(when);
        }
        free(format);
        fflush(stdout);
        shellUpdateStatus(0);
        return makeVoid();
    }

    char *path = shellHistoryFileFor(vm, rest_count > 0 ? rest[0] : NULL);
    if (!path) {
        shellUpdateStatus(1);
        return makeVoid();
    }
    int status = 0;
    if (opt_a) {
        size_t new_lines = gShellHistory.session_lines;
        if (new_lines > gShellHistory.count) {
            new_lines = gShellHistory.count;
        }
        if (new_lines > 0) {
            if (!shellHistoryWriteFile(path, gShellHistory.count - new_lines, true)) {
                status = 1;
            } else {
                gShellHistory.lines_in_file += new_lines;
            }
        }
        gShellHistory.session_lines = 0;
    } else if (opt_w) {
        /* bash's counts stay as they are: a later -a still appends this session's lines. */
        if (!shellHistoryWriteFile(path, 0, false)) {
            status = 1;
        }
    } else {
        /* The file's line count is what a read reached; -n counts what it read as this
         * session's, so -a writes it back, as bash does. */
        size_t total = 0;
        size_t before = gShellHistory.lines_in_file;
        if (!shellHistoryReadFrom(path, opt_n ? before : 0, &total)) {
            status = 1;
            gShellHistory.lines_in_file = 0;
        } else {
            gShellHistory.lines_in_file = total;
            if (opt_n && total > before) {
                gShellHistory.session_lines += total - before;
            }
        }
    }
    if (status != 0) {
        shellReportRecoverableError(vm, true, "history: %s: %s", path, strerror(errno ? errno : EIO));
    }
    free(path);
    shellUpdateStatus(status);
    return makeVoid();
}

#if defined(PSCAL_TARGET_IOS)
static ShellJob *shellFindJobByPid(pid_t pid) {
    for (size_t i = 0; i < gShellJobCount; ++i) {
        ShellJob *job = &gShellJobs[i];
        if (!job->pids) {
            continue;
        }
        for (size_t j = 0; j < job->pid_count; ++j) {
            if (job->pids[j] == pid) {
                return job;
            }
        }
    }
    return NULL;
}

static const char *shellPsStateForEntry(const ShellJob *job, const VProcSnapshot *snap) {
    if (snap && snap->exited) {
        return "exited";
    }
    if (job && job->disowned) {
        return "disowned";
    }
    if ((snap && snap->stopped) || (job && job->stopped)) {
        return "stopped";
    }
    if (job && job->running) {
        return "running";
    }
    return "running";
}

static const char *shellPsCommandForEntry(const ShellJob *job, const VProcSnapshot *snap) {
    if (snap && snap->command[0]) {
        return snap->command;
    }
    const int shell_pid = vprocGetShellSelfPid();
    if (snap && snap->pid == shell_pid) {
        if (snap->comm[0]) {
            return snap->comm;
        }
        if (job && job->command && job->command[0]) {
            return job->command;
        }
        return "shell";
    }
    if (job && job->command && job->command[0]) {
        return job->command;
    }
    if (snap) {
        if (snap->comm[0]) {
            return snap->comm;
        }
        if (snap->command[0]) {
            return snap->command;
        }
    }
    return "task";
}

static void shellPsPrintLine(pid_t pid, pid_t pgid, const char *state, int utime_cs, int stime_cs, const char *command) {
    char pgid_buf[16];
    if (pgid > 0) {
        snprintf(pgid_buf, sizeof(pgid_buf), "%d", (int)pgid);
    } else {
        snprintf(pgid_buf, sizeof(pgid_buf), "-");
    }
    double utime_s = 0.0, stime_s = 0.0;
    vprocFormatCpuTimes(utime_cs, stime_cs, &utime_s, &stime_s);
    printf("%-6d %-6s %-9s %-6.1f %-6.1f %s\n", (int)pid, pgid_buf,
           state ? state : "running", utime_s, stime_s, command ? command : "");
}

static void shellPsPrintLineTree(const VProcSnapshot *snap,
                                 pid_t pgid,
                                 const char *state,
                                 const char *command,
                                 int depth) {
    if (!snap) {
        return;
    }
    char pgid_buf[16];
    if (pgid > 0) {
        snprintf(pgid_buf, sizeof(pgid_buf), "%d", (int)pgid);
    } else {
        snprintf(pgid_buf, sizeof(pgid_buf), "-");
    }

    double utime_s = 0.0, stime_s = 0.0;
    vprocFormatCpuTimes(snap->rusage_utime, snap->rusage_stime, &utime_s, &stime_s);

    char indent[96];
    size_t used = 0;
    for (int d = 0; d < depth && used + 2 < sizeof(indent); ++d) {
        indent[used++] = ' ';
        indent[used++] = ' ';
    }
    indent[used] = '\0';

    printf("%-6d %-6d %-6s %-6d %-9s %-6.1f %-6.1f %s%s\n",
           (int)snap->pid,
           (int)snap->parent_pid,
           pgid_buf,
           (int)snap->sid,
           state ? state : "running",
           utime_s,
           stime_s,
           indent,
           command ? command : "");
}
#endif

/* Bash's `jobs -x`: the command with each job spec that names a job swapped for its pid. */
static void shellJobsRunWithPids(VM *vm, int arg_count, Value *args) {
    if (arg_count == 0) {
        shellUpdateStatus(0);
        return;
    }
    shellCollectJobs();
    size_t capacity = 1;
    for (int i = 0; i < arg_count; ++i) {
        const char *text = VALUE_TYPE(args[i]) == TYPE_STRING ? AS_STRING(args[i]) : NULL;
        capacity += (text ? strlen(text) * 4 : 0) + 32;
    }
    char *script = (char *)malloc(capacity);
    if (!script) {
        runtimeError(vm, "jobs: out of memory");
        shellUpdateStatus(1);
        return;
    }
    size_t length = 0;
    for (int i = 0; i < arg_count; ++i) {
        const char *text = VALUE_TYPE(args[i]) == TYPE_STRING && AS_STRING(args[i]) ? AS_STRING(args[i]) : "";
        char pid_text[32];
        ShellJobRow row;
        if (text[0] == '%' && shellJobSpecFind(text + 1, &row) == SHELL_JOB_SPEC_FOUND) {
            snprintf(pid_text, sizeof(pid_text), "%ld", (long)shellJobRowPid(&row));
            text = pid_text;
        }
        if (i > 0) {
            script[length++] = ' ';
        }
        script[length++] = '\'';
        for (; *text; ++text) {
            if (*text == '\'') {
                memcpy(script + length, "'\\''", 4);
                length += 4;
            } else {
                script[length++] = *text;
            }
        }
        script[length++] = '\'';
    }
    script[length] = '\0';
    Value eval_arg;
    memset(&eval_arg, 0, sizeof(eval_arg));
    SET_VALUE_TYPE(&eval_arg, TYPE_STRING);
    pscalStringEnsureObj(&eval_arg);
    AS_STRING(eval_arg) = script;
    (void)vmBuiltinShellEval(vm, 1, &eval_arg);
    freeValue(&eval_arg);
}

Value vmBuiltinShellJobs(VM *vm, int arg_count, Value *args) {
    bool pids_only = false;
    bool with_pid = false;
    bool running_only = false;
    bool stopped_only = false;
    bool changed_only = false;
    bool with_pids_in_command = false;
    ShellOptions options = {.vm = vm, .name = "jobs", .letters = "lnprsx", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        if (letter == 'x' && (pids_only || with_pid || running_only || stopped_only || changed_only)) {
            shellReportRecoverableError(vm, true, "jobs: no other options allowed with `-x'");
            shellUpdateStatus(1);
            return makeVoid();
        }
        bool *flag = letter == 'x'   ? &with_pids_in_command
                     : letter == 'p' ? &pids_only
                     : letter == 'l' ? &with_pid
                     : letter == 'r' ? &running_only
                     : letter == 's' ? &stopped_only
                                     : &changed_only;
        *flag = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int first = options.index;
    arg_count -= first;
    args += first;
    if (with_pids_in_command) {
        shellJobsRunWithPids(vm, arg_count, args);
        return makeVoid();
    }

    shellCollectJobs();
    shellFinishedJobsForgetWaited();
    ShellJobRow *rows = NULL;
    size_t count = shellJobRows(&rows, false);
    size_t current = SIZE_MAX;
    size_t previous = SIZE_MAX;
    shellJobRowMarks(rows, count, &current, &previous);

    /* Those named, in the order named, or all of them by number. */
    bool ok = true;
    size_t capacity = arg_count > 0 ? (size_t)arg_count : count;
    size_t *chosen = capacity > 0 ? (size_t *)malloc(sizeof(size_t) * capacity) : NULL;
    size_t chosen_count = 0;
    if (arg_count > 0 && chosen) {
        for (int i = 0; i < arg_count; ++i) {
            const char *text = VALUE_TYPE(args[i]) == TYPE_STRING && AS_STRING(args[i]) ? AS_STRING(args[i]) : "";
            size_t index = 0;
            ShellJobSpecResult result = *text ? shellJobSpecFindIn(rows, count, text[0] == '%' ? text + 1 : text, &index)
                                              : SHELL_JOB_SPEC_NONE;
            if (result == SHELL_JOB_SPEC_FOUND) {
                chosen[chosen_count++] = index;
                continue;
            }
            if (result == SHELL_JOB_SPEC_AMBIGUOUS) {
                const char *what = text[0] == '%' ? text + 1 : text;
                runtimeError(vm, "jobs: %s: ambiguous job spec", what[0] == '?' ? what + 1 : what);
            }
            runtimeError(vm, "jobs: %s: no such job", text);
            ok = false;
        }
    } else if (chosen) {
        for (size_t i = 0; i < count; ++i) {
            chosen[chosen_count++] = i;
        }
    }

    for (size_t i = 0; i < chosen_count; ++i) {
        ShellJobRow *row = &rows[chosen[i]];
        bool stopped = row->job && row->job->stopped;
        if ((running_only && (!row->job || stopped)) || (stopped_only && !stopped) ||
            (changed_only && row->job && row->job->notified)) {
            continue;
        }
        if (pids_only) {
            shellFdPrintf(STDOUT_FILENO, "%ld\n", (long)shellJobRowPid(row));
            continue;
        }
        char marker = chosen[i] == current ? '+' : (chosen[i] == previous ? '-' : ' ');
        shellJobRowPrint(STDOUT_FILENO, row, marker, with_pid);
        if (row->ended) {
            shellFinishedJobReported(row->ended);
        } else {
            row->job->notified = true;
        }
    }
    free(chosen);
    free(rows);
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

Value vmBuiltinShellDisown(VM *vm, int arg_count, Value *args) {
    shellCollectJobs();
    bool all = false;
    bool running_only = false;
    bool keep = false;
    ShellOptions options = {.vm = vm, .name = "disown", .letters = "ahr", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        *(letter == 'a' ? &all : letter == 'r' ? &running_only : &keep) = true;
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int first = options.index;
    args += first;
    arg_count -= first;

    /* -h leaves it in the table, marked to miss the HUP. Nothing here sends one on the way out. */
    if (arg_count == 0 && (all || running_only)) {
        for (size_t i = 0; !keep && i < gShellJobCount; ++i) {
            if (all || !gShellJobs[i].stopped) {
                gShellJobs[i].disowned = true;
            }
        }
        ShellRuntimeState *ctx = shellGetContext();
        for (size_t i = 0; !keep && all && ctx && i < ctx->finished_job_count; ++i) {
            shellFinishedJobReported(&ctx->finished_jobs[i]);
        }
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (arg_count == 0) {
        ShellJobRow row;
        if (shellJobSpecFind("", &row) != SHELL_JOB_SPEC_FOUND) {
            runtimeError(vm, "disown: current: no such job");
            shellUpdateStatus(1);
            return makeVoid();
        }
        if (row.ended && !keep) {
            shellFinishedJobReported(row.ended);
        } else if (row.job) {
            row.job->disowned = !keep;
        }
        shellUpdateStatus(0);
        return makeVoid();
    }

    bool ok = true;
    size_t resolved_count = 0;
    size_t *indices = malloc(sizeof(size_t) * (size_t)arg_count);
    if (!indices) {
        runtimeError(vm, "disown: out of memory");
        shellUpdateStatus(1);
        return makeVoid();
    }

    for (int i = 0; i < arg_count; ++i) {
        size_t index = 0;
        if (VALUE_TYPE(args[i]) == TYPE_STRING && AS_STRING(args[i]) && AS_STRING(args[i])[0] == '%') {
            ShellJobRow row;
            if (!shellJobSpecResolve(vm, "disown", AS_STRING(args[i]), &row)) {
                ok = false;
            } else if (row.ended) {
                if (!keep) {
                    shellFinishedJobReported(row.ended);
                }
            } else {
                indices[resolved_count++] = (size_t)(row.job - gShellJobs);
            }
            continue;
        }
        if (!shellParseJobSpecifier(vm, "disown", args[i], &index)) {
            ok = false;
            continue;
        }
        indices[resolved_count++] = index;
    }

    for (size_t i = 0; !keep && i < resolved_count; ++i) {
        gShellJobs[indices[i]].disowned = true;
    }

    free(indices);

    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

/* A word of kill's. `builtin kill int:9 int:123` gives it numbers. */
static const char *shellKillWord(int arg_count, Value *args, int index, char number[32]) {
    if (IS_INTLIKE(args[index])) {
        snprintf(number, 32, "%lld", (long long)AS_INTEGER(args[index]));
        return number;
    }
    const char *text = shellWordAt(arg_count, args, index);
    return text ? text : "";
}

typedef struct {
    int signo;
    bool list;
    int index; /* of the first target, or of what -l is asked about */
} ShellKillOptions;

/* False after a mistake, which has been reported. */
static bool shellKillParseOptions(VM *vm, int arg_count, Value *args, ShellKillOptions *out) {
    bool given = false;
    char number[32];
    for (; out->index < arg_count; ++out->index) {
        const char *word = shellKillWord(arg_count, args, out->index, number);
        if (strcmp(word, "--") == 0) {
            out->index++;
            return true;
        }
        if (strcmp(word, "-l") == 0 || strcmp(word, "-L") == 0) {
            out->list = true;
            continue;
        }
        if (word[0] != '-' || given) {
            return true; /* Behind a signal, -N is a group. */
        }
        const char *name = word + 1;
        const bool takes = *name == 's' || *name == 'n';
        if (takes && !name[1]) {
            if (++out->index >= arg_count) {
                shellReportRecoverableError(vm, true, "kill: %s: option requires an argument", word);
                shellUpdateStatus(1);
                return false;
            }
            name = shellKillWord(arg_count, args, out->index, number);
        } else if (takes && !shellRuntimeParseSignal(name, &out->signo)) {
            name++; /* -s9, but not -stop */
        }
        if (!shellRuntimeParseSignal(name, &out->signo)) {
            shellReportRecoverableError(vm, true, "kill: %s: invalid signal specification", name);
            shellUpdateStatus(1);
            return false;
        }
        given = true;
    }
    return true;
}

/* kill -l: the table, or the name of each number and the number of each name. */
static bool shellKillList(VM *vm, int arg_count, Value *args, int index) {
    bool ok = true;
    if (index >= arg_count) {
        shellPrintSignalTable();
    }
    for (; index < arg_count; ++index) {
        char number[32];
        char name[32];
        const char *word = shellKillWord(arg_count, args, index, number);
        long value = 0;
        int signo = 0;
        const bool is_number = shellParseLong(word, &value);
        value -= value > 128 ? 128 : 0; /* The status of what a signal ended means that signal. */
        if (is_number && value >= 0 && value < NSIG && shellRuntimeSignalName((int)value, false, name, sizeof(name))) {
            printf("%s\n", name);
        } else if (!is_number && shellRuntimeParseSignal(word, &signo)) {
            printf("%d\n", signo);
        } else {
            shellReportRecoverableError(vm, true, "kill: %s: invalid signal specification", word);
            ok = false;
        }
    }
    return ok;
}

/* The job that `kill PID` or `kill -- -GROUP` means, if one does. */
static ShellJob *shellJobOfTarget(pid_t target) {
    size_t index = 0;
    if (target > 0) {
        return shellFindJobIndexByPid(target, &index) ? &gShellJobs[index] : NULL;
    }
    for (; index < gShellJobCount && shellGroupIsItsOwn(-target); ++index) {
        if (gShellJobs[index].pgid == -target) {
            return &gShellJobs[index];
        }
    }
    return NULL;
}

/* A signal has gone to a job's group, or to one of its processes. */
static void shellJobSignalled(ShellJob *job, int signo, bool to_all) {
    if (!job) {
        return;
    }
    job->stop_sent = signo == SIGSTOP || signo == SIGTSTP || signo == SIGTTIN || signo == SIGTTOU;
    if (!job->stopped) {
        return;
    }
    if (signo == SIGCONT || signo == SIGKILL) {
        shellJobMarkRunning(job); /* That it goes on is heard of later, and `wait` may come before that. */
    } else if (to_all && (signo == SIGTERM || signo == SIGHUP)) {
        (void)shellJobContinue(job, true); /* As in bash. It could not end of them where it is. */
    }
}

/* A stop takes a job a moment. What comes right behind `kill -STOP` finds it stopped. But not all stop: a program can
 * ignore the other three. */
static void shellAwaitStopsSent(void) {
    struct timespec began, now;
    clock_gettime(CLOCK_MONOTONIC, &began);
    double waited = 0;
    while (waited < 0.1) {
        bool pending = false;
        for (size_t i = 0; i < gShellJobCount; ++i) {
            pending = pending || (gShellJobs[i].stop_sent && !gShellJobs[i].stopped);
        }
        if (!pending) {
            break;
        }
        usleep(500);
        shellCollectJobs();
        clock_gettime(CLOCK_MONOTONIC, &now);
        waited = (double)(now.tv_sec - began.tv_sec) + (double)(now.tv_nsec - began.tv_nsec) / 1e9;
    }
    for (size_t i = 0; i < gShellJobCount; ++i) {
        gShellJobs[i].stop_sent = false;
    }
}

/* Only sends it: what the job makes of a signal is the job's affair, and is heard of when it comes. */
static bool shellKillSignalJob(VM *vm, const char *spec_text, ShellJob *job, int signo) {
    bool allow_headless_jc = getenv("RUN_VPROC_TESTS") != NULL ||
                             getenv("PSCALI_SHELL_VPROC") != NULL;
    if (signo == 0) {
        if (shellGroupIsItsOwn(job->pgid) && shellJobControlSendPgid(job->pgid, 0) == 0) {
            return true;
        }
        for (size_t i = 0; i < job->pid_count; ++i) {
            pid_t pid = job->pids[i];
            if (pid <= 0) {
                continue;
            }
#if defined(PSCAL_TARGET_IOS)
            if (shellJobControlSendPid(pid, 0) == 0 || kill(pid, 0) == 0) {
#else
            if (shellJobControlSendPid(pid, 0) == 0) {
#endif
                return true;
            }
        }
        if (allow_headless_jc) {
            /* In headless test mode treat missing tasks as already gone. */
            return true;
        }
        shellReportRecoverableError(vm, true, "kill: %s: no associated processes", spec_text);
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    const bool forgets_the_gone = true;
#else
    const bool forgets_the_gone = allow_headless_jc;
#endif
    if (forgets_the_gone) {
        /* A task that nothing knows any more would be a job for ever. */
        bool any_left = false;
        for (size_t i = 0; i < job->pid_count; ++i) {
            if (job->pids[i] > 0 && shellJobControlSendPid(job->pids[i], 0) != 0 && errno == ESRCH) {
                job->pids[i] = -1;
            }
            any_left = any_left || job->pids[i] > 0;
        }
        if (!any_left) {
            return true;
        }
    }
    if (!shellJobSendSignal(job, signo, true)) {
        shellReportRecoverableError(vm, true, "kill: %s: %s", spec_text, strerror(errno));
        return false;
    }
    shellJobSignalled(job, signo, true);
    job->killed_now = !job->stop_sent && signo != SIGCONT;
    return true;
}

/* The group that `kill -N` is for. N can be any process of a job, as in bash, and stands for the job's group then. In
 * a subshell that only shows its script's `set -m`, that is the subshell's own. */
static pid_t shellKillGroup(pid_t number) {
    for (size_t i = 0; i < gShellJobCount; ++i) {
        const ShellJob *job = &gShellJobs[i];
        for (size_t j = 0; j < job->pid_count; ++j) {
            if (job->pids[j] == number) {
                return shellGroupIsItsOwn(job->pgid) ? job->pgid
                       : gShellRuntime.monitor_inherited ? shellOwnGroup() : number;
            }
        }
    }
    return number;
}

static bool shellKillJobSpec(VM *vm, const char *word, const char *spec, int signo, bool *signalled) {
    ShellJobRow row;
    const ShellJobSpecResult found = shellJobSpecFind(spec, &row);
    if (found == SHELL_JOB_SPEC_AMBIGUOUS) {
        shellReportRecoverableError(vm, true, "kill: %s: ambiguous job spec", *spec == '?' ? spec + 1 : spec);
        return false;
    }
    if (found != SHELL_JOB_SPEC_FOUND) {
        shellReportRecoverableError(vm, true, "kill: %s: no such job", word);
        return false;
    }
    if (!row.job) {
        return true; /* One that has ended is still there to be named, and takes no signal. */
    }
    if (!shellKillSignalJob(vm, word, row.job, signo)) {
        return false;
    }
    *signalled = true;
    return true;
}

/* To a process, to a group if it is below 0, and with 0 to the shell's own group. */
static int shellKillSend(pid_t target, int signo) {
    if (target < 0) {
        return shellJobControlSendPgid(shellKillGroup(-target), signo);
    }
    if (target == 0) {
        return kill(0, signo); /* shellJobControlSendPid takes 0 for a job that has no group yet. */
    }
    const bool has_trap = signo > 0 && signo < NSIG && shellRuntimeGetSignalTrapAction(signo) == SHELL_TRAP_ACTION_COMMAND;
#if defined(PSCAL_TARGET_IOS)
    /* To itself, with a trap waiting: Ctrl-C's route through the vproc would not get there. */
    if (target == shellRuntimeOwnPid() && signo < 32 && has_trap) {
        vprocNoteCaughtSignal(target, signo);
        return 0;
    }
    return shellJobControlSendPid(target, signo);
#else
    const int rc = shellJobControlSendPid(target, signo);
    /* A thread of this process may be the one that takes it, a moment from now. */
    for (int waited = 0; rc == 0 && has_trap && target == getpid() && waited < 200 && !gShellPendingSignals[signo]; ++waited) {
        usleep(1000);
    }
    return rc;
#endif
}

Value vmBuiltinShellKill(VM *vm, int arg_count, Value *args) {
    shellCollectJobs();
    bool kill_dbg = SHELL_KILL_DEBUG();
    if (kill_dbg) {
        fprintf(stderr, "[kill] job_count=%zu args=%d\n", gShellJobCount, arg_count);
        for (size_t i = 0; i < gShellJobCount; ++i) {
            ShellJob *job = &gShellJobs[i];
            fprintf(stderr, "[kill]   job idx=%zu id=%zu pgid=%d disowned=%d stopped=%d running=%d pid_count=%zu\n",
                    i, job->id, (int)job->pgid, (int)job->disowned, (int)job->stopped, (int)job->running, job->pid_count);
            for (size_t j = 0; j < job->pid_count; ++j) {
                fprintf(stderr, "[kill]     pid[%zu]=%d\n", j, (int)job->pids[j]);
            }
        }
    }

    ShellKillOptions options = {.signo = SIGTERM};
    if (!shellKillParseOptions(vm, arg_count, args, &options)) {
        return makeVoid();
    }
    if (options.list) {
        shellUpdateStatus(shellKillList(vm, arg_count, args, options.index) ? 0 : 1);
        return makeVoid();
    }
    if (options.index >= arg_count) {
        shellUsage(vm, "kill");
        return makeVoid();
    }

    const int signal_number = options.signo;
    bool overall_ok = true;
    bool signalled = false;
    for (int i = options.index; i < arg_count; ++i) {
        char number[32];
        const char *word = shellKillWord(arg_count, args, i, number);
        const char *text = word + strspn(word, " \t\n");
        long pid_value = 0;
        bool sent = false;
        if (*text == '%') {
            overall_ok = shellKillJobSpec(vm, word, text + 1, signal_number, &signalled) && overall_ok;
            continue;
        }
        /* Never as 0, which is the shell's own group: `kill $pid` with nothing in it, or a word. */
        if (!*word) {
            shellReportRecoverableError(vm, true, "kill: `': not a pid or valid job spec");
        } else if (!shellParseLong(word, &pid_value) || pid_value != (pid_t)pid_value) {
            shellReportRecoverableError(vm, true, "kill: %s: arguments must be process or job IDs", word);
        } else if (shellKillSend((pid_t)pid_value, signal_number) != 0) {
            shellReportRecoverableError(vm, true, "kill: (%ld) - %s", pid_value, strerror(errno));
        } else {
            sent = true;
            shellJobSignalled(shellJobOfTarget((pid_t)pid_value), signal_number, pid_value < 0);
        }
        signalled = signalled || sent;
        overall_ok = overall_ok && sent;
    }
    if (signalled && signal_number != 0) {
        gShellRuntime.kill_command = gShellRuntime.commands_run;
    }

    /* Pull in any state changes caused by the signals (stops, exits) so jobs/
     * lps reflect the new status immediately. */
    shellCollectJobs();
    shellAwaitStopsSent();
    if (overall_ok) {
        /* kill reports success/failure of signal delivery, not the target's
         * eventual exit code. Make sure asynchronous reaping does not leak
         * 128+SIGNO into the command status on successful delivery.
         */
        shellRuntimeSetLastStatus(0);
    } else {
        shellUpdateStatus(1);
    }
    return makeVoid();
}

static bool shellJobCommandLooksLikeWatch(const char *command) {
    if (!command) {
        return false;
    }
    if (strncmp(command, "watch", 5) != 0) {
        return false;
    }
    return command[5] == '\0' || isspace((unsigned char)command[5]);
}

static bool shellJobHasThreadlessSnapshot(const ShellJob *job, bool *out_has_nonresumable) {
    if (!job || !job->pids || job->pid_count == 0) {
        if (out_has_nonresumable) {
            *out_has_nonresumable = false;
        }
        return false;
    }
    bool dbg = SHELL_KILL_DEBUG();
    size_t snap_cap = vprocSnapshot(NULL, 0);
    if (snap_cap == 0) {
        if (out_has_nonresumable) {
            *out_has_nonresumable = false;
        }
        return false;
    }
    VProcSnapshot *snaps = (VProcSnapshot *)calloc(snap_cap, sizeof(VProcSnapshot));
    if (!snaps) {
        if (out_has_nonresumable) {
            *out_has_nonresumable = false;
        }
        return false;
    }
    size_t snap_count = vprocSnapshot(snaps, snap_cap);
    pthread_t zero_tid;
    memset(&zero_tid, 0, sizeof(zero_tid));
    bool has_live_thread = false;
    bool has_snapshot_without_thread = false;
    bool has_threadless_non_resumable = false;
    bool has_untracked_pid = false;

    for (size_t j = 0; j < job->pid_count; ++j) {
        pid_t pid = job->pids[j];
        if (pid <= 0) {
            continue;
        }
        bool found = false;
        for (size_t i = 0; i < snap_count; ++i) {
            if (snaps[i].pid != (int)pid) {
                continue;
            }
            found = true;
            if (dbg) {
                fprintf(stderr,
                        "[jobs-ios] fg/bg probe pid=%d tid=%p exited=%d stopped=%d continued=%d\n",
                        (int)pid,
                        (void *)snaps[i].tid,
                        (int)snaps[i].exited,
                        (int)snaps[i].stopped,
                        (int)snaps[i].continued);
            }
            if (!snaps[i].exited) {
                if (memcmp(&snaps[i].tid, &zero_tid, sizeof(zero_tid)) != 0) {
                    has_live_thread = true;
                } else {
                    has_snapshot_without_thread = true;
#if defined(PSCAL_TARGET_IOS) || defined(VPROC_ENABLE_STUBS_FOR_TESTS)
                    if (!vprocGetStopUnsupported((int)pid)) {
                        has_threadless_non_resumable = true;
                    }
#endif
                }
            }
            break;
        }
        if (!found) {
            if (dbg) {
                fprintf(stderr, "[jobs-ios] fg/bg probe pid=%d missing from snapshot\n", (int)pid);
            }
            has_untracked_pid = true;
        }
    }

    free(snaps);
    if (out_has_nonresumable) {
        *out_has_nonresumable = has_threadless_non_resumable;
    }
    return !has_live_thread && has_snapshot_without_thread && !has_untracked_pid;
}

static bool shellJobIsVirtualStoppedWithoutThread(const ShellJob *job) {
    bool has_nonresumable = false;
    if (!shellJobHasThreadlessSnapshot(job, &has_nonresumable)) {
        return false;
    }
    if (shellJobCommandLooksLikeWatch(job ? job->command : NULL)) {
        return false;
    }
    return has_nonresumable;
}

/* Bash has them at a prompt and under set -m, and says so anywhere else. */
static bool shellJobControlBuiltinAllowed(VM *vm, const char *name) {
    if (!gShellRuntime.job_control_gone && (gShellRuntime.monitor_enabled || shellRuntimeIsInteractive())) {
        return true;
    }
    runtimeError(vm, "%s: no job control", name);
    shellUpdateStatus(1);
    return false;
}

Value vmBuiltinShellFg(VM *vm, int arg_count, Value *args) {
    if (!shellJobControlBuiltinAllowed(vm, "fg")) {
        return makeVoid();
    }
    shellCollectJobs();
    shellEnsureJobControl();
    size_t index = 0;
    if (!shellResolveJobIndex(vm, "fg", arg_count, args, &index)) {
        shellUpdateStatus(1);
        return makeVoid();
    }
    ShellJob *job = &gShellJobs[index];
    if (shellJobCommandLooksLikeWatch(job->command) &&
        shellJobHasThreadlessSnapshot(job, NULL)) {
        char *resume_command = job->command ? strdup(job->command) : NULL;
        if (!resume_command || resume_command[0] == '\0') {
            free(resume_command);
            shellUpdateStatus(1);
            return makeVoid();
        }
        size_t resumed_job_id = job->id;
        /* It starts anew, so what was left of it stopped is over. */
        for (size_t i = 0; i < job->pid_count; ++i) {
            vprocDiscard((int)job->pids[i]);
        }
        shellRemoveJobAt(index);
        shellFdPrintf(STDOUT_FILENO, "\033[2J\033[H");
        shellFdPrintf(STDOUT_FILENO, "[%zu]  + resumed  %s\n", resumed_job_id, resume_command);
        Value eval_arg;
        memset(&eval_arg, 0, sizeof(eval_arg));
        SET_VALUE_TYPE(&eval_arg, TYPE_STRING);
        pscalStringEnsureObj(&eval_arg); // no wrapper yet after memset
        AS_STRING(eval_arg) = resume_command;
        (void)vmBuiltinShellEval(vm, 1, &eval_arg);
        // freeValue (not a raw free(resume_command)) so the StringObj
        // wrapper pscalStringEnsureObj allocated above is released too,
        // not just the buffer it owns.
        freeValue(&eval_arg);
        return makeVoid();
    }
    if (shellJobIsVirtualStoppedWithoutThread(job)) {
        const char *name = (job->command && job->command[0]) ? job->command : "job";
        shellFdPrintf(STDERR_FILENO,
                      "exsh: fg: cannot resume '%s' (VM restore for stopped local vprocs not available yet)\n",
                      name);
        shellJobMarkStopped(job, job->last_status ? job->last_status : (128 + SIGTSTP));
        shellUpdateStatus(1);
        return makeVoid();
    }
    bool job_control = shellMonitorOn() && job->pgid > 0;
    if (job_control) {
        shellJobControlSetForeground(job->pgid);
    }
    /* Prefer group continue; fallback to per-pid to cover synthetic tasks. */
    if (!shellJobContinue(job, true)) {
        if (job_control) {
            shellJobControlRestoreForeground();
        }
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (job_control && shellRuntimeIsInteractive()) {
        shellFdPrintf(STDOUT_FILENO, "\033[2J\033[H");
        if (job->command && job->command[0]) {
            shellFdPrintf(STDOUT_FILENO, "[%zu]  + continued  %s\n", job->id, job->command);
        } else {
            shellFdPrintf(STDOUT_FILENO, "[%zu]  + continued\n", job->id);
        }
    } else {
        shellFdPrintf(STDOUT_FILENO, "%s\n", job->text ? job->text : (job->command ? job->command : ""));
    }
    shellJobMarkRunning(job);
    int final_status = job->last_status;
    bool waited_any = false;
    bool saw_echild = false;
    for (size_t i = 0; i < job->pid_count; ++i) {
        pid_t pid = job->pids[i];
        if (pid <= 0) {
            continue;
        }
        ShellWaitResult wait_res;
        int err = shellWaitPidDetailed(pid, true, &wait_res);
        if (err != 0) {
            if (err == ECHILD) {
                saw_echild = true;
            }
            continue;
        }
        waited_any = true;
        if (wait_res.stopped) {
            shellJobMarkStopped(job, wait_res.status_mapped);
            if (job_control) {
                shellJobControlTerminalBack(SHELL_TERMINAL_PUT_BACK);
            }
            shellFrontJobHasStopped(job);
            shellUpdateStatus(job->last_status);
            return makeVoid();
        }
        final_status = shellStatusFromWait(wait_res.status_raw);
        job->pids[i] = -1;
    }
    if (job_control) {
        shellJobControlTerminalBack(SHELL_TERMINAL_PUT_BACK);
    }
    if (!waited_any && saw_echild) {
        /* Keep job state intact when virtual parentage has not converged yet. */
        shellUpdateStatus(1);
        return makeVoid();
    }
    shellRemoveJobAt(index);
    shellUpdateStatus(final_status);
    /* It had the terminal, so Ctrl-C reached only the job. */
    if (final_status >= 128 && final_status < 128 + NSIG) {
        shellHandleStatusSignal(final_status - 128);
    }
    return makeVoid();
}

static bool shellBgJob(VM *vm, int arg_count, Value *args) {
    size_t index = 0;
    if (!shellResolveJobIndex(vm, "bg", arg_count, args, &index)) {
        return false;
    }
    ShellJob *job = &gShellJobs[index];
    if (shellJobIsVirtualStoppedWithoutThread(job)) {
        const char *name = (job->command && job->command[0]) ? job->command : "job";
        shellFdPrintf(STDERR_FILENO,
                      "exsh: bg: cannot resume '%s' (VM restore for stopped local vprocs not available yet)\n",
                      name);
        shellJobMarkStopped(job, job->last_status ? job->last_status : (128 + SIGTSTP));
        return false;
    }
    if (!job->stopped) {
        runtimeError(vm, "bg: job %zu already in background", job->id);
        return true;
    }
    shellFdPrintf(STDOUT_FILENO, "[%zu]%c %s &\n", job->id, shellJobMark(job),
                  job->text ? job->text : (job->command ? job->command : ""));
    shellJobContinue(job, true);
    return true;
}

Value vmBuiltinShellBg(VM *vm, int arg_count, Value *args) {
    if (!shellJobControlBuiltinAllowed(vm, "bg")) {
        return makeVoid();
    }
    shellCollectJobs();
    shellEnsureJobControl();
    bool ok = arg_count > 0 || shellBgJob(vm, 0, args);
    for (int i = 0; i < arg_count; ++i) {
        ok = shellBgJob(vm, 1, &args[i]) && ok;
    }
    shellUpdateStatus(ok ? 0 : 1);
    return makeVoid();
}

/* wait ended early for this signal: its status is the command's, and the trap runs now. */
static void shellWaitInterrupted(int signo) {
    shellUpdateStatus(128 + signo);
    shellRuntimeProcessPendingSignals();
}

/* A number is a pid and a % spec a job. False if it is neither. */
typedef struct {
    long target;
    bool by_id;
    /* More than one job goes by that name. */
    bool ambiguous;
    const char *text;
} ShellWaitOperand;

static bool shellWaitParseOperand(Value spec, ShellWaitOperand *op) {
    op->target = -1;
    op->by_id = false;
    op->ambiguous = false;
    op->text = "";
    if (VALUE_TYPE(spec) == TYPE_STRING && AS_STRING(spec)) {
        op->text = AS_STRING(spec);
        op->by_id = op->text[0] == '%';
        if (op->by_id) {
            ShellJobRow row;
            ShellJobSpecResult found = shellJobSpecFind(op->text + 1, &row);
            if (found == SHELL_JOB_SPEC_FOUND) {
                op->target = (long)row.id;
                return true;
            }
            if (found == SHELL_JOB_SPEC_AMBIGUOUS) {
                op->ambiguous = true;
                return false;
            }
            /* A number is looked for among the finished too: `wait %1` twice. */
        }
        const char *digits = op->by_id ? op->text + 1 : op->text;
        char *end = NULL;
        long parsed = *digits ? strtol(digits, &end, 10) : -1;
        if (end && *end == '\0' && parsed > 0) {
            op->target = parsed;
        }
    } else if (IS_INTLIKE(spec)) {
        op->target = (long)AS_INTEGER(spec);
    }
    return op->target > 0;
}

static bool shellWaitOperandIsJob(const ShellWaitOperand *op, const ShellJob *job) {
    if (op->by_id) {
        return job->id == (size_t)op->target && !job->disowned;
    }
    if (job->last_pid == (pid_t)op->target) {
        return true;
    }
    for (size_t i = 0; i < job->pid_count; ++i) {
        if (job->pids[i] == (pid_t)op->target) {
            return true;
        }
    }
    return false;
}

static bool shellWaitOperandIsFinished(const ShellWaitOperand *op, const ShellFinishedJob *entry) {
    return op->by_id ? entry->has_id && entry->id == (size_t)op->target
                     : entry->last_pid == (pid_t)op->target || entry->pgid == (pid_t)op->target;
}

/* wait -n's operands that it can do anything with, each reported if not. */
static size_t shellWaitNextOperands(Value *args, int count, ShellWaitOperand *ops) {
    ShellRuntimeState *ctx = shellGetContext();
    size_t kept = 0;
    for (int i = 0; i < count; ++i) {
        ShellWaitOperand op;
        bool parsed = shellWaitParseOperand(args[i], &op);
        bool known = false;
        for (size_t j = 0; parsed && !known && j < gShellJobCount; ++j) {
            known = shellWaitOperandIsJob(&op, &gShellJobs[j]);
        }
        for (size_t j = 0; parsed && !known && ctx && j < ctx->finished_job_count; ++j) {
            const ShellFinishedJob *entry = &ctx->finished_jobs[j];
            known = shellWaitOperandIsFinished(&op, entry) && (!entry->reported || entry->next_repeats);
        }
        if (known) {
            ops[kept++] = op;
        } else {
            shellReportRecoverableError(gShellCurrentVm, true, parsed || op.by_id
                                            ? "wait: %s: no such job" : "wait: `%s': not a pid or valid job spec", op.text);
        }
    }
    return kept;
}

/* With job control `wait` is done with a job that has stopped: its end may never come. -f waits for that. */
static bool shellWaitLeavesJob(const ShellJob *job, bool to_its_end) {
    return job->stopped && !to_its_end && shellMonitorOn();
}

/* wait -n: a job that already ended and nothing has reported, or else the next to end. Operands
 * narrow it to those. A pid wait -n gave stays the answer to the next wait -n naming it (5.3). */
static void shellWaitForNextJob(Value *args, int arg_count, bool to_its_end, pid_t *pid_out) {
    ShellWaitOperand *ops = NULL;
    size_t op_count = 0;
    if (arg_count > 0) {
        ops = (ShellWaitOperand *)calloc((size_t)arg_count, sizeof(ShellWaitOperand));
        if (!ops) {
            shellUpdateStatus(1);
            return;
        }
        op_count = shellWaitNextOperands(args, arg_count, ops);
        if (op_count == 0) {
            free(ops);
            shellUpdateStatus(127);
            return;
        }
    }
    for (;;) {
        int signo = shellRuntimeSignalEndingWait();
        if (signo > 0) {
            shellWaitInterrupted(signo);
            break;
        }
        ShellRuntimeState *ctx = shellGetContext();
        ShellFinishedJob *found = NULL;
        for (int pass = 0; !found && pass < 2; ++pass) {
            for (size_t i = 0; !found && ctx && i < ctx->finished_job_count; ++i) {
                ShellFinishedJob *entry = &ctx->finished_jobs[i];
                if (pass == 0 ? (!entry->next_repeats || op_count == 0) : entry->reported) {
                    continue;
                }
                bool wanted = op_count == 0;
                for (size_t j = 0; !wanted && j < op_count; ++j) {
                    wanted = shellWaitOperandIsFinished(&ops[j], entry);
                }
                found = wanted ? entry : NULL;
            }
        }
        if (found) {
            found->reported = true;
            found->has_id = false;
            found->next_repeats = op_count > 0;
            *pid_out = found->last_pid;
            shellUpdateStatus(found->status);
            break;
        }
        bool running = false;
        int settled = -1;
        for (size_t i = 0; i < gShellJobCount && !running && settled < 0; ++i) {
            ShellJob *job = &gShellJobs[i];
            bool wanted = op_count == 0;
            for (size_t j = 0; !wanted && j < op_count; ++j) {
                wanted = shellWaitOperandIsJob(&ops[j], job);
            }
            if (!wanted) {
                continue;
            }
            if (op_count > 0 && (job->disowned || job->inherited)) {
                /* Bash calls what it has no child for ended, and gives 0. */
                if (job->inherited) {
                    shellRemoveJobAt(i);
                }
                settled = 0;
            } else {
                running = !job->disowned && !job->inherited && !shellWaitLeavesJob(job, to_its_end);
            }
        }
        if (settled >= 0) {
            shellUpdateStatus(settled);
            break;
        }
        if (!running) {
            /* A substitution's copy of a job the shell started is no child of its own. Bash finds
             * it has no child, calls them all ended, and gives 0 for each in turn. */
            int status = 127;
            for (size_t i = 0; op_count == 0 && i < gShellJobCount && status != 0; ++i) {
                if (gShellJobs[i].inherited && !gShellJobs[i].disowned) {
                    shellRemoveJobAt(i);
                    status = 0;
                }
            }
            shellUpdateStatus(status);
            break;
        }
        usleep(5000);
        shellCollectJobs();
    }
    free(ops);
}

/* Waits for what is left of the job, which leaves it for the caller to take off the table.
 * Gives what the job's last command gave. A signal can end this early, with *signo_out set and
 * the job still running, and so can a stop, which is the status then: see shellWaitLeavesJob. */
static int shellWaitForJobAt(size_t index, bool to_its_end, int *signo_out) {
    ShellJob *job = &gShellJobs[index];
    int status = job->last_status;
    *signo_out = 0;
    for (size_t i = 0; i < job->pid_count && !shellWaitLeavesJob(job, to_its_end); ++i) {
        pid_t pid = job->pids[i];
        if (pid <= 0) {
            continue;
        }
        ShellWaitResult wait_res;
        int err = shellWaitPidForBuiltin(pid, !to_its_end && shellMonitorOn(), &wait_res, signo_out);
        if (*signo_out > 0) {
            return status;
        }
        if (err != 0) {
            continue;
        }
        if (wait_res.stopped) {
            shellJobHasStopped(job, WSTOPSIG(wait_res.status_raw));
            break;
        }
        if (i + 1 == job->pid_count) {
            status = wait_res.status_mapped;
        }
        job->pids[i] = -1;
    }
    job->last_status = status;
    return shellWaitLeavesJob(job, to_its_end) ? 128 + (job->stop_signal > 0 ? job->stop_signal : SIGTSTP) : status;
}

static void shellWaitTellsOfStop(VM *vm, ShellJob *job) {
    runtimeError(vm, "wait: warning: job %zu[%ld] stopped", job->id, (long)job->last_pid);
    job->stop_told = true;
}

/* One operand, which may have ended long ago. */
static int shellWaitForProcSub(ShellProcSubChild *child, int *signo_out) {
    if (!child->over) {
        ShellWaitResult result;
        const int error = shellWaitPidForBuiltin(child->pid, false, &result, signo_out);
        if (*signo_out > 0) {
            return 0;
        }
        child->status = error == 0 ? result.status_mapped : 127;
        child->over = true;
    }
    return child->status;
}

static int shellWaitForOperand(VM *vm, Value spec, bool to_its_end, int *signo_out, pid_t *pid_out) {
    ShellWaitOperand operand;
    bool parsed = shellWaitParseOperand(spec, &operand);
    long target = operand.target;
    bool by_id = operand.by_id;
    const char *text = operand.text;
    if (operand.ambiguous) {
        runtimeError(vm, "wait: %s: ambiguous job spec", text[1] == '?' ? text + 2 : text + 1);
        return 127;
    }
    if (!parsed) {
        if (by_id) {
            runtimeError(vm, "wait: %s: no such job", text);
            return 127;
        }
        runtimeError(vm, "wait: `%s': not a pid or valid job spec", text);
        return 1;
    }

    for (size_t i = 0; i < gShellJobCount; ++i) {
        ShellJob *job = &gShellJobs[i];
        if (!shellWaitOperandIsJob(&operand, job) || job->inherited) {
            continue;
        }
        if (job->disowned) {
            return 0;
        }
        *pid_out = job->last_pid;
        if (by_id && shellWaitLeavesJob(job, to_its_end)) {
            shellWaitTellsOfStop(vm, job);
        }
        int status = shellWaitForJobAt(i, to_its_end, signo_out);
        if (*signo_out > 0 || shellWaitLeavesJob(job, to_its_end)) {
            return status;
        }
        (void)shellRememberFinishedJob(job, true);
        shellRemoveJobAt(i);
        return status;
    }

    ShellProcSubChild *child = by_id ? NULL : shellProcSubChildFind((pid_t)target);
    if (child) {
        *pid_out = child->pid;
        return shellWaitForProcSub(child, signo_out);
    }
    ShellFinishedJob *entry = by_id ? shellFindFinishedJobById((size_t)target)
                                    : shellFindFinishedJobByPid((pid_t)target);
    if (entry) {
        if (!entry->reported) {
            entry->reported = true;
            entry->waits_since = 0;
        }
        entry->next_repeats = false;
        *pid_out = entry->last_pid;
        return entry->status;
    }
    if (by_id) {
        runtimeError(vm, "wait: %s: no such job", text);
    } else {
        runtimeError(vm, "wait: pid %ld is not a child of this shell", target);
    }
    return 127;
}

/* wait -p name: unset until one has given a status. */
static bool shellWaitUnsetPidVar(VM *vm, const char *name) {
    ShellDeclareWord word;
    if (!shellTargetSplit(vm, "wait", name, &word)) {
        return false;
    }
    const bool writable = !shellReadonlyContains(word.name);
    if (!writable) {
        shellReportRecoverableError(vm, true, "wait: %s: cannot unset: readonly variable", word.name);
    } else if (!word.subscript) {
        shellUnsetVariable(word.name);
    } else if (shellArrayRegistryFindConst(word.name)) {
        (void)shellUnsetElement(vm, &word);
    }
    free(word.name);
    return writable;
}

/* And then the pid of that one. */
static void shellWaitSetPidVar(VM *vm, const char *name, pid_t pid) {
    char text[32];
    snprintf(text, sizeof(text), "%ld", (long)pid);
    if (name && pid > 0) {
        (void)shellTargetStore(vm, "wait", name, text);
    }
}

Value vmBuiltinShellWait(VM *vm, int arg_count, Value *args) {
    shellCollectJobs();
    bool next = false;
    bool to_its_end = false;
    const char *pid_var = NULL;
    pid_t pid = -1;
    ShellOptions options = {.vm = vm, .name = "wait", .letters = "fnp:", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        next = next || letter == 'n';
        to_its_end = to_its_end || letter == 'f';
        pid_var = letter == 'p' ? options.value : pid_var;
    }
    if (letter < 0) {
        return makeVoid();
    }
    if (pid_var && !shellWaitUnsetPidVar(vm, pid_var)) {
        shellUpdateStatus(1);
        return makeVoid();
    }
    args += options.index;
    arg_count -= options.index;
    /* A number wait has used lasts for one more wait. */
    ShellRuntimeState *wait_ctx = shellGetContext();
    for (size_t i = 0; wait_ctx && i < wait_ctx->finished_job_count; ++i) {
        ShellFinishedJob *entry = &wait_ctx->finished_jobs[i];
        if (entry->reported && entry->has_id && ++entry->waits_since >= 2) {
            entry->has_id = false;
        }
    }
    if (next) {
        shellWaitForNextJob(args, arg_count, to_its_end, &pid);
        shellWaitSetPidVar(vm, pid_var, pid);
        return makeVoid();
    }
    if (arg_count == 0) {
        /* Bash gives 0 here and forgets every job. A script keeps the one $! names, if that had
         * already ended, and kill as the command before this is too soon for bash to have heard. */
        ShellFinishedJob *ended = gShellRuntime.last_bg_pid > 0
                                      ? shellFindFinishedJobByPid(gShellRuntime.last_bg_pid)
                                      : NULL;
        bool keep_last = ended && gShellRuntime.kill_command + 1 != gShellRuntime.commands_run &&
                         (!shellRuntimeIsInteractive() || shellNumbersItsOwnJobs());
        ShellFinishedJob last;
        if (keep_last) {
            last = *ended;
        }
        for (size_t i = 0; i < gShellJobCount; ++i) {
            gShellJobs[i].stop_told = false;
        }
        while (true) {
            /* Match Bash's tendency to treat the most recent job as "current". */
            size_t index = SIZE_MAX;
            for (size_t i = gShellJobCount; i > 0; --i) {
                ShellJob *job = &gShellJobs[i - 1];
                if (job->disowned || job->inherited) {
                    continue;
                }
                if (shellWaitLeavesJob(job, to_its_end)) {
                    if (!job->stop_told) {
                        shellWaitTellsOfStop(vm, job);
                    }
                } else if (index == SIZE_MAX) {
                    index = i - 1;
                }
            }
            if (index == SIZE_MAX) {
                break;
            }
            int signo = 0;
            shellWaitForJobAt(index, to_its_end, &signo);
            if (signo > 0) {
                shellWaitInterrupted(signo);
                return makeVoid();
            }
            if (!shellWaitLeavesJob(&gShellJobs[index], to_its_end)) {
                shellRemoveJobAt(index);
            }
            shellCollectJobs();
        }
        /* The command of `<(…)` counts if `$!` is it. */
        ShellProcSubChild *last_child = shellProcSubChildFind(gShellRuntime.last_bg_pid);
        if (last_child) {
            int signo = 0;
            (void)shellWaitForProcSub(last_child, &signo);
            if (signo > 0) {
                shellWaitInterrupted(signo);
                return makeVoid();
            }
        }
        gShellRuntime.finished_job_count = 0;
        if (keep_last) {
            gShellRuntime.finished_jobs[gShellRuntime.finished_job_count++] = last;
        }
        shellUpdateStatus(0);
        return makeVoid();
    }
    int status = 0;
    for (int i = 0; i < arg_count; ++i) {
        int signo = 0;
        pid = -1;
        status = shellWaitForOperand(vm, args[i], to_its_end, &signo, &pid);
        if (signo > 0) {
            shellWaitInterrupted(signo);
            return makeVoid();
        }
    }
    shellWaitSetPidVar(vm, pid_var, pid);
    shellUpdateStatus(status);
    return makeVoid();
}

Value vmBuiltinShellWaitForThread(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1) {
        runtimeError(vm, "WaitForThread: expected thread id");
        shellUpdateStatus(1);
        return makeVoid();
    }

    Value thread_value = args[0];
    Value converted = makeVoid();
    bool converted_valid = false;

    if (VALUE_TYPE(thread_value) == TYPE_STRING && AS_STRING(thread_value) && AS_STRING(thread_value)[0] != '\0') {
        const char *raw = AS_STRING(thread_value);
        const char *id_text = raw;
        const char *colon = strchr(raw, ':');
        if (colon && colon[1] != '\0') {
            id_text = colon + 1;
        }

        long parsed = 0;
        if (!shellParseLong(id_text, &parsed)) {
            runtimeError(vm, "WaitForThread: %s: invalid thread id", raw);
            shellUpdateStatus(1);
            return makeVoid();
        }
        converted = makeInt(parsed);
        thread_value = converted;
        converted_valid = true;
    }

    if (!(VALUE_TYPE(thread_value) == TYPE_THREAD || IS_INTLIKE(thread_value))) {
        runtimeError(vm, "WaitForThread: expected thread id");
        if (converted_valid) {
            freeValue(&converted);
        }
        shellUpdateStatus(1);
        return makeVoid();
    }

    long long thread_id = asI64(thread_value);
    if (thread_id <= 0 || thread_id > INT_MAX) {
        runtimeError(vm, "WaitForThread: %lld: invalid thread id", thread_id);
        if (converted_valid) {
            freeValue(&converted);
        }
        shellUpdateStatus(1);
        return makeVoid();
    }

    VM *thread_vm = vm;
    if (vm && vm->threadOwner) {
        thread_vm = vm->threadOwner;
    }

    // Every thread lives in the root VM's pool (thread_vm), whichever VM
    // spawned it; vmJoinThreadById waits as `vm`.
    bool joined = vmJoinThreadById(vm, (int)thread_id);
    if (!joined) {
        runtimeError(vm, "WaitForThread: %lld: invalid thread id", thread_id);
        if (converted_valid) {
            freeValue(&converted);
        }
        shellUpdateStatus(1);
        return makeVoid();
    }

    bool status_flag = true;
    bool consumed = false;
    if (vmThreadTakeResult(thread_vm, (int)thread_id, NULL, false, &status_flag, true)) {
        consumed = true;
    } else if (thread_vm && thread_vm != vm &&
               vmThreadTakeResult(vm, (int)thread_id, NULL, false, &status_flag, true)) {
        consumed = true;
        thread_vm = vm;
    }
    if (consumed) {
        shellUpdateStatus(status_flag ? 0 : 1);
    } else {
        shellUpdateStatus(0);
    }
    if (converted_valid) {
        freeValue(&converted);
    }
    return makeVoid();
}

Value vmBuiltinShellPsThreads(VM *vm, int arg_count, Value *args) {
    (void)arg_count;
    (void)args;

    VM *root = vm && vm->threadOwner ? vm->threadOwner : vm;
    Value stats_json = vmBuiltinThreadStatsJson(root, 0, NULL);
    const char *text = (VALUE_TYPE(stats_json) == TYPE_STRING && AS_STRING(stats_json)) ? AS_STRING(stats_json) : "[]";
    printf("%s\n", text);
    freeValue(&stats_json);
    shellUpdateStatus(0);
    return makeVoid();
}

#if !defined(PSCAL_TARGET_IOS)
Value vmBuiltinShellPs(VM *vm, int arg_count, Value *args) {
    (void)arg_count;
    (void)args;
    runtimeError(vm, "ps: synthetic process view is only available on iOS");
    shellUpdateStatus(1);
    return makeVoid();
}
#else
Value vmBuiltinShellPs(VM *vm, int arg_count, Value *args) {
    (void)vm;
    bool tree = false;
    for (int i = 0; i < arg_count; ++i) {
        if (VALUE_TYPE(args[i]) != TYPE_STRING || !AS_STRING(args[i])) {
            continue;
        }
        const char *opt = AS_STRING(args[i]);
        if (strcmp(opt, "--tree") == 0) {
            tree = true;
        } else if (strcmp(opt, "--flat") == 0) {
            tree = false;
        } else if (strcmp(opt, "--help") == 0 || strcmp(opt, "-h") == 0) {
            printf("lps [--tree|--flat]\n");
            printf("  Show PSCAL synthetic process list.\n");
            printf("  --flat (default) show flat list.\n");
            printf("  --tree render parent/child tree.\n");
            shellUpdateStatus(0);
            return makeVoid();
        } else {
            printf("lps: unknown option '%s'\n", opt);
            shellUpdateStatus(1);
            return makeVoid();
        }
    }
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[lps] begin tree=%d\n", (int)tree);
    }
    shellCollectJobs();
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[lps] jobs-collected count=%zu\n", gShellJobCount);
    }

    size_t snapshot_cap = vprocSnapshot(NULL, 0);
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[lps] snapshot-cap=%zu\n", snapshot_cap);
    }
    VProcSnapshot *snapshots = NULL;
    if (snapshot_cap > 0) {
        snapshots = (VProcSnapshot *)calloc(snapshot_cap, sizeof(VProcSnapshot));
    }
    size_t snapshot_count = snapshots ? vprocSnapshot(snapshots, snapshot_cap) : 0;
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[lps] snapshot-count=%zu\n", snapshot_count);
    }

    size_t seen_cap = snapshot_count + gShellJobCount * 2 + 4;
    pid_t *seen = (pid_t *)calloc(seen_cap ? seen_cap : 1, sizeof(pid_t));
    size_t seen_count = 0;

    if (tree) {
        printf("%-6s %-6s %-6s %-6s %-9s %-6s %-6s %s\n",
               "PID", "PPID", "PGID", "SID", "STATE", "UTIME", "STIME", "CMD");

        size_t row_cap = snapshot_count ? snapshot_count : 1;
        VProcTreeRow *rows = (VProcTreeRow *)calloc(row_cap, sizeof(VProcTreeRow));
        size_t row_count = rows ? vprocBuildTreeRows(snapshots, snapshot_count, rows, row_cap) : 0;
        if (rows && row_count > row_cap) {
            VProcTreeRow *grown = (VProcTreeRow *)realloc(rows, row_count * sizeof(VProcTreeRow));
            if (grown) {
                rows = grown;
                row_cap = row_count;
            }
            row_count = rows ? vprocBuildTreeRows(snapshots, snapshot_count, rows, row_cap) : 0;
        }

        if (rows) {
            for (size_t r = 0; r < row_count && r < row_cap; ++r) {
                const VProcTreeRow *row = &rows[r];
                if (!row || row->snapshot_index >= snapshot_count) {
                    continue;
                }
                const VProcSnapshot *snap = &snapshots[row->snapshot_index];
                if (!snap || snap->pid <= 0) {
                    continue;
                }
                ShellJob *job = shellFindJobByPid((pid_t)snap->pid);
                pid_t pgid = snap->pgid > 0 ? snap->pgid : ((job && job->pgid > 0) ? job->pgid : snap->pid);
                const char *cmd = shellPsCommandForEntry(job, snap);
                const char *state = shellPsStateForEntry(job, snap);
                shellPsPrintLineTree(snap, pgid, state, cmd, row->depth);
                if (seen && seen_count < seen_cap) {
                    seen[seen_count++] = (pid_t)snap->pid;
                }
            }
            free(rows);
        }
    } else {
        printf("%-6s %-6s %-9s %-6s %-6s %s\n", "PID", "PGID", "STATE", "UTIME", "STIME", "CMD");
        for (size_t i = 0; i < snapshot_count; ++i) {
            const VProcSnapshot *snap = &snapshots[i];
            if (!snap || snap->pid <= 0) {
                continue;
            }
            ShellJob *job = shellFindJobByPid((pid_t)snap->pid);
            pid_t pgid = snap->pgid > 0 ? snap->pgid : ((job && job->pgid > 0) ? job->pgid : snap->pid);
            const char *cmd = shellPsCommandForEntry(job, snap);
            const char *state = shellPsStateForEntry(job, snap);
            shellPsPrintLine((pid_t)snap->pid, pgid, state, snap->rusage_utime, snap->rusage_stime, cmd);
            if (seen && seen_count < seen_cap) {
                seen[seen_count++] = (pid_t)snap->pid;
            }
        }
    }

    for (size_t i = 0; i < gShellJobCount; ++i) {
        ShellJob *job = &gShellJobs[i];
        if (!job->pids || job->pid_count == 0) {
            continue;
        }
        for (size_t j = 0; j < job->pid_count; ++j) {
            pid_t pid = job->pids[j];
            if (pid <= 0) {
                continue;
            }
            bool already_seen = false;
            for (size_t k = 0; k < seen_count; ++k) {
                if (seen[k] == pid) {
                    already_seen = true;
                    break;
                }
            }
            if (already_seen) {
                continue;
            }
            pid_t pgid = job->pgid > 0 ? job->pgid : pid;
            const char *state = job->disowned ? "disowned"
                                              : (job->stopped ? "stopped"
                                                              : (job->running ? "running" : "exited"));
            const char *cmd = job->command ? job->command : "";
            shellPsPrintLine(pid, pgid, state, 0, 0, cmd);
        }
    }

    free(snapshots);
    free(seen);
    shellUpdateStatus(0);
    return makeVoid();
}

#endif

/* `builtin NAME` calls a VM builtin's handler itself, past the dispatch gate that
 * applies --deny to a program's calls, so it checks the list here: `exsh --deny
 * net` still ran `builtin DnsLookup` and `--deny sys` `builtin SystemInfo`. A
 * refusal fails the command, as an unknown builtin does, and the script goes on. */
static bool shellBuiltinDeniedByPolicy(VM *vm, const char *name) {
    if (!pscalFxPolicyActive()) return false;
    EffectMask mask = pscalBuiltinNameEffectMaskLive(name);
    EffectMask denied = pscalFxEffectiveDeniedMask();
    if (!(mask & denied)) return false;
    int id = getVmBuiltinID(name);
    const char *canonical = id >= 0 ? getVmBuiltinNameById(id) : name;
    if (pscalFxBuiltinIsDenyExempt(canonical)) return false;
    static const struct { EffectMask bit; const char *flag; } kClasses[] = {
        {FX_IO, "io"}, {FX_NET, "net"}, {FX_PROC, "proc"}, {FX_CLOCK, "clock"},
        {FX_RANDOM, "random"}, {FX_EXT, "ext"}, {FX_SYS, "sys"},
    };
    const char *flag = "?";
    for (size_t i = 0; i < sizeof(kClasses) / sizeof(kClasses[0]); i++) {
        if (mask & denied & kClasses[i].bit) {
            flag = kClasses[i].flag;
            break;
        }
    }
    runtimeError(vm, "builtin: %s denied by --deny %s in this run", name, flag);
    return true;
}

Value vmBuiltinShellBuiltin(VM *vm, int arg_count, Value *args) {
    int first = 0;
    if (!shellSkipOptions(vm, "builtin", arg_count, args, &first)) {
        return makeVoid();
    }
    args += first;
    arg_count -= first;
    if (arg_count == 0) {
        shellUpdateStatus(0);
        return makeVoid();
    }
    const char *word = shellWordAt(arg_count, args, 0);
    const char *name = word ? word : "";
    /* [ is test wanting its ], which it knows by the name it runs under. */
    bool is_bracket = strcmp(name, "[") == 0;
    VmBuiltinFn handler = *name && !shellRuntimeBuiltinDisabled(name) ? getVmBuiltinHandler(is_bracket ? "test" : name) : NULL;
    if (!handler) {
        shellReportRecoverableError(vm, true, "builtin: %s: not a shell builtin", name);
        shellUpdateStatus(1);
        return makeVoid();
    }
    if (shellBuiltinDeniedByPolicy(vm, is_bracket ? "test" : name)) {
        shellUpdateStatus(1);
        return makeVoid();
    }

    int call_argc = arg_count - 1;
    Value *call_args = NULL;
    if (call_argc > 0) {
        call_args = (Value *)calloc((size_t)call_argc, sizeof(Value));
        if (!call_args) {
            runtimeError(vm, "builtin: out of memory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        for (int i = 0; i < call_argc; ++i) {
            Value src = args[i + 1];
            if (VALUE_TYPE(src) == TYPE_STRING && AS_STRING(src)) {
                call_args[i] = shellConvertBuiltinArgument(AS_STRING(src));
            } else if (VALUE_TYPE(src) == TYPE_NIL) {
                call_args[i] = makeNil();
            } else {
                call_args[i] = makeString("");
            }
        }
    }

    unsigned long status_version = gShellRuntime.status_version;
    int previous_status = shellRuntimeLastStatus();
    const char *previous_name = shellRuntimeCurrentCommandName();
    if (is_bracket) {
        shellRuntimeSetCurrentCommandName("[");
    }
    Value result = handler(vm, call_argc, call_args);
    if (is_bracket) {
        shellRuntimeSetCurrentCommandName(previous_name);
    }

    if (call_args) {
        for (int i = 0; i < call_argc; ++i) {
            freeValue(&call_args[i]);
        }
        free(call_args);
    }

    /*
     * Shell builtins historically report success by default, with individual
     * helpers only overriding the exit status when they hit an error.  The
     * shell runtime used to leave gShellRuntime.last_status untouched before
     * dispatching the builtin which meant a prior non-zero status would leak
     * through and make every subsequent builtin appear to fail.  Scripts such
     * as the threaded Sierpinski demo rely on checking the builtin exit code,
     * so we normalise the status to success afterwards when the handler didn't
     * touch it.
     */
    bool status_untouched = (gShellRuntime.status_version == status_version);
    int status = shellRuntimeLastStatus();
    if (vm && vm->abort_requested && (status_untouched || status == previous_status)) {
        status = 1;
        shellUpdateStatus(1);
    } else if (status_untouched && status != 0) {
        status = 0;
        shellUpdateStatus(0);
    }

    if (status == 0 && VALUE_TYPE(result) != TYPE_VOID) {
        printValueToStream(result, stdout);
        fputc('\n', stdout);
    }
    shellCheckBuiltinOutput(vm, name);

    freeValue(&result);
    return makeVoid();
}

static void shellLoopFreeWordList(char **words, size_t count) {
    if (!words) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(words[i]);
    }
    free(words);
}

static bool shellLoopAppendWord(char ***list, size_t *count, size_t *capacity, const char *value) {
    if (!list || !count || !capacity) {
        return false;
    }
    if (*count == *capacity) {
        size_t new_capacity = (*capacity == 0) ? 4 : (*capacity * 2);
        char **resized = (char **)realloc(*list, new_capacity * sizeof(char *));
        if (!resized) {
            return false;
        }
        *list = resized;
        *capacity = new_capacity;
    }
    char *copy = strdup(value ? value : "");
    if (!copy) {
        return false;
    }
    (*list)[*count] = copy;
    (*count)++;
    return true;
}

static bool shellLoopExpandEncodedWords(const char *const *encoded_words,
                                        size_t encoded_count,
                                        char ***out_words,
                                        size_t *out_count) {
    if (out_words) {
        *out_words = NULL;
    }
    if (out_count) {
        *out_count = 0;
    }
    char **words = NULL;
    size_t count = 0;
    size_t capacity = 0;

    for (size_t i = 0; i < encoded_count; ++i) {
        const char *spec = encoded_words[i] ? encoded_words[i] : "";
        const char *text = spec;
        const char *word_meta = NULL;
        size_t word_meta_len = 0;
        uint8_t word_flags = 0;
        if (!shellDecodeWordSpec(spec, &text, &word_flags, &word_meta, &word_meta_len)) {
            text = spec;
            word_flags = 0;
            word_meta = NULL;
            word_meta_len = 0;
        }
        ShellStringArray fields = (ShellStringArray){0};
        bool ok = shellExpandWordFields(text, word_flags, word_meta, word_meta_len, true, &fields);
        for (size_t f = 0; f < fields.count && ok; ++f) {
            ok = shellLoopAppendWord(&words, &count, &capacity, fields.items[f]);
        }
        shellStringArrayFree(&fields);
        if (!ok) {
            shellLoopFreeWordList(words, count);
            return false;
        }
    }

    if (out_words) {
        *out_words = words;
    } else {
        shellLoopFreeWordList(words, count);
    }
    if (out_count) {
        *out_count = out_words ? count : 0;
    }
    return true;
}

/* `$_` is the last word of the last command. */
static void shellNoteLastWord(const char *word) {
    if (gShellLastWord && strcmp(gShellLastWord, word) == 0) {
        return;
    }
    char *copy = strdup(word);
    if (copy) {
        free(gShellLastWord);
        gShellLastWord = copy;
    }
}

static int shellLoopEvaluateTest(VM *vm, const ShellLoopCommand *command) {
    bool is_bracket = command->kind == SHELL_LOOP_COMMAND_BRACKET;
    char **words = NULL;
    size_t count = 0;
    int status = 1;
    gShellExpansionFailed = false;
    if (shellLoopExpandEncodedWords((const char *const *)command->words, command->word_count, &words, &count) &&
        count > 0 && !gShellExpansionFailed) {
        const char **argv = (const char **)(count > 1 ? &words[1] : NULL);
        int argc = (int)count - 1;
        bool result = false;
        if (shellBuiltinTestFastEval(argv, argc, is_bracket, &result)) {
            status = result ? 0 : 1;
        } else {
            status = shellTestEvaluateSlowly(vm, words[0], argv, argc - (is_bracket ? 1 : 0), is_bracket);
        }
        shellNoteLastWord(words[count - 1]);
    }
    shellLoopFreeWordList(words, count);
    return status;
}

static const char *shellLoopCommandName(const ShellLoopCommand *command) {
    switch (command->kind) {
        case SHELL_LOOP_COMMAND_COLON:
            return ":";
        case SHELL_LOOP_COMMAND_TRUE:
            return "true";
        case SHELL_LOOP_COMMAND_FALSE:
            return "false";
        case SHELL_LOOP_COMMAND_TEST:
            return "test";
        case SHELL_LOOP_COMMAND_BRACKET:
            return "[";
        default:
            return NULL;
    }
}

/* Whether it has to run as any other command does: `set -x` shows it, a DEBUG trap runs before it,
 * and the script may have a function or an alias of its name. */
static bool shellLoopCommandNeedsCall(ShellLoopCommand *command) {
    if (gShellRuntime.xtrace_enabled || shellCompoundIsWatched()) {
        return true;
    }
    const char *name = shellLoopCommandName(command);
    if (!name) {
        return false;
    }
    unsigned changes = gShellFunctionChanges;
    if (command->functions_seen != changes) {
        command->functions_seen = changes;
        command->is_function = shellFunctionIsDefined(name);
    }
    return command->is_function || (gShellAliasCount > 0 && shellRuntimeAliasExpands(name));
}

/* The calls it would have been compiled to. A function can start loops of its own, which moves the
 * frame the command is in. */
static void shellLoopCallCommand(VM *vm, const ShellLoopCommand *command) {
    bool is_arithmetic = command->kind == SHELL_LOOP_COMMAND_ARITH;
    size_t word_count = command->word_count;
    Value *args = (Value *)calloc(word_count + 1, sizeof(Value));
    if (!args) {
        runtimeError(vm, "shell loop: out of memory");
        shellUpdateStatus(1);
        return;
    }
    char meta[64];
    snprintf(meta, sizeof(meta), "bg=0;pipe=0;head=1;tail=1;line=%d;col=0", command->line);
    args[0] = makeString(meta);
    for (size_t i = 0; i < word_count; ++i) {
        args[i + 1] = makeString(command->words[i]);
    }
    Value stages = makeString("stages=1;negated=0;merge=0");
    Value result = vmBuiltinShellPipeline(vm, 1, &stages);
    freeValue(&stages);
    freeValue(&result);
    result = is_arithmetic ? vmBuiltinShellArithmetic(vm, (int)word_count + 1, args)
                           : vmBuiltinShellExec(vm, (int)word_count + 1, args);
    freeValue(&result);
    for (size_t i = 0; i <= word_count; ++i) {
        freeValue(&args[i]);
    }
    free(args);
}

/* Runs a loop's condition, or the one command of its body, and leaves its status as the shell's. */
static void shellLoopRunCommand(VM *vm, ShellLoopCommand *command) {
    if (shellLoopCommandNeedsCall(command)) {
        shellLoopCallCommand(vm, command);
        return;
    }
    VM *previous_vm = shellSwapCurrentVm(vm);
    if (gShellJobCount > 0) {
        shellCollectJobs();
    }
    gShellRuntime.commands_run++;
    if (command->line > 0) {
        gShellCurrentCommandLine = command->line;
    }
    int status = 1;
    switch (command->kind) {
        case SHELL_LOOP_COMMAND_ARITH:
            if (command->word_count > 0) {
                shellBuiltinArithmeticFastEval(command->words[0], &status);
            }
            break;
        case SHELL_LOOP_COMMAND_TEST:
        case SHELL_LOOP_COMMAND_BRACKET:
            status = shellLoopEvaluateTest(vm, command);
            break;
        default:
            status = command->kind == SHELL_LOOP_COMMAND_FALSE ? 1 : 0;
            shellNoteLastWord(shellLoopCommandName(command));
            break;
    }
    shellUpdateStatus(status);
    gShellPipeStatusFresh = false;
    shellNotePipeStatus();
    shellRestoreCurrentVm(previous_vm);
}

/* Whether the loop goes on to its body. */
static bool shellLoopRunCondition(VM *vm, ShellLoopFrame *frame) {
    bool until = frame->kind == SHELL_LOOP_KIND_UNTIL;
    shellRuntimeEnterCondition();
    shellLoopRunCommand(vm, &frame->condition);
    /* What a command in a condition leaves for `set -e` is taken back, as after any condition. */
    (void)vmHostShellLastStatus(vm);
    bool holds = gShellRuntime.last_status == 0;
    shellRuntimeLeaveCondition();
    /* A function or a trap may have ended the shell, and the body would replace its status. */
    return holds != until && !gShellExitRequested;
}

/* A signal's trap acts on the chunk it broke into, and that is this one: a function's body or a
 * subshell's runs in a VM the last command to run around it did not name. */
static void shellLoopTakeSignals(VM *vm) {
    VM *previous_vm = shellSwapCurrentVm(vm);
    shellRuntimeProcessPendingSignals();
    shellRestoreCurrentVm(previous_vm);
}

/* What `set -e` or an ERR trap makes of the body's last command. It comes before the loop's next
 * step, whose own status would take that failure's place, and finds the loop where it stood. */
static void shellLoopSettleFailure(VM *vm) {
    if (!gShellRuntime.errexit_pending || gShellExitRequested || gShellReturnPending || gShellDiscardPending) {
        return;
    }
    VM *previous_vm = shellSwapCurrentVm(vm);
    bool aborting = vm && vm->abort_requested;
    gShellRuntime.errexit_defer_active = false;
    shellRuntimeMaybeRequestPendingExit(vm);
    if (vm) {
        /* CALL_HOST takes an abort for an error; exit_requested alone ends the chunk. */
        vm->abort_requested = aborting;
    }
    shellRestoreCurrentVm(previous_vm);
}

/* False when the loop is not to run its next command: a trap has just ended the shell, whose status
 * that would replace, or the loop started while the body around it was being skipped. */
static ShellLoopFrame *shellLoopNextCommand(VM *vm) {
    shellLoopTakeSignals(vm);
    ShellLoopFrame *frame = shellLoopTop();
    return gShellExitRequested || !frame || frame->keep_status ? NULL : frame;
}

Value vmHostShellLoopCheckCondition(VM *vm) {
    ShellLoopFrame *frame = shellLoopNextCommand(vm);
    return makeBoolean(frame && shellLoopRunCondition(vm, frame));
}

Value vmHostShellLoopExecuteBody(VM *vm) {
    ShellLoopFrame *frame = shellLoopNextCommand(vm);
    if (!frame) {
        return makeBoolean(false);
    }
    shellLoopRunCommand(vm, &frame->body);
    return vmHostShellLoopAdvance(vm);
}

Value vmHostShellLoopCheckBody(VM *vm) {
    ShellLoopFrame *frame = shellLoopNextCommand(vm);
    if (!frame || !shellLoopRunCondition(vm, frame)) {
        return makeBoolean(false);
    }
    frame = shellLoopTop();
    if (!frame) {
        return makeBoolean(false);
    }
    shellLoopRunCommand(vm, &frame->body);
    return vmHostShellLoopAdvance(vm);
}

Value vmHostShellLastStatus(VM *vm) {
    (void)vm;
    if (gShellRuntime.errexit_pending) {
        gShellRuntime.errexit_pending = false;
        gShellRuntime.errexit_defer_active = false;
        shellRuntimeConsumeExitRequested();
        if (gShellCurrentVm) {
            gShellCurrentVm->exit_requested = false;
            gShellCurrentVm->abort_requested = false;
            gShellCurrentVm->current_builtin_name = NULL;
        }
    }
    return makeInt(gShellRuntime.last_status);
}

Value vmHostShellLoopIsReady(VM *vm) {
    shellLoopTakeSignals(vm);
    ShellLoopFrame *frame = shellLoopTop();
    if ((gShellExitRequested || gShellRuntime.break_requested) && frame) {
        frame->break_pending = true;
        frame->continue_pending = false;
        frame->skip_body = true;
        gShellRuntime.break_requested = true;
        gShellRuntime.break_requested_levels = (int)gShellLoopStackSize;
        return makeBoolean(false);
    }
    bool ready = false;
    if (frame) {
        if (frame->break_pending) {
            ready = false;
        } else if (frame->kind == SHELL_LOOP_KIND_FOR) {
            ready = frame->for_active && !frame->skip_body;
        } else if (frame->kind == SHELL_LOOP_KIND_CFOR) {
            /* Skipping: the condition would overwrite the status of what caused it. */
            bool condition_ready = false;
            if (frame->skip_body) {
                ready = false;
            } else if (!shellLoopEvaluateCForCondition(frame, &condition_ready)) {
                frame->skip_body = true;
                frame->break_pending = true;
                shellLoopCForFailed(frame);
                ready = false;
            } else {
                ready = condition_ready;
            }
        } else {
            ready = !frame->skip_body;
        }
    }
    return makeBoolean(ready);
}

Value vmHostShellLoopAdvance(VM *vm) {
    shellLoopTakeSignals(vm);
    ShellLoopFrame *frame = shellLoopTop();
    if (!frame) {
        return makeBoolean(false);
    }
    /* Started while a body around it was being skipped: nothing in it runs, so `while :`
     * would go round for good, `break` included. */
    if (frame->keep_status) {
        frame->for_active = false;
        return makeBoolean(false);
    }
    shellLoopSettleFailure(vm);
    if (gShellReturnPending || gShellDiscardPending) {
        return makeBoolean(false);
    }
    frame->status = gShellRuntime.last_status;

    if (gShellExitRequested || gShellRuntime.break_requested) {
        frame->break_pending = true;
    }
    if (frame->break_pending) {
        frame->break_pending = false;
        frame->continue_pending = false;
        frame->skip_body = false;
        frame->for_active = false;
        /* This loop has taken its share. It stayed set for as long as any loop was open,
         * which ended the loops around this one and killed what they started. */
        if (gShellRuntime.break_requested && --gShellRuntime.break_requested_levels <= 0) {
            gShellRuntime.break_requested = false;
            gShellRuntime.break_requested_levels = 0;
        }
        shellMaybeResetPipeline();
        return makeBoolean(false);
    }

    if (frame->continue_pending) {
        frame->continue_pending = false;
    }

    bool should_continue = true;
    if (frame->kind == SHELL_LOOP_KIND_FOR && frame->is_select) {
        /* An empty $REPLY, which the body may leave, asks for the menu as an empty answer does. */
        const char *reply = shellSafeGetenv("REPLY");
        frame->shows_menu = reply && !*reply;
        VM *previous_vm = shellSwapCurrentVm(vm);
        should_continue = shellSelectNext(vm, frame);
        shellRestoreCurrentVm(previous_vm);
    } else if (frame->kind == SHELL_LOOP_KIND_FOR) {
        if (frame->for_index < frame->for_count) {
            if (frame->trace_header) {
                shellLoopTellHeader(frame);
            }
            if (!shellAssignLoopVariable(vm, frame->for_variable, frame->for_values[frame->for_index])) {
                frame->status = 1;
                shellUpdateStatus(1);
                frame->skip_body = false;
                frame->for_active = false;
                shellMaybeResetPipeline();
                return makeBoolean(false);
            }
            frame->for_index++;
            frame->for_active = true;
            should_continue = true;
        } else {
            frame->for_active = false;
            should_continue = false;
        }
    } else if (frame->kind == SHELL_LOOP_KIND_CFOR) {
        if (!shellLoopExecuteCForUpdate(frame)) {
            shellLoopCForFailed(frame);
            frame->skip_body = false;
            frame->break_pending = true;
            shellMaybeResetPipeline();
            return makeBoolean(false);
        }
        bool condition_ready = false;
        if (!shellLoopEvaluateCForCondition(frame, &condition_ready)) {
            shellLoopCForFailed(frame);
            frame->skip_body = false;
            frame->break_pending = true;
            shellMaybeResetPipeline();
            return makeBoolean(false);
        }
        should_continue = condition_ready;
        shellLoopRestoreStatus(frame->status);
    }

    frame->skip_body = false;
    shellMaybeResetPipeline();
    return makeBoolean(should_continue);
}

Value vmHostShellPollJobs(VM *vm) {
    (void)vm;
    return makeInt(shellCollectJobs());
}

bool shellRuntimeConsumeExitRequested(void) {
    bool requested = gShellExitRequested;
    gShellExitRequested = false;
    return requested;
}

int shellRuntimeLastStatus(void) {
    return gShellRuntime.last_status;
}
