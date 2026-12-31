/* Auto-generated include: word expansion and substitution logic. Included from shell.c. */
#if defined(PSCAL_TARGET_IOS)
#include "smallclue/smallclue.h"
#undef stdin
#undef stdout
#undef stderr
#define stdin shellVprocStdin()
#define stdout shellVprocStdout()
#define stderr shellVprocStderr()
#endif
#if !defined(PSCAL_TAB_TITLE_SUPPORT)
#if defined(PSCAL_TARGET_IOS) || (defined(TARGET_OS_MACCATALYST) && TARGET_OS_MACCATALYST)
#define PSCAL_TAB_TITLE_SUPPORT 1
#endif
#endif

static char *shellExpandWord(const char *text,
                             uint8_t flags,
                             const char *meta,
                             size_t meta_len,
                             bool **out_quoted_map,
                             size_t *out_quoted_len,
                             bool *out_array_zero);
static char *shellExpandWhole(const char *text, uint8_t flags, const char *meta, size_t meta_len, bool **out_quoted_map,
                              size_t *out_quoted_len);
static bool shellArithmeticEvaluate(const char *expr, long long *out_value, const char *label);

static char *shellNormalizeDollarCommandInline(const char *command, size_t len) {
    if (!command) {
        return NULL;
    }
    char *out = (char *)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = command[i];
        if (c == SHELL_QUOTE_MARK_SINGLE) {
            out[j++] = '\'';
            continue;
        }
        if (c == SHELL_QUOTE_MARK_DOUBLE) {
            out[j++] = '"';
            continue;
        }
        if (c == '\\' && i + 1 < len && command[i + 1] == '\n') {
            i++;
            continue;
        }
        out[j++] = c;
    }
    out[j] = '\0';
    char *shrunk = (char *)realloc(out, j + 1);
    return shrunk ? shrunk : out;
}

static char *shellNormalizeBacktickCommandInline(const char *command, size_t len) {
    if (!command) {
        return NULL;
    }
    char *out = (char *)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = command[i];
        if (c == SHELL_QUOTE_MARK_SINGLE) {
            out[j++] = '\'';
            continue;
        }
        if (c == SHELL_QUOTE_MARK_DOUBLE) {
            out[j++] = '"';
            continue;
        }
        if (c == '\\' && i + 1 < len) {
            char next = command[i + 1];
            if (next == '\n') {
                i++;
                continue;
            }
            if (next == '\\' || next == '`' || next == '$') {
                out[j++] = next;
                i++;
                continue;
            }
        }
        out[j++] = c;
    }
    out[j] = '\0';
    char *shrunk = (char *)realloc(out, j + 1);
    return shrunk ? shrunk : out;
}

static bool shellParseInlineDollarCommand(const char *text,
                                         size_t start,
                                         size_t text_len,
                                         size_t *out_span,
                                         char **out_command) {
    if (!text || start + 1 >= text_len || text[start] != '$' || text[start + 1] != '(') {
        return false;
    }
    size_t stop = shellScanDollarParen(text, text_len, start + 2);
    if (stop == SHELL_SCAN_UNTERMINATED) {
        return false;
    }
    size_t i = stop - 1;
    size_t span = (i + 1) - start;
    if (out_span) {
        *out_span = span;
    }
    if (out_command) {
        size_t inner_start = start + 2;
        size_t inner_len = i - inner_start;
        *out_command = shellNormalizeDollarCommandInline(text + inner_start, inner_len);
        if (!*out_command) {
            return false;
        }
    }
    return true;
}

static bool shellParseInlineBacktickCommand(const char *text,
                                            size_t start,
                                            size_t text_len,
                                            size_t *out_span,
                                            char **out_command) {
    if (!text || start >= text_len || text[start] != '`') {
        return false;
    }
    size_t i = start + 1;
    while (i < text_len) {
        char c = text[i];
        if (c == '`') {
            break;
        }
        if (c == '\\' && i + 1 < text_len) {
            i += 2;
            continue;
        }
        i++;
    }
    if (i >= text_len || text[i] != '`') {
        return false;
    }
    size_t span = (i + 1) - start;
    if (out_span) {
        *out_span = span;
    }
    if (out_command) {
        size_t inner_len = (i - start) - 1;
        *out_command = shellNormalizeBacktickCommandInline(text + start + 1, inner_len);
        if (!*out_command) {
            return false;
        }
    }
    return true;
}

/* Not encoded in a word: only shellExpandHereDocument passes it. */
#define SHELL_WORD_FLAG_HERE_DOCUMENT (1 << 6)

/* Marks a value so a builtin can tell `declare a=(x)` from `declare a="(x)"`. */
#define SHELL_ARRAY_LITERAL_MARK '\x1f'

static void shellSubshellResetState(pid_t dollar_pid);

/* fork, with every signal held back in the child until it calls sigprocmask with `before`. One that
 * came while the child still had the shell's handlers ran them there and was gone, so that after
 * `trap ... TERM` most of `cmd & kill $!` never reached cmd. */
static pid_t shellForkHoldingSignals(sigset_t *before) {
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, before);
    pid_t child = fork();
    if (child != 0) {
        int err = errno;
        pthread_sigmask(SIG_SETMASK, before, NULL);
        errno = err;
    }
    return child;
}

#include "shell_parameter.inc"

static char *shellExpandHereDocument(const char *body, bool quoted) {
    if (quoted) {
        return body ? strdup(body) : strdup("");
    }
    const ShellStarStyle outer = gShellWordContext.star;
    gShellWordContext.star = SHELL_STAR_HERE_DOCUMENT;
    char *expanded = shellExpandWord(body,
                                     SHELL_WORD_FLAG_HAS_ARITHMETIC | SHELL_WORD_FLAG_HERE_DOCUMENT,
                                     NULL, 0, NULL, NULL, NULL);
    gShellWordContext.star = outer;
    shellFlattenArraySeparators(expanded);
    return expanded;
}

/* <(cmd) and >(cmd). The command gets a pipe and the word a /dev/fd path, as on Linux. On a host
 * the command is a forked child. On iOS it is a job nobody is told about, on a thread and a task
 * of its own, and the pipe is an in-process one in slots of the two tasks. */
typedef struct {
    int fd;
    VM *owner;
} ShellProcSub;

static PSCAL_THREAD_LOCAL ShellProcSub *gShellProcSubs = NULL;
static PSCAL_THREAD_LOCAL size_t gShellProcSubCount = 0;
/* The next job started on this thread is such a command, and gets no number. */
static PSCAL_THREAD_LOCAL bool gShellProcSubStarting = false;
#if defined(PSCAL_TARGET_IOS)
static PSCAL_THREAD_LOCAL pid_t gShellProcSubStarted = -1;
#endif

static bool shellProcSubRemember(ShellProcSub entry) {
    ShellProcSub *grown = (ShellProcSub *)realloc(gShellProcSubs, (gShellProcSubCount + 1) * sizeof(ShellProcSub));
    if (!grown) {
        return false;
    }
    gShellProcSubs = grown;
    gShellProcSubs[gShellProcSubCount++] = entry;
    return true;
}

/* The commands that were started for `<(…)`. They are no jobs, but `$!` is the last of them and `wait $!` gives its
 * status, and until they have been waited for they stay in the process table. */
typedef struct {
    pid_t pid;
    int status;
    bool over;
} ShellProcSubChild;

enum { SHELL_PROC_SUB_CHILDREN = 64 };
static PSCAL_THREAD_LOCAL ShellProcSubChild *gShellProcSubChildren = NULL;
static PSCAL_THREAD_LOCAL size_t gShellProcSubChildCount = 0;

static void shellProcSubChildStarted(pid_t pid) {
    gShellRuntime.last_bg_pid = pid;
    if (!gShellProcSubChildren) {
        gShellProcSubChildren = (ShellProcSubChild *)calloc(SHELL_PROC_SUB_CHILDREN, sizeof(ShellProcSubChild));
    }
    if (!gShellProcSubChildren) {
        return;
    }
    if (gShellProcSubChildCount == SHELL_PROC_SUB_CHILDREN) {
        /* The oldest that is over goes, else the oldest. */
        size_t gone = 0;
        while (gone < gShellProcSubChildCount && !gShellProcSubChildren[gone].over) {
            gone++;
        }
        gone = gone < gShellProcSubChildCount ? gone : 0;
        gShellProcSubChildCount--;
        memmove(&gShellProcSubChildren[gone], &gShellProcSubChildren[gone + 1],
                (gShellProcSubChildCount - gone) * sizeof(ShellProcSubChild));
    }
    gShellProcSubChildren[gShellProcSubChildCount++] = (ShellProcSubChild){.pid = pid};
}

static ShellProcSubChild *shellProcSubChildFind(pid_t pid) {
    for (size_t i = gShellProcSubChildCount; i > 0; --i) {
        if (gShellProcSubChildren[i - 1].pid == pid) {
            return &gShellProcSubChildren[i - 1];
        }
    }
    return NULL;
}

static void shellProcSubChildEnded(ShellProcSubChild *child, int raw_status) {
    child->status = WIFSIGNALED(raw_status) ? 128 + WTERMSIG(raw_status) : WEXITSTATUS(raw_status);
    child->over = true;
}

static void shellProcSubCollect(void) {
    for (size_t i = 0; i < gShellProcSubChildCount; ++i) {
        ShellProcSubChild *child = &gShellProcSubChildren[i];
        int status = 0;
        if (!child->over && vprocWaitPidShim(child->pid, &status, WNOHANG) == child->pid) {
            shellProcSubChildEnded(child, status);
        }
    }
}

static int shellProcSubRun(const char *source, const char *label) {
    ShellRunOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.no_cache = 1;
    opts.quiet = true;
    opts.suppress_warnings = true;
    opts.exit_on_signal = shellRuntimeExitOnSignal();
    const char *frontend = shellRuntimeGetArg0();
    opts.frontend_path = frontend ? frontend : "exsh";
    opts.first_line = gShellCurrentCommandLine;
    opts.is_substitution = true;
#if defined(PSCAL_TARGET_IOS)
    opts.runs_as_job = true;
#endif
    bool exit_requested = false;
    gShellRuntime.trace_level++;
    int status = shellRunSource(source, label, &opts, &exit_requested);
    gShellRuntime.trace_level--;
    return status;
}

#if defined(PSCAL_TARGET_IOS)
/* A pipe's end in a slot clear of what a script picks for itself. What this task starts gets it,
 * as across a fork, or a program could not open the name it was given. */
static int shellProcSubSlot(VProc *vp, struct pscal_fd *end) {
    int low = vprocInsertPscalFd(vp, end);
    /* The table retains. */
    pscal_fd_close(end);
    if (low < 0) {
        return -1;
    }
    int slot = vprocDupAbove(vp, low, 64);
    vprocClose(vp, low);
    if (slot >= 0) {
        vprocMarkFdInherited(vp, slot);
    }
    return slot;
}
#endif

static char *shellProcessSubstitution(char direction, const char *command) {
    fflush(stdout);
    fflush(stderr);
#if defined(PSCAL_TARGET_IOS)
    VProc *vp = vprocCurrent();
    struct pscal_fd *read_end = NULL;
    struct pscal_fd *write_end = NULL;
    if (!vp || vprocCreateInprocPipe(&read_end, &write_end) != 0) {
        shellReportRecoverableError(gShellCurrentVm, true, "process substitution: %s",
                                    vp ? strerror(errno) : "no task to run it in");
        return NULL;
    }
    int keep = shellProcSubSlot(vp, direction == '<' ? read_end : write_end);
    int give = shellProcSubSlot(vp, direction == '<' ? write_end : read_end);
    /* The command's own end goes on its stdio, and it holds no other pipe's: those commands end
     * when they are done with, not when this one is. */
    size_t size = strlen(command) + 64 + gShellProcSubCount * 16;
    char *script = (char *)malloc(size);
    if (keep < 0 || give < 0 || !script) {
        shellReportRecoverableError(gShellCurrentVm, true, "process substitution: %s", strerror(ENOMEM));
        free(script);
        if (keep >= 0) {
            vprocClose(vp, keep);
        }
        if (give >= 0) {
            vprocClose(vp, give);
        }
        return NULL;
    }
    size_t used = (size_t)snprintf(script, size, "{ %s\n} %s&%d %d>&- %d>&-", command, direction == '<' ? ">" : "<",
                                   give, give, keep);
    for (size_t i = 0; i < gShellProcSubCount; ++i) {
        used += (size_t)snprintf(script + used, size - used, " %d>&-", gShellProcSubs[i].fd);
    }
    snprintf(script + used, size - used, " &");
    int saved_status = gShellRuntime.last_status;
    gShellProcSubStarting = true;
    gShellProcSubStarted = -1;
    shellProcSubRun(script, "<process-substitution>");
    gShellProcSubStarting = false;
    if (gShellProcSubStarted > 0) {
        shellProcSubChildStarted(gShellProcSubStarted);
    }
    shellUpdateStatus(saved_status);
    free(script);
    /* The job took its copy when it started. */
    vprocClose(vp, give);
    ShellProcSub entry = {.fd = keep, .owner = gShellCurrentVm};
    shellProcSubRemember(entry);
    char path[64];
    snprintf(path, sizeof(path), "/dev/fd/%d", keep);
    return strdup(path);
#else
    int fds[2];
    if (pipe(fds) != 0) {
        shellReportRecoverableError(gShellCurrentVm, true, "process substitution: %s", strerror(errno));
        return NULL;
    }
    /* Out of the numbers a script names: `exec 3< <(cmd)` opens this path onto 3, and what goes
     * when the command is done must not be 3. Not close-on-exec, as what the command starts opens
     * the path too. */
    for (int i = 0; i < 2; ++i) {
        int high = fcntl(fds[i], F_DUPFD, SHELL_OWN_FD_MIN);
        if (high >= 0) {
            close(fds[i]);
            fds[i] = high;
        }
    }
    pid_t pid;
    unsigned fork_wait = 1;
    sigset_t mask;
    while ((pid = shellForkHoldingSignals(&mask)) < 0 && shellWaitToFork(errno, &fork_wait, false)) {
    }
    if (pid < 0) {
        shellReportRecoverableError(gShellCurrentVm, true, "process substitution: %s", strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return NULL;
    }
    if (pid == 0) {
        for (size_t i = 0; i < gShellProcSubCount; ++i) {
            if (gShellProcSubs[i].fd >= 0) {
                close(gShellProcSubs[i].fd);
            }
        }
        gShellProcSubCount = 0;
        gShellProcSubChildCount = 0;
        dup2(direction == '<' ? fds[1] : fds[0], direction == '<' ? STDOUT_FILENO : STDIN_FILENO);
        close(fds[0]);
        close(fds[1]);
        /* Copies of the shell's jobs, as in a command substitution: bash's child sees them too,
         * and they are nobody's to wait for. */
        ShellJob *jobs = gShellJobs;
        size_t job_count = gShellJobCount;
        size_t finished_count = gShellRuntime.finished_job_count;
        gShellJobs = NULL;
        gShellJobCount = 0;
        shellSubshellResetState(shellRuntimeDollarPid());
        gShellJobs = jobs;
        gShellJobCount = job_count;
        gShellRuntime.finished_job_count = finished_count;
        for (size_t i = 0; i < job_count; ++i) {
            jobs[i].inherited = true;
        }
        sigprocmask(SIG_SETMASK, &mask, NULL);
        int status = shellProcSubRun(command, "<process-substitution>");
        fflush(stdout);
        fflush(stderr);
        _exit(status);
    }
    int keep = direction == '<' ? fds[0] : fds[1];
    close(direction == '<' ? fds[1] : fds[0]);
    ShellProcSub entry = {.fd = keep, .owner = gShellCurrentVm};
    shellProcSubRemember(entry);
    shellProcSubChildStarted(pid);
    char path[64];
    snprintf(path, sizeof(path), "/dev/fd/%d", keep);
    return strdup(path);
#endif
}

/* The command that named them is done. What it opened it holds on its own. */
static void shellProcessSubstitutionsFinish(VM *vm) {
#if defined(PSCAL_TARGET_IOS)
    /* A stage on a thread may not have taken its copy of the slot yet. */
    if (gShellRuntime.pipeline.active && gShellRuntime.pipeline.stage_count > 1) {
        return;
    }
#endif
    size_t kept = 0;
    for (size_t i = 0; i < gShellProcSubCount; ++i) {
        ShellProcSub *entry = &gShellProcSubs[i];
        if (entry->owner != vm) {
            gShellProcSubs[kept++] = *entry;
            continue;
        }
        if (entry->fd >= 0) {
            close(entry->fd);
        }
    }
    gShellProcSubCount = kept;
    shellProcSubCollect();
}

static char *shellExpandParameterEx(const char *input,
                                    bool in_double,
                                    size_t *out_consumed,
                                    bool *out_is_array_expansion,
                                    size_t *out_array_count,
                                    bool **out_map,
                                    size_t *out_map_len) {
    if (out_is_array_expansion) {
        *out_is_array_expansion = false;
    }
    if (out_array_count) {
        *out_array_count = 0;
    }
    if (out_consumed) {
        *out_consumed = 0;
    }
    if (out_map) {
        *out_map = NULL;
    }
    if (out_map_len) {
        *out_map_len = 0;
    }
    if (!input || !*input) {
        return NULL;
    }
    if (*input == '{') {
        size_t stop = shellScanBraceParam(input, strlen(input), 1, in_double);
        if (stop == SHELL_SCAN_UNTERMINATED) {
            return NULL;
        }
        if (out_consumed) {
            *out_consumed = stop;
        }
        return shellExpandBraceParameter(input + 1, stop - 2, in_double, out_is_array_expansion, out_array_count,
                                         out_map, out_map_len);
    }

    if (*input == '$') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d", (int)shellRuntimeDollarPid());
        return strdup(buffer);
    }

    if (*input == '?') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d", gShellRuntime.last_status);
        return strdup(buffer);
    }

    if (*input == '-') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        return shellRuntimeOptionFlags();
    }

    if (*input == '!') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        pid_t pid = gShellRuntime.last_bg_pid;
        if (pid <= 0) {
            if (gShellRuntime.nounset_enabled && !gShellWordContext.nounset_suppressed) {
                shellReportRecoverableError(gShellCurrentVm, true, "$!: unbound variable");
                shellExpansionFail();
            }
            return strdup("");
        }
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d", (int)pid);
        return strdup(buffer);
    }

    if (*input == '#') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d", gParamCount);
        return strdup(buffer);
    }

    if (*input == '*' || *input == '@') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        size_t array_count = 0;
        if (*input == '*' && (gShellWordContext.star == SHELL_STAR_JOINED ||
                              (in_double && gShellWordContext.star == SHELL_STAR_ELEMENTS))) {
            return shellJoinWithIfs(gParamValues, gParamCount > 0 ? (size_t)gParamCount : 0);
        }
        /* In a word that is split, $* without quotes is $@. */
        char *joined = shellJoinPositionalParameters(true, &array_count);
        if (joined) {
            if (out_is_array_expansion) {
                *out_is_array_expansion = true;
            }
            if (out_array_count) {
                *out_array_count = array_count;
            }
        }
        return joined;
    }

    if (*input == '0') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        if (gShellArg0) {
            return strdup(gShellArg0);
        }
        return strdup("exsh");
    }

    /* One digit: $10 is $1 and then a 0. */
    size_t name_len = 0;
    if (isdigit((unsigned char)*input)) {
        name_len = 1;
    } else if (!consumeShellIdentifier(input, strlen(input), &name_len, false)) {
        return NULL;
    }
    if (out_consumed) {
        *out_consumed = name_len;
    }
    bool is_set = false;
    char *value = shellLookupParameterValueInternal(input, name_len, &is_set);
    if (!is_set && gShellRuntime.nounset_enabled && !gShellWordContext.nounset_suppressed) {
        /* `$1` by that name, and `${1}` by its number, as bash has it. */
        shellReportRecoverableError(gShellCurrentVm, true, "%s%.*s: unbound variable",
                                    isdigit((unsigned char)*input) ? "$" : "", (int)name_len, input);
        shellExpansionFail();
    }
    return value;
}

static void shellMarkArithmeticError(void) {
    shellUpdateStatus(1);
    gShellArithmeticErrorPending = true;
}

#include "shell_arithmetic.inc"

/* `out_literal_map`, for whoever splits the result, says which bytes the word itself wrote. It
 * is as long as the quoted map, and NULL when there are none. See shellQuotedMapAddLiteral. */
static char *shellExpandWordEx(const char *text,
                               uint8_t flags,
                               const char *meta,
                               size_t meta_len,
                               bool **out_quoted_map,
                               size_t *out_quoted_len,
                               bool *out_array_zero,
                               bool **out_literal_map) {
    if (out_literal_map) {
        *out_literal_map = NULL;
    }
    if (out_quoted_map) {
        *out_quoted_map = NULL;
    }
    if (out_quoted_len) {
        *out_quoted_len = 0;
    }
    if (out_array_zero) {
        *out_array_zero = false;
    }
    if (!text) {
        return strdup("");
    }
    if (pscalStackLow()) {
        shellTextTooDeep();
        return strdup("");
    }

    bool track_quotes = out_quoted_map && out_quoted_len;
    bool *quoted_map = NULL;
    size_t quoted_len = 0;
    size_t quoted_cap = 0;
    bool track_literal = track_quotes && out_literal_map;
    bool *literal_map = NULL;
    size_t literal_len = 0;
    size_t literal_cap = 0;

    ShellMetaSubstitution *subs = NULL;
    size_t sub_count = 0;
    if (!shellParseCommandMetadata(meta, meta_len, &subs, &sub_count)) {
        subs = NULL;
        sub_count = 0;
    }

    size_t text_len = strlen(text);
    size_t length = 0;
    size_t capacity = text_len + 1;
    if (capacity < 32) {
        capacity = 32;
    }
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        shellFreeMetaSubstitutions(subs, sub_count);
        return NULL;
    }
    buffer[0] = '\0';

    bool base_single = (flags & SHELL_WORD_FLAG_SINGLE_QUOTED) != 0;
    bool base_double = (flags & SHELL_WORD_FLAG_DOUBLE_QUOTED) != 0;
    bool in_single_segment = false;
    bool in_double_segment = false;
    bool saw_single_marker = false;
    bool saw_double_marker = false;
    size_t sub_index = 0;
    bool here_document = (flags & SHELL_WORD_FLAG_HERE_DOCUMENT) != 0;
    bool assignment_word = (flags & SHELL_WORD_FLAG_ASSIGNMENT) != 0;
    const char *first_eq = assignment_word ? strchr(text, '=') : NULL;

    bool saw_empty_array_expansion = false;
    /* ""$@ is one empty field where "$@" is none: only the quotes around the array go with it. */
    bool quotes_hold_array = false;
    bool quotes_stand_alone = false;

    for (size_t i = 0; i < text_len;) {
        char c = text[i];
        if (c == SHELL_QUOTE_MARK_BYTE && i + 1 < text_len) {
            if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap, true, 1)) {
                goto expand_error;
            }
            shellBufferAppendChar(&buffer, &length, &capacity, text[i + 1]);
            i += 2;
            continue;
        }
        if (c == SHELL_QUOTE_MARK_SINGLE) {
            saw_single_marker = true;
            in_single_segment = !in_single_segment;
            quotes_stand_alone = quotes_stand_alone || !in_single_segment;
            i++;
            continue;
        }
        if (c == SHELL_QUOTE_MARK_DOUBLE) {
            saw_double_marker = true;
            in_double_segment = !in_double_segment;
            quotes_stand_alone = quotes_stand_alone || (!in_double_segment && !quotes_hold_array);
            quotes_hold_array = false;
            i++;
            continue;
        }

        bool effective_single = in_single_segment || (!saw_single_marker && base_single);
        bool effective_double = in_double_segment || (!saw_double_marker && base_double);
        bool quoted_flag = effective_single || effective_double;

        if (effective_single) {
            if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap, true, 1)) {
                goto expand_error;
            }
            shellBufferAppendChar(&buffer, &length, &capacity, c);
            i++;
            continue;
        }

        if (c == '~' && !quoted_flag && !here_document &&
            (i == 0 || (first_eq && text + i > first_eq && (text[i - 1] == ':' || text + i - 1 == first_eq)))) {
            size_t consumed = 0;
            char *home = shellTildeExpansion(text + i, text_len - i, first_eq != NULL, &consumed);
            if (home) {
                /* Whatever it holds is not split or matched again. */
                if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap, true,
                                                  strlen(home))) {
                    free(home);
                    goto expand_error;
                }
                shellBufferAppendString(&buffer, &length, &capacity, home);
                free(home);
                i += consumed;
                continue;
            }
        }

        if ((c == '<' || c == '>') && i + 1 < text_len && text[i + 1] == '(' && !quoted_flag && !here_document) {
            size_t stop = shellScanDollarParen(text, text_len, i + 2);
            if (stop != SHELL_SCAN_UNTERMINATED) {
                char *command = shellNormalizeDollarCommandInline(text + i + 2, stop - i - 3);
                char *path = command ? shellProcessSubstitution(c, command) : NULL;
                free(command);
                if (path) {
                    if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap, true,
                                                      strlen(path))) {
                        free(path);
                        goto expand_error;
                    }
                    shellBufferAppendString(&buffer, &length, &capacity, path);
                    free(path);
                }
                i = stop;
                continue;
            }
        }

        if (c == '$' && i + 2 < text_len && text[i + 1] == '(' && text[i + 2] == '(') {
            size_t stop = shellScanArithmetic(text, text_len, i + 3);
            if (stop != SHELL_SCAN_UNTERMINATED) {
                size_t expr_len = stop - 2 - (i + 3);
                char *expr = (char *)malloc(expr_len + 1);
                if (!expr) {
                    goto expand_error;
                }
                memcpy(expr, text + i + 3, expr_len);
                expr[expr_len] = '\0';
                long long value = 0;
                if (!shellArithmeticEvaluate(expr, &value, "")) {
                    shellArithmeticExpansionFail();
                    free(expr);
                    i = text_len;
                    continue;
                }
                free(expr);
                char result[32];
                snprintf(result, sizeof(result), "%lld", value);
                if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap, quoted_flag,
                                                  strlen(result))) {
                    goto expand_error;
                }
                shellBufferAppendString(&buffer, &length, &capacity, result);
                i = stop;
                continue;
            }
        }

        bool handled = false;
        if (sub_index < sub_count) {
            ShellMetaSubstitution *sub = &subs[sub_index];
            size_t span = sub->span_length;
            if (sub->style == SHELL_META_SUBSTITUTION_DOLLAR && c == '$' && i + 1 < text_len && text[i + 1] == '(') {
                if (span > 0 && i + span <= text_len) {
                    char *output = shellRunCommandSubstitution(sub->command);
                    if (output) {
                        size_t out_len = strlen(output);
                        if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                          quoted_flag, out_len)) {
                            free(output);
                            goto expand_error;
                        }
                        shellBufferAppendString(&buffer, &length, &capacity, output);
                        free(output);
                    }
                    i += span;
                    sub_index++;
                    handled = true;
                } else {
                    sub_index++;
                }
            } else if (sub->style == SHELL_META_SUBSTITUTION_BACKTICK && c == '`') {
                if (span > 0 && i + span <= text_len) {
                    char *output = shellRunCommandSubstitution(sub->command);
                    if (output) {
                        size_t out_len = strlen(output);
                        if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                          quoted_flag, out_len)) {
                            free(output);
                            goto expand_error;
                        }
                        shellBufferAppendString(&buffer, &length, &capacity, output);
                        free(output);
                    }
                    i += span;
                    sub_index++;
                    handled = true;
                } else {
                    sub_index++;
                }
            }
        }
        if (handled) {
            continue;
        }

        if (sub_count == 0 && c == '$' && i + 1 < text_len && text[i + 1] == '(') {
            size_t span = 0;
            char *command = NULL;
            if (shellParseInlineDollarCommand(text, i, text_len, &span, &command)) {
                char *output = shellRunCommandSubstitution(command);
                free(command);
                if (output) {
                    size_t out_len = strlen(output);
                    if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                      quoted_flag, out_len)) {
                        free(output);
                        goto expand_error;
                    }
                    shellBufferAppendString(&buffer, &length, &capacity, output);
                    free(output);
                }
                i += span;
                continue;
            }
        }
        if (sub_count == 0 && c == '`') {
            size_t span = 0;
            char *command = NULL;
            if (shellParseInlineBacktickCommand(text, i, text_len, &span, &command)) {
                char *output = shellRunCommandSubstitution(command);
                free(command);
                if (output) {
                    size_t out_len = strlen(output);
                    if (!shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                      quoted_flag, out_len)) {
                        free(output);
                        goto expand_error;
                    }
                    shellBufferAppendString(&buffer, &length, &capacity, output);
                    free(output);
                }
                i += span;
                continue;
            }
        }

        bool treat_as_double = effective_double || here_document;
        if (c == '\\') {
            if (i + 1 < text_len) {
                char next = text[i + 1];
                if (here_document && next == '\n') {
                    i += 2;
                    continue;
                }
                if (!treat_as_double || next == '$' || (next == '"' && !here_document) || next == '\\' ||
                    next == '`' || next == '\n') {
                    if (!shellQuotedMapMarkAt(track_literal, &literal_map, &literal_len, &literal_cap, quoted_len) ||
                        !shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                      quoted_flag, 1)) {
                        goto expand_error;
                    }
                    shellBufferAppendChar(&buffer, &length, &capacity, next);
                    i += 2;
                    continue;
                }
            }
            if (!shellQuotedMapMarkAt(track_literal, &literal_map, &literal_len, &literal_cap, quoted_len) ||
                !shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                              quoted_flag, 1)) {
                goto expand_error;
            }
            shellBufferAppendChar(&buffer, &length, &capacity, c);
            i++;
            continue;
        }

        if (c == '$') {
            size_t consumed = 0;
            bool array_like = false;
            size_t array_count = 0;
            bool *inner_map = NULL;
            size_t inner_map_len = 0;
            char *expanded = shellExpandParameterEx(text + i + 1,
                                                    quoted_flag || here_document,
                                                    &consumed,
                                                    &array_like,
                                                    &array_count,
                                                    track_quotes ? &inner_map : NULL,
                                                    track_quotes ? &inner_map_len : NULL);
            if (expanded) {
                size_t out_len = strlen(expanded);
                if (array_like && array_count == 0) {
                    saw_empty_array_expansion = true;
                }
                quotes_hold_array = quotes_hold_array || (array_like && in_double_segment);
                /* ${x:-"a b"}: the quotes inside the word count. */
                bool appended = true;
                if (inner_map && inner_map_len == out_len) {
                    for (size_t k = 0; k < out_len && appended; ++k) {
                        appended = shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                                quoted_flag || inner_map[k], 1);
                    }
                } else {
                    appended = shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                                            quoted_flag, out_len);
                }
                free(inner_map);
                if (!appended) {
                    free(expanded);
                    goto expand_error;
                }
                shellBufferAppendString(&buffer, &length, &capacity, expanded);
                free(expanded);
                i += consumed + 1;
                if (gShellExpansionFailed) {
                    i = text_len;
                }
                continue;
            }
        }

        if (!shellQuotedMapMarkAt(track_literal, &literal_map, &literal_len, &literal_cap, quoted_len) ||
            !shellQuotedMapAppendRepeated(track_quotes, &quoted_map, &quoted_len, &quoted_cap,
                                          quoted_flag, 1)) {
            goto expand_error;
        }
        shellBufferAppendChar(&buffer, &length, &capacity, c);
        i++;
    }

    if (literal_map && !shellQuotedMapAppendRepeated(track_literal, &literal_map, &literal_len, &literal_cap, false,
                                                     quoted_len - literal_len)) {
        goto expand_error;
    }
    shellFreeMetaSubstitutions(subs, sub_count);
    if (track_quotes) {
        *out_quoted_map = quoted_map;
        *out_quoted_len = quoted_len;
    } else {
        free(quoted_map);
    }
    if (track_literal) {
        *out_literal_map = literal_map;
    }
    if (out_array_zero && saw_empty_array_expansion && length == 0 && !quotes_stand_alone) {
        *out_array_zero = true;
    }
    return buffer;

expand_error:
    shellFreeMetaSubstitutions(subs, sub_count);
    free(buffer);
    free(quoted_map);
    free(literal_map);
    return NULL;
}

static char *shellExpandWord(const char *text,
                             uint8_t flags,
                             const char *meta,
                             size_t meta_len,
                             bool **out_quoted_map,
                             size_t *out_quoted_len,
                             bool *out_array_zero) {
    return shellExpandWordEx(text, flags, meta, meta_len, out_quoted_map, out_quoted_len, out_array_zero, NULL);
}

/* A word that isn't split: a value, a pattern, what `case`, `[[` and `<<<` take. */
static char *shellExpandWhole(const char *text, uint8_t flags, const char *meta, size_t meta_len, bool **out_quoted_map,
                              size_t *out_quoted_len) {
    const ShellStarStyle outer = gShellWordContext.star;
    gShellWordContext.star = SHELL_STAR_JOINED;
    char *expanded = shellExpandWord(text, flags, meta, meta_len, out_quoted_map, out_quoted_len, NULL);
    gShellWordContext.star = outer;
    shellFlattenArraySeparators(expanded);
    return expanded;
}

static void shellFreeRedirections(ShellCommand *cmd) {
    if (!cmd) {
        return;
    }
    for (size_t i = 0; i < cmd->redir_count; ++i) {
        free(cmd->redirs[i].path);
        free(cmd->redirs[i].here_doc);
        free(cmd->redirs[i].here_string_literal);
        free(cmd->redirs[i].here_string);
        free(cmd->redirs[i].fd_var);
        free(cmd->redirs[i].takes_turn);
    }
    free(cmd->redirs);
    cmd->redirs = NULL;
    cmd->redir_count = 0;
}

static void shellFreeCommand(ShellCommand *cmd) {
    if (!cmd) {
        return;
    }
    for (size_t i = 0; i < cmd->assignment_count; ++i) {
        free(cmd->assignments[i].text);
        free(cmd->assignments[i].shown);
    }
    free(cmd->assignments);
    cmd->assignments = NULL;
    cmd->assignment_count = 0;
    for (size_t i = 0; i < cmd->argc; ++i) {
        free(cmd->argv[i]);
    }
    free(cmd->argv);
    cmd->argv = NULL;
    cmd->argc = 0;
    shellFreeRedirections(cmd);
#if defined(PSCAL_TARGET_IOS)
    for (size_t i = 0; i < cmd->stage_fd_var_count; ++i) {
        free(cmd->stage_fd_vars[i].name);
    }
    free(cmd->stage_fd_vars);
    cmd->stage_fd_vars = NULL;
    cmd->stage_fd_var_count = 0;
    if (cmd->body_state) {
        shellBodyStateFree(cmd->body_state);
        cmd->body_state = NULL;
    }
    vprocEnvRelease(cmd->program_env);
    cmd->program_env = NULL;
    free(cmd->program_path);
    cmd->program_path = NULL;
#else
    free(cmd->exec_arg0);
    cmd->exec_arg0 = NULL;
#endif
}

static bool shellParseBool(const char *value, bool *out_flag) {
    if (!value || !out_flag) {
        return false;
    }
    if (strcasecmp(value, "1") == 0 || strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0) {
        *out_flag = true;
        return true;
    }
    if (strcasecmp(value, "0") == 0 || strcasecmp(value, "false") == 0 || strcasecmp(value, "no") == 0) {
        *out_flag = false;
        return true;
    }
    return false;
}

static bool shellStringEqualsIgnoreCase(const char *lhs, const char *rhs) {
    if (!lhs || !rhs) {
        return false;
    }
    return strcasecmp(lhs, rhs) == 0;
}

static bool shellTryParseIntegerLiteral(const char *text, long long *out_value) {
    if (!text || !*text) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long long value = strtoll(text, &end, 0);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    if (out_value) {
        *out_value = value;
    }
    return true;
}

static bool shellLooksLikeFloatLiteral(const char *text) {
    if (!text) {
        return false;
    }
    for (const char *cursor = text; *cursor; ++cursor) {
        if (*cursor == '.' || *cursor == 'e' || *cursor == 'E') {
            return true;
        }
    }
    if (shellStringEqualsIgnoreCase(text, "inf") ||
        shellStringEqualsIgnoreCase(text, "+inf") ||
        shellStringEqualsIgnoreCase(text, "-inf") ||
        shellStringEqualsIgnoreCase(text, "infinity") ||
        shellStringEqualsIgnoreCase(text, "+infinity") ||
        shellStringEqualsIgnoreCase(text, "-infinity") ||
        shellStringEqualsIgnoreCase(text, "nan") ||
        shellStringEqualsIgnoreCase(text, "+nan") ||
        shellStringEqualsIgnoreCase(text, "-nan")) {
        return true;
    }
    return false;
}

static bool shellTryParseFloatLiteral(const char *text, double *out_value) {
    if (!text || !*text) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    double value = strtod(text, &end);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    if (out_value) {
        *out_value = value;
    }
    return true;
}

static Value shellConvertBuiltinArgument(const char *text) {
    if (!text) {
        return makeString("");
    }

    enum {
        SHELL_ARG_MODE_AUTO,
        SHELL_ARG_MODE_STRING,
        SHELL_ARG_MODE_BOOL,
        SHELL_ARG_MODE_INT,
        SHELL_ARG_MODE_FLOAT,
        SHELL_ARG_MODE_NIL
    } mode = SHELL_ARG_MODE_AUTO;

    const char *payload = text;

    if (strncasecmp(payload, "str:", 4) == 0) {
        mode = SHELL_ARG_MODE_STRING;
        payload += 4;
    } else if (strncasecmp(payload, "string:", 7) == 0) {
        mode = SHELL_ARG_MODE_STRING;
        payload += 7;
    } else if (strncasecmp(payload, "raw:", 4) == 0) {
        mode = SHELL_ARG_MODE_STRING;
        payload += 4;
    } else if (strncasecmp(payload, "bool:", 5) == 0) {
        mode = SHELL_ARG_MODE_BOOL;
        payload += 5;
    } else if (strncasecmp(payload, "boolean:", 8) == 0) {
        mode = SHELL_ARG_MODE_BOOL;
        payload += 8;
    } else if (strncasecmp(payload, "int:", 4) == 0) {
        mode = SHELL_ARG_MODE_INT;
        payload += 4;
    } else if (strncasecmp(payload, "integer:", 8) == 0) {
        mode = SHELL_ARG_MODE_INT;
        payload += 8;
    } else if (strncasecmp(payload, "float:", 6) == 0) {
        mode = SHELL_ARG_MODE_FLOAT;
        payload += 6;
    } else if (strncasecmp(payload, "double:", 7) == 0) {
        mode = SHELL_ARG_MODE_FLOAT;
        payload += 7;
    } else if (strncasecmp(payload, "real:", 5) == 0) {
        mode = SHELL_ARG_MODE_FLOAT;
        payload += 5;
    } else if (strncasecmp(payload, "nil:", 4) == 0) {
        mode = SHELL_ARG_MODE_NIL;
        payload += 4;
    }

    if (mode == SHELL_ARG_MODE_STRING) {
        return makeString(payload ? payload : "");
    }

    if (mode == SHELL_ARG_MODE_NIL) {
        return makeNil();
    }

    if (mode == SHELL_ARG_MODE_BOOL || mode == SHELL_ARG_MODE_AUTO) {
        bool flag = false;
        if (shellParseBool(payload, &flag)) {
            return makeBoolean(flag ? 1 : 0);
        }
        if (mode == SHELL_ARG_MODE_BOOL) {
            return makeString(payload ? payload : "");
        }
    }

    if (mode == SHELL_ARG_MODE_INT || mode == SHELL_ARG_MODE_AUTO) {
        long long int_value = 0;
        if (shellTryParseIntegerLiteral(payload, &int_value)) {
            return makeInt(int_value);
        }
        if (mode == SHELL_ARG_MODE_INT) {
            return makeString(payload ? payload : "");
        }
    }

    if (mode == SHELL_ARG_MODE_FLOAT || mode == SHELL_ARG_MODE_AUTO) {
        if (mode == SHELL_ARG_MODE_FLOAT || shellLooksLikeFloatLiteral(payload)) {
            double dbl_value = 0.0;
            if (shellTryParseFloatLiteral(payload, &dbl_value)) {
                return makeDouble(dbl_value);
            }
            if (mode == SHELL_ARG_MODE_FLOAT) {
                return makeString(payload ? payload : "");
            }
        }
    }

    if (mode == SHELL_ARG_MODE_AUTO && payload && *payload) {
        if (shellStringEqualsIgnoreCase(payload, "nil") ||
            shellStringEqualsIgnoreCase(payload, "null")) {
            return makeNil();
        }
    }

    return makeString(payload ? payload : "");
}

static void shellUpdateStatus(int status) {
    if (gShellStatusSticky && status == 0) {
        gShellStatusSticky = false;
        return;
    }
    shellRuntimeSetLastStatus(status);
}

/* The script stops here: the VM at the next instruction, the loops it is in at once. */
static void shellEndWithRequest(void) {
    shellRuntimeRequestExit();
    if (gShellCurrentVm) {
        gShellCurrentVm->exit_requested = true;
        gShellCurrentVm->current_builtin_name = "signal";
    }
    if (gShellLoopStackSize > 0) {
        gShellRuntime.break_requested = true;
        gShellRuntime.break_requested_levels = (int)gShellLoopStackSize;
        shellLoopRequestBreakLevels((int)gShellLoopStackSize);
    }
}

/* The script goes on as it was, with the status it had, unless the trap ended it. */
static void shellRunSignalTrapCommand(int signo) {
    bool saved_sticky = gShellStatusSticky;
    shellRuntimeRunSignalTrap(signo);
    if ((gShellReturnPending || gShellDiscardPending) && !gShellExitRequested) {
        /* `return` in the text: the VM stops for the function it broke into, not for the shell. */
        return;
    }
    if (gShellExitRequested || (gShellCurrentVm && gShellCurrentVm->exit_requested)) {
        shellEndWithRequest();
    } else {
        gShellStatusSticky = saved_sticky;
    }
}

static bool shellRuntimeSignalIsForShell(int signo);
static void shellRuntimeEndSubstitution(int signo);

#if !defined(PSCAL_TARGET_IOS)
static void shellOutputMayStop(bool on);

/* It dies of this here. The EXIT trap runs first, with $? as it was, and has no say in it. What the shell waited for
 * goes on by itself, as under bash. */
static void shellEndOnSignal(int signo) {
    gShellEndingOnSignal = true;
    shellOutputMayStop(false);
    if (ferror(stdout)) {
        shellDropUnwritten(stdout); /* It would end the shell before the trap has run. */
    }
    memset(&gShellRuntime.pipeline, 0, sizeof(gShellRuntime.pipeline));
    gShellRuntime.pipeline.pgid = -1;
    gShellTextDepth = 0;
    shellRuntimeRunExitTrapInPlace();
    shellFlushStandardStreams();
    signal(signo, SIG_DFL);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, signo);
    pthread_sigmask(SIG_UNBLOCK, &one, NULL);
    raise(signo);
}
#endif

/*
 * POSIX specifies that foreground commands should see the shell's inherited
 * signal dispositions, except that asynchronous lists without job control must
 * inherit SIG_IGN for SIGINT and SIGQUIT, and that traps fire only after the
 * foreground job or wait completes.  We record pending signals in an
 * async-signal-safe manner and reconcile them once we're back in the main
 * interpreter loop so the runtime can unwind cleanly before honouring traps.
 */
static void shellHandleSignalCommon(int signo, bool from_status) {
    if (signo <= 0 || signo >= NSIG) {
        return;
    }

    ShellTrapAction trap_action = shellRuntimeGetSignalTrapAction(signo);
    if (trap_action == SHELL_TRAP_ACTION_IGNORE) {
        return;
    }

    bool command_trap = (trap_action == SHELL_TRAP_ACTION_COMMAND);

    /* A shell does not die of its own SIGQUIT, though what it runs may, and a subshell. */
    if (signo == SIGQUIT && !command_trap && !from_status && !gShellRuntime.in_subshell) {
        return;
    }

    /* What died of Ctrl-\ is over, as after any other signal, and the line goes on. A substitution would
     * have died with it. */
    if (signo == SIGQUIT && from_status && !command_trap && !shellRuntimeInSubstitution()) {
        shellUpdateStatus(128 + signo);
        return;
    }

    /* Nor does one at its prompt of SIGTERM. */
    if (signo == SIGTERM && !from_status && !command_trap && shellRuntimeIsInteractive() && !gShellRuntime.in_subshell) {
        return;
    }

    /* A shell at a prompt does not stop. A command in the foreground may. */
    if (signo == SIGTSTP && !from_status && !command_trap && shellRuntimeIsInteractive() && !gShellRuntime.in_subshell) {
        if (shellMonitorOn() && shellJobControlSupportsStops()) {
            (void)shellJobControlDispatchForegroundSignal(signo);
        }
        return;
    }

    /* What a substitution runs died of the key, and so does the substitution. The shell around it has the
     * key too, and takes it next. */
    if (signo == SIGINT && from_status && !command_trap && shellRuntimeInSubstitution()) {
        shellSignalHandler(signo);
        shellRuntimeEndSubstitution(signo);
        return;
    }

    /* With job control what runs in the foreground is a job of its own. The shell was not sent what that
     * died of, so its trap does not run. After Ctrl-C nothing more of a loop runs, nor of what was read
     * with it, as without a trap. A script then reads on. */
    if (command_trap && from_status && !shellRuntimeInSubstitution()) {
        shellUpdateStatus(128 + signo);
        if (signo != SIGINT) {
            return;
        }
        if (shellRuntimeIsInteractive() && gShellLoopStackSize == gShellCallersLoops) {
            fputc('\n', stderr); /* What follows would otherwise stand right after the terminal's ^C. */
            return;
        }
        if (!shellRuntimeIsInteractive()) {
            gShellDiscardPending = true;
            if (gShellCurrentVm) {
                gShellCurrentVm->exit_requested = true;
                gShellCurrentVm->current_builtin_name = "signal";
            }
            return;
        }
        command_trap = false;
    }

#if !defined(PSCAL_TARGET_IOS)
    if (!command_trap && !from_status && shellSignalIsCaughtEnding(signo)) {
        if (!gShellEndingOnSignal) {
            shellEndOnSignal(signo);
        }
        return; /* Another, while the trap runs. */
    }
#endif

    const int status_before = gShellRuntime.last_status;
    if (!command_trap) {
        shellUpdateStatus(128 + signo);
        gShellRuntime.interrupted = gShellRuntime.interrupted || signo == SIGINT;
    }
#if defined(PSCAL_TARGET_IOS)
    /* A process ends on these with nothing more run: bash catches the others to run its EXIT trap. */
    if (!command_trap && !from_status && (signo == SIGKILL || signo == SIGQUIT) &&
        (!shellRuntimeIsInteractive() || gShellRuntime.in_subshell)) {
        shellRuntimeSetExitTrap(SHELL_TRAP_ACTION_DEFAULT, NULL);
    }
#endif

    if (signo == SIGINT || signo == SIGQUIT || signo == SIGTSTP) {
        bool stop_request = (signo == SIGTSTP) && shellMonitorOn() && shellJobControlSupportsStops();
        bool dispatched = false;
        if (!from_status && (signo == SIGINT || stop_request)) {
            dispatched = shellJobControlDispatchForegroundSignal(signo);
        }
        /* With a trap the script goes on after it, unless the trap ends it. */
        if (gShellCurrentVm && !stop_request && !command_trap) {
            gShellCurrentVm->exit_requested = true;
            gShellCurrentVm->current_builtin_name = "signal";
        }

        /* A shell at a prompt goes on to the next line, with or without job control. Of this one nothing
         * more runs, in whatever function, eval or sourced file it is. */
        if ((!shellRuntimeIsInteractive() || gShellRuntime.in_subshell) && !stop_request && !command_trap) {
            shellRuntimeRequestExit();
        } else if (signo == SIGINT && !command_trap) {
            gShellDiscardPending = true;
        }

        if (gShellLoopStackSize > 0 && !stop_request && !command_trap) {
            gShellRuntime.break_requested = true;
            gShellRuntime.break_requested_levels = (int)gShellLoopStackSize;
            shellLoopRequestBreakLevels((int)gShellLoopStackSize);
        }

        bool propagate_default =
            (gShellExitOnSignalFlag && (signo == SIGINT || signo == SIGQUIT || signo == SIGTSTP) &&
             !gShellRuntime.trap_enabled && !command_trap && !dispatched && !from_status);
        bool ends_here = propagate_default;
#if defined(PSCAL_TARGET_IOS)
        if (signo == SIGINT || signo == SIGQUIT || signo == SIGTSTP) {
            /* iOS job control is virtualized through vproc; never forward
             * default signal disposition to the host process. */
            propagate_default = false;
        }
        ends_here = signo == SIGINT && !command_trap && !from_status &&
                    (!shellRuntimeIsInteractive() || gShellRuntime.in_subshell) && !shellRuntimeInSubstitution();
#endif

        /* It dies of this here, whatever the EXIT trap says, and that trap runs first, with $? as it was. */
        if (ends_here && signo == SIGINT) {
            int text_depth = gShellTextDepth;
            gShellTextDepth = 0;
            gShellRuntime.last_status = status_before;
            shellRuntimeRunExitTrapInPlace();
            gShellRuntime.last_status = 128 + signo;
            gShellTextDepth = text_depth;
        }

        if (propagate_default) {
            struct sigaction action;
            memset(&action, 0, sizeof(action));
            sigemptyset(&action.sa_mask);
            action.sa_handler = SIG_DFL;
            sigaction(signo, &action, NULL);
            raise(signo);
            if (signo == SIGTSTP) {
                memset(&action, 0, sizeof(action));
                sigemptyset(&action.sa_mask);
                action.sa_handler = shellSignalHandler;
                action.sa_flags |= SA_RESTART;
                sigaction(signo, &action, NULL);
            }
        }

        if (command_trap) {
            if (from_status && shellRuntimeSignalIsForShell(signo)) {
                /* What ran in a substitution died of it. The shell takes it when that is over. */
                shellSignalHandler(signo);
            } else {
                shellRunSignalTrapCommand(signo);
            }
        }
        return;
    }

    /* A command dying of it says nothing about this shell, which has not been sent it. */
    if (command_trap && !from_status) {
        shellRunSignalTrapCommand(signo);
    }
#if defined(PSCAL_TARGET_IOS)
    /* A signal noted with no trap: vprocDeliverTaskSignals said it ends this shell. At a prompt,
     * as in bash, SIGTERM does not, though it ends a subshell of that prompt. */
    else if (!from_status && (signo != SIGTERM || !shellRuntimeIsInteractive() || gShellRuntime.in_subshell)) {
        gShellEndingOnSignal = true;
        vprocTaskDiesOf(shellRuntimeOwnPid(), signo);
        /* Before the request, which holds on to the status. */
        const int ending = vprocTaskHalting(shellRuntimeOwnPid()) ? 0 : 128 + signo;
        /* The EXIT trap runs first, with $? as it was, and has no say in it. */
        const int text_depth = gShellTextDepth;
        gShellTextDepth = 0;
        const bool broken_off = status_before == 128 + SIGKILL || status_before == 128 + signo;
        gShellRuntime.last_status = broken_off ? gShellRuntime.status_before_command : status_before;
        shellRuntimeRunExitTrapInPlace();
        gShellTextDepth = text_depth;
        gShellExitRequested = false;
        shellUpdateStatus(ending);
        shellEndWithRequest();
    }
#endif
}

static void shellHandlePendingSignal(int signo) {
    shellHandleSignalCommon(signo, false);
}

static void shellHandleStatusSignal(int signo) {
    /* With no job control a command is in the shell's group. If a key did this the shell has it
     * too and acts on it when it looks, and if nothing was sent to the shell, it is not its concern. */
    if ((signo == SIGINT || signo == SIGQUIT || signo == SIGTSTP) && !shellMonitorOn()) {
        return;
    }
    shellHandleSignalCommon(signo, true);
}

#if defined(PSCAL_TARGET_IOS)
/* On iOS a signal waits with the task until the task asks. Its handler runs here, on the task's
 * thread, however far down the vprocs of its commands that thread is. */
static uint32_t shellRuntimeCaughtSignals(int owner) {
    int fatal = vprocDeliverTaskSignals(owner);
    if (fatal > 0) {
        vprocNoteCaughtSignal(owner, fatal);
    }
    /* Ctrl-C is only queued for a shell. It gets one with nothing in front of it, or with a command
     * that shares its group. */
    if (vprocTakePendingSignal(owner, SIGINT)) {
        vprocNoteCaughtSignal(owner, SIGINT);
    }
    return vprocCaughtSignals(owner);
}
#endif

/* Is what has come for this signal the shell's, around the substitution this thread is in? */
static bool shellRuntimeSignalIsForShell(int signo) {
    uint64_t bit = (uint64_t)1 << (signo % 64);
    return shellRuntimeInSubstitution() && (gShellSubstitutionSignals.held & bit) &&
           !(gShellSubstitutionSignals.own & bit);
}

/* One sent by its own trap comes when that trap is done. Another signal's trap may break in. */
static bool shellRuntimeSignalMustWait(int signo) {
    return (gShellSignalTrapsRunning & ((uint64_t)1 << (signo % 64))) != 0 || shellRuntimeSignalIsForShell(signo);
}

/* What the shell takes afterwards, but what a substitution's process would die of under bash, so the
 * body ends here. Ctrl-C reaches a foreground's whole group. On iOS a signal with no trap waits on
 * the task for someone to act on it. */
static bool shellRuntimeSignalEndsSubstitution(int signo) {
    if (shellRuntimeSignalIsForShell(signo)) {
        if (gShellSubstitutionSignals.file != SHELL_FILE_NONE) {
            return gShellSubstitutionSignals.file == SHELL_FILE_OPENS && signo != SIGCHLD;
        }
        return signo == SIGINT || signo == SIGQUIT;
    }
    if (signo == SIGINT && shellRuntimeInSubstitution() &&
        shellRuntimeGetSignalTrapAction(signo) == SHELL_TRAP_ACTION_DEFAULT) {
        return true;
    }
#if !defined(PSCAL_TARGET_IOS)
    if (shellSignalIsCaughtEnding(signo) && shellRuntimeInSubstitution()) {
        return true;
    }
#endif
#if defined(PSCAL_TARGET_IOS)
    if (shellRuntimeInSubstitution() && shellRuntimeGetSignalTrapAction(signo) == SHELL_TRAP_ACTION_DEFAULT &&
        signo != SIGQUIT && signo != SIGTSTP) {
        return signo != SIGTERM || !shellRuntimeIsInteractive() || gShellRuntime.in_subshell;
    }
#endif
    return false;
}

static void shellRuntimeEndSubstitution(int signo) {
    if (!gShellExitRequested) {
        bool open_failed = gShellSubstitutionSignals.file == SHELL_FILE_OPENS &&
                           shellRuntimeSignalIsForShell(signo);
        shellUpdateStatus(open_failed ? 1 : 128 + signo);
        shellEndWithRequest();
    }
}

void shellRuntimeProcessPendingSignals(void) {
    bool again = true;
    while (again) {
        again = false;
        /* All that have come, taken together, so that a trap's own commands see only what comes
         * after it started. That may break in, and these run in order. */
        uint64_t taken = 0;
#if defined(PSCAL_TARGET_IOS)
        int owner = shellRuntimeOwnPid();
        uint32_t caught = shellRuntimeCaughtSignals(owner);
        for (int signo = 1; caught != 0 && signo < 32; ++signo) {
            if (!(caught & (1u << signo))) {
                continue;
            }
            if (shellRuntimeSignalEndsSubstitution(signo)) {
                shellRuntimeEndSubstitution(signo);
            } else if (!shellRuntimeSignalMustWait(signo) && vprocTakeCaughtSignal(owner, signo)) {
                taken |= (uint64_t)1 << signo;
            }
        }
#else
        for (int signo = 1; signo < NSIG; ++signo) {
            if (!gShellPendingSignals[signo]) {
                continue;
            }
            if (shellRuntimeSignalEndsSubstitution(signo)) {
                shellRuntimeEndSubstitution(signo);
            } else if (!shellRuntimeSignalMustWait(signo)) {
                gShellPendingSignals[signo] = 0;
                taken |= (uint64_t)1 << (signo % 64);
            }
        }
#endif
        for (int signo = 1; taken != 0 && signo < NSIG; ++signo) {
            uint64_t bit = (uint64_t)1 << (signo % 64);
            if (!(taken & bit)) {
                continue;
            }
            taken &= ~bit;
            shellHandlePendingSignal(signo);
            if (gShellExitRequested) {
                return;
            }
            /* What a CHLD trap's own commands start and finish is no news: run for that, it would
             * run for ever. */
            if (signo == SIGCHLD) {
#if defined(PSCAL_TARGET_IOS)
                (void)vprocTakeCaughtSignal(owner, SIGCHLD);
#else
                gShellPendingSignals[SIGCHLD] = 0;
#endif
            }
            again = true;
        }
    }
}

bool shellRuntimeInterruptPending(void) {
#if defined(PSCAL_TARGET_IOS)
    return (shellRuntimeCaughtSignals(shellRuntimeOwnPid()) & (1u << SIGINT)) != 0;
#else
    return gShellPendingSignals[SIGINT] != 0;
#endif
}

bool shellRuntimeInterruptIgnored(void) {
    return shellRuntimeGetSignalTrapAction(SIGINT) == SHELL_TRAP_ACTION_IGNORE;
}

void shellRuntimeNoteInterrupt(void) {
    shellSignalHandler(SIGINT);
}

static void shellRuntimeDropInterrupt(void) {
#if defined(PSCAL_TARGET_IOS)
    if (shellRuntimeInterruptPending()) {
        (void)vprocTakeCaughtSignal(shellRuntimeOwnPid(), SIGINT);
    }
#else
    gShellPendingSignals[SIGINT] = 0;
#endif
}

void shellRuntimeForgetInterrupt(void) {
    (void)pscalRuntimeConsumeSigint();
    pscalRuntimeClearInterruptFlag();
    gShellRuntime.interrupted = false;
    (void)shellRuntimeConsumeDiscard();
    /* A trap is for whenever it comes. */
    if (shellRuntimeGetSignalTrapAction(SIGINT) != SHELL_TRAP_ACTION_COMMAND) {
        shellRuntimeDropInterrupt();
    }
}

bool shellRuntimeLineInterrupted(void) {
    return gShellRuntime.interrupted;
}

bool shellRuntimeTakeLineInterrupt(void) {
    bool interrupted = gShellRuntime.interrupted;
    gShellRuntime.interrupted = false;
    return interrupted;
}

/* The command the shell waited for has ended, and with no job control Ctrl-C reached them both. If
 * the command did not die of it, it dealt with it, and the shell goes on as bash's does: a trap still
 * runs. One that was waiting before the command started was never the command's. A substitution is
 * a process under bash, and a shell reading from it dies at once. */
static void shellRuntimeSettleInterrupt(bool pending_at_start, bool command_died_of_it) {
    if (pending_at_start || command_died_of_it || gShellCommandSubFrame || shellMonitorOn() ||
        shellRuntimeGetSignalTrapAction(SIGINT) == SHELL_TRAP_ACTION_COMMAND) {
        return;
    }
    shellRuntimeDropInterrupt();
}

/* The signals the shell acts on at once, as 1 << n: those that end it or, at a prompt, its line, and with TRAPS
 * also those with a trap. On a host the others that have none end the process as they come, unless there is a trap for
 * EXIT to run first. */
static uint64_t shellSignalsToActOn(bool traps) {
    const bool some_wait = gShellSignalTrapsRunning != 0 || shellRuntimeInSubstitution();
#if defined(PSCAL_TARGET_IOS)
    const bool at_prompt = shellRuntimeIsInteractive() && !gShellRuntime.in_subshell;
#endif
    uint64_t signals = 0;
    for (int signo = 1; signo < NSIG; ++signo) {
        const ShellTrapAction action = shellRuntimeGetSignalTrapAction(signo);
#if defined(PSCAL_TARGET_IOS)
        const bool ends = action == SHELL_TRAP_ACTION_DEFAULT && signo != SIGQUIT && signo != SIGTSTP &&
                          !(signo == SIGTERM && at_prompt);
#else
        const bool ends = action == SHELL_TRAP_ACTION_DEFAULT &&
                          (signo == SIGINT || (shellSignalIsCaughtEnding(signo) && !gShellEndingOnSignal));
#endif
        if ((ends || (traps && action == SHELL_TRAP_ACTION_COMMAND)) &&
            !(some_wait && shellRuntimeSignalMustWait(signo) && !shellRuntimeSignalEndsSubstitution(signo))) {
            signals |= (uint64_t)1 << (signo % 64);
        }
    }
    return signals;
}

/* The first of these signals that has come, or 0. */
static int shellSignalThatCame(uint64_t signals) {
#if defined(PSCAL_TARGET_IOS)
    const uint32_t came = shellRuntimeCaughtSignals(shellRuntimeOwnPid()) & (uint32_t)signals;
    return came != 0 ? __builtin_ctz(came) : 0;
#else
    for (int signo = 1; signo < NSIG; ++signo) {
        if (gShellPendingSignals[signo] && (signals & ((uint64_t)1 << (signo % 64)))) {
            return signo;
        }
    }
    return 0;
#endif
}

/* Has a signal with no trap come that ends this shell or, at a prompt, its line? */
static bool shellRuntimeSignalEndsCommand(void) {
    return shellSignalThatCame(shellSignalsToActOn(false)) != 0;
}

#if !defined(PSCAL_TARGET_IOS)
/* Has one come that ends the shell whatever it waits for? Ctrl-C doesn't: the command it waits for has that too. */
static bool shellRuntimeEndingCame(void) {
    return shellSignalThatCame(shellSignalsToActOn(false) & gShellCaughtEndings) != 0;
}
#endif

/* For the prompt, which gives the terminal back first. */
bool shellRuntimeSignalWillEndShell(void) {
#if defined(PSCAL_TARGET_IOS)
    return false;
#else
    return shellRuntimeEndingCame();
#endif
}

/* What `wait` stops for: a signal with a trap, one that ends the shell, or Ctrl-C. */
static int shellRuntimeSignalEndingWait(void) {
    const int signo = shellSignalThatCame(shellSignalsToActOn(true));
#if !defined(PSCAL_TARGET_IOS)
    if (shellRuntimeEndingCame()) {
        shellRuntimeProcessPendingSignals(); /* It dies here, unless in a substitution. */
    }
#endif
    return signo;
}

/* What runs is a script, and not lines somebody types. */
void shellRuntimeIsScript(void) {
#if defined(PSCAL_TARGET_IOS)
    (void)vprocSetEndsItself(shellRuntimeOwnPid(), false);
#endif
}

void shellRuntimeSetExitOnSignal(bool enabled) {
    gShellExitOnSignalFlag = enabled ? 1 : 0;
}

bool shellRuntimeExitOnSignal(void) {
    return gShellExitOnSignalFlag != 0;
}

void shellRuntimeInitSignals(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = shellSignalHandler;
    action.sa_flags |= SA_RESTART;

#if defined(PSCAL_TARGET_IOS)
    /* A job with no job control has these ignored, and a shell it runs them with. */
    const int keys[] = {SIGINT, SIGQUIT};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        struct sigaction current;
        if (sigaction(keys[i], NULL, &current) != 0 || current.sa_handler != SIG_IGN) {
            sigaction(keys[i], &action, NULL);
        }
    }
    /* Off a prompt a shell stops with its commands, or nothing gives the terminal back. Except on
     * the prompt's own thread, which cannot park: it ends, and the prompt shows it stopped. And except for one that
     * was started with this ignored. */
    VProc *self = vprocCurrent();
    if (!shellRuntimeIsInteractive() && self && !vprocGetStopUnsupported(vprocPid(self))) {
        action.sa_handler = SIG_DFL;
    }
    if (shellRuntimeGetSignalTrapAction(SIGTSTP) != SHELL_TRAP_ACTION_IGNORE) {
        sigaction(SIGTSTP, &action, NULL);
    }
#else
    /* What it started with ignored stays so, for this shell and what it runs. */
    (void)action;
    gShellKeySignalsInstalled = true;
    (void)shellRuntimeInstallSignalAction(SIGINT, shellRuntimeGetSignalTrapAction(SIGINT));
    (void)shellRuntimeInstallSignalAction(SIGQUIT, shellRuntimeGetSignalTrapAction(SIGQUIT));
    (void)shellRuntimeInstallSignalAction(SIGTSTP, shellRuntimeGetSignalTrapAction(SIGTSTP));
    (void)shellRuntimeInstallSignalAction(SIGTERM, shellRuntimeGetSignalTrapAction(SIGTERM));
#endif
}

static void shellHistoryTrimMemoryLimit(void);
static void shellHistoryDeleteAt(size_t index);

static bool shellHistoryEnsureCapacity(size_t needed) {
    if (gShellHistory.capacity >= needed) {
        return true;
    }
    size_t new_capacity = gShellHistory.capacity ? gShellHistory.capacity * 2 : 16;
    if (new_capacity < needed) {
        new_capacity = needed;
    }
    char **entries = realloc(gShellHistory.entries, new_capacity * sizeof(char *));
    if (entries) {
        gShellHistory.entries = entries;
    }
    time_t *times = entries ? realloc(gShellHistory.times, new_capacity * sizeof(time_t)) : NULL;
    if (!times) {
        return false;
    }
    gShellHistory.times = times;
    gShellHistory.capacity = new_capacity;
    return true;
}

/* Takes TEXT over. */
static bool shellHistoryPush(char *text, time_t when) {
    if (!text || !shellHistoryEnsureCapacity(gShellHistory.count + 1)) {
        free(text);
        return false;
    }
    gShellHistory.times[gShellHistory.count] = when;
    gShellHistory.entries[gShellHistory.count++] = text;
    return true;
}

/* `#1700000000`, which bash writes above a line while HISTTIMEFORMAT is set. */
static bool shellHistoryLineIsTime(const char *line, time_t *when) {
    if (line[0] != '#' || !isdigit((unsigned char)line[1])) {
        return false;
    }
    char *end = NULL;
    const long long seconds = strtoll(line + 1, &end, 10);
    if (*end != '\0' && *end != '\n' && *end != '\r') {
        return false;
    }
    *when = (time_t)seconds;
    return true;
}

static bool shellHistoryKeepsTimes(void) {
    char *format = shellSetVariableValue("HISTTIMEFORMAT");
    free(format);
    return format != NULL;
}

/* Reads the lines after the first SKIP. In a file that begins with a time, the lines up to the next time are one entry. */
static bool shellHistoryReadFrom(const char *path, size_t skip, size_t *out_total) {
    FILE *file = fopen(path, "r");
    if (!file) {
        return false;
    }
    char *line = NULL;
    size_t capacity = 0;
    size_t total = 0;
    ssize_t length;
    bool has_times = false;
    bool goes_on = false;
    time_t when = 0;
    while ((length = getline(&line, &capacity, file)) != -1) {
        while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) {
            line[--length] = '\0';
        }
        const bool is_time = shellHistoryLineIsTime(line, &when);
        has_times = has_times || (is_time && total == 0);
        if (total++ < skip) {
            continue;
        }
        if (is_time) {
            goes_on = false;
            continue;
        }
        if (goes_on && gShellHistory.count > 0) {
            char **last = &gShellHistory.entries[gShellHistory.count - 1];
            const size_t had = strlen(*last);
            char *longer = (char *)realloc(*last, had + (size_t)length + 2);
            if (longer) {
                longer[had] = '\n';
                memcpy(longer + had + 1, line, (size_t)length + 1);
                *last = longer;
            }
            continue;
        }
        if (length > 0 && shellHistoryPush(strdup(line), when)) {
            goes_on = has_times;
            gShellHistory.newest_is_prompt_line = false;
            shellHistoryTrimMemoryLimit();
        }
        when = 0;
    }
    free(line);
    fclose(file);
    *out_total = total;
    return true;
}

/* How many lines an entry takes in a file. */
static size_t shellHistoryFileLines(const char *entry, bool with_time) {
    size_t lines = with_time ? 2 : 1;
    for (const char *at = entry; (at = strchr(at, '\n')); ++at) {
        lines++;
    }
    return lines;
}

static void shellHistoryPutEntry(FILE *file, size_t index, bool with_time) {
    if (with_time) {
        fprintf(file, "#%lld\n", (long long)gShellHistory.times[index]);
    }
    fprintf(file, "%s\n", gShellHistory.entries[index]);
}

static bool shellHistoryPersistenceEnabled(void) {
    return gShellRuntime.history_persist_enabled &&
           gShellRuntime.history_path &&
           gShellRuntime.history_path[0] != '\0';
}

static void shellHistoryTrimMemoryLimit(void) {
    if (gShellHistory.count <= gShellRuntime.history_size_limit) {
        return;
    }
    size_t excess = gShellHistory.count - gShellRuntime.history_size_limit;
    for (size_t i = 0; i < excess; ++i) {
        free(gShellHistory.entries[i]);
        gShellHistory.entries[i] = NULL;
    }
    memmove(gShellHistory.entries,
            gShellHistory.entries + excess,
            (gShellHistory.count - excess) * sizeof(char *));
    memmove(gShellHistory.times, gShellHistory.times + excess, (gShellHistory.count - excess) * sizeof(time_t));
    gShellHistory.count -= excess;
    gShellHistory.dropped += excess;
    if (gShellHistory.session_lines > gShellHistory.count) {
        gShellHistory.session_lines = gShellHistory.count;
    }
}

/* HISTFILESIZE: the file keeps its last KEEP lines, and a time above one isn't counted. */
static void shellHistoryTruncateFile(size_t keep) {
    if (!shellHistoryPersistenceEnabled()) {
        return;
    }
    const char *path = gShellRuntime.history_path;
    FILE *file = fopen(path, "r");
    if (!file) {
        return;
    }
    char *text = NULL;
    size_t length = 0;
    size_t capacity = 0;
    char block[8192];
    for (size_t got; (got = fread(block, 1, sizeof(block), file)) > 0;) {
        shellBufferAppendSlice(&text, &length, &capacity, block, got);
    }
    const bool whole = ferror(file) == 0;
    fclose(file);
    size_t from = length;
    size_t kept = 0;
    size_t lines = 0;
    time_t when;
    for (size_t end = length; whole && end > 0;) {
        size_t start = end - 1;
        while (start > 0 && text[start - 1] != '\n') {
            start--;
        }
        if (!shellHistoryLineIsTime(text + start, &when) && kept++ == keep) {
            break;
        }
        from = start;
        lines++;
        end = start;
    }
    char tmp_path[PATH_MAX];
    const int written = snprintf(tmp_path, sizeof(tmp_path), "%s.tmpXXXXXX", path);
    /* mkstemp gives a host descriptor, not a slot. */
    const int tmp_fd = whole && from > 0 && written > 0 && (size_t)written < sizeof(tmp_path) ? mkstemp(tmp_path) : -1;
    if (tmp_fd >= 0) {
        const bool put = length == from ||
                         vprocHostWrite(tmp_fd, text + from, length - from) == (ssize_t)(length - from);
        vprocHostFsync(tmp_fd);
        vprocHostClose(tmp_fd);
        if (!put || rename(tmp_path, path) != 0) {
            unlink(tmp_path);
        } else {
            gShellHistory.lines_in_file = lines;
        }
    }
    free(text);
}

/* The newest entry goes behind the file's last line. */
static void shellHistoryAppendToFile(void) {
    const int fd = open(gShellRuntime.history_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    /* In the apps `fd` is the task's slot: write() takes it, but no stream over it would. */
    const size_t newest = gShellHistory.count - 1;
    const bool with_time = shellHistoryKeepsTimes();
    char *text = NULL;
    if (asprintf(&text, "#%lld\n%s\n", (long long)gShellHistory.times[newest], gShellHistory.entries[newest]) >= 0) {
        const char *from = with_time ? text : strchr(text, '\n') + 1;
        for (size_t left = strlen(from); left > 0;) {
            const ssize_t put = write(fd, from, left);
            if (put <= 0) {
                break;
            }
            from += put;
            left -= (size_t)put;
        }
        free(text);
    }
    fsync(fd);
    close(fd);
    gShellHistory.lines_in_file += shellHistoryFileLines(gShellHistory.entries[newest], with_time);
    if (gShellHistory.lines_in_file > gShellRuntime.history_file_size_limit) {
        shellHistoryTruncateFile(gShellRuntime.history_file_size_limit);
    }
}

static char *shellHistoryResolvePath(const char *raw_path) {
    if (!raw_path || !*raw_path) {
        return NULL;
    }
    char path_buf[PATH_MAX];
    const char *source = raw_path;
    if (raw_path[0] == '~') {
        const char *home = shellSafeGetenv("HOME");
        if (!home || !*home) {
            return NULL;
        }
        const char *rest = raw_path + 1;
        int written = snprintf(path_buf, sizeof(path_buf), "%s%s",
                               home,
                               (*rest == '/') ? rest : (*rest ? rest : ""));
        if (written < 0 || (size_t)written >= sizeof(path_buf)) {
            return NULL;
        }
        source = path_buf;
    } else {
        size_t len = strlen(raw_path);
        if (len + 1 > sizeof(path_buf)) {
            return NULL;
        }
        memcpy(path_buf, raw_path, len + 1);
        source = path_buf;
    }
#if defined(PSCAL_TARGET_IOS)
    char expanded[PATH_MAX];
    if (pathTruncateExpand(source, expanded, sizeof(expanded))) {
        return strdup(expanded);
    }
#endif
    return strdup(source);
}

/* HISTSIZE and HISTFILESIZE: 0 keeps nothing, and less than that, or no number, everything. */
static size_t shellHistorySize(const char *name, size_t without) {
    char *value = shellSetVariableValue(name);
    if (!value) {
        return without;
    }
    char *end = NULL;
    errno = 0;
    const long long size = strtoll(value, &end, 10);
    const bool is_size = end != value && *end == '\0' && errno == 0 && size >= 0;
    free(value);
    return is_size ? (size_t)size : SIZE_MAX;
}

/* What the variables say now: a script or a prompt can change them at any time. */
void shellHistoryConfigurePersistenceFromEnv(void) {
    gShellRuntime.history_size_limit = shellHistorySize("HISTSIZE", 1000);
    gShellRuntime.history_file_size_limit = shellHistorySize("HISTFILESIZE", gShellRuntime.history_size_limit);
    char *named = shellSetVariableValue("HISTFILE");
    char *path = named && *named ? shellHistoryResolvePath(named) : NULL;
    free(named);
    free(gShellRuntime.history_path);
    gShellRuntime.history_path = path;
    gShellRuntime.history_persist_enabled = path != NULL;
}

void shellHistoryLoadFromFile(void) {
    if (!shellHistoryPersistenceEnabled() || gShellRuntime.history_loaded_from_file) {
        return;
    }
    size_t lines = 0;
    if (!shellHistoryReadFrom(gShellRuntime.history_path, 0, &lines)) {
        return;
    }
    gShellHistory.lines_in_file = lines;
    gShellRuntime.history_loaded_from_file = true;
    if (lines > gShellRuntime.history_file_size_limit) {
        shellHistoryTruncateFile(gShellRuntime.history_file_size_limit);
    }
}

/* HISTCONTROL is a list with colons. */
static bool shellHistoryControls(const char *control, const char *word) {
    const size_t length = strlen(word);
    for (const char *at = control; at && *at;) {
        const size_t part = strcspn(at, ":");
        if ((part == length && strncmp(at, word, length) == 0) ||
            (part == strlen("ignoreboth") && strncmp(at, "ignoreboth", part) == 0 && strncmp(word, "ignore", 6) == 0)) {
            return true;
        }
        at += part + (at[part] == ':');
    }
    return false;
}

/* HISTIGNORE: patterns for whole lines, in which & is the line before. */
static bool shellHistoryIgnores(const char *line, const char *previous) {
    char *list = shellSetVariableValue("HISTIGNORE");
    bool ignored = false;
    for (char *at = list; at && *at && !ignored;) {
        char *next = shellPatternListNext(at);
        char *pattern = NULL;
        size_t length = 0;
        size_t capacity = 0;
        for (const char *from = at; *from; ++from) {
            if (*from == '\\' && from[1] == '&') {
                shellBufferAppendChar(&pattern, &length, &capacity, *++from);
            } else if (*from != '&') {
                shellBufferAppendChar(&pattern, &length, &capacity, *from);
            } else {
                for (const char *letter = previous ? previous : ""; *letter; ++letter) {
                    if (strchr("\\*?[]()|!@+", *letter)) {
                        shellBufferAppendChar(&pattern, &length, &capacity, '\\');
                    }
                    shellBufferAppendChar(&pattern, &length, &capacity, *letter);
                }
            }
        }
        ignored = pattern && shellPatternMatch(pattern, line) == 0;
        free(pattern);
        at = next;
    }
    free(list);
    return ignored;
}

static bool shellHistoryTakes(const char *line) {
    const char *previous = gShellHistory.count > 0 ? gShellHistory.entries[gShellHistory.count - 1] : NULL;
    char *control = shellSetVariableValue("HISTCONTROL");
    const bool taken = !(line[0] == ' ' && shellHistoryControls(control, "ignorespace")) &&
                       !(previous && strcmp(previous, line) == 0 && shellHistoryControls(control, "ignoredups")) &&
                       !shellHistoryIgnores(line, previous);
    if (taken && shellHistoryControls(control, "erasedups")) {
        for (size_t i = gShellHistory.count; i > 0; --i) {
            if (strcmp(gShellHistory.entries[i - 1], line) == 0) {
                shellHistoryDeleteAt(i - 1);
            }
        }
    }
    free(control);
    return taken;
}

void shellRuntimeRecordHistory(const char *line) {
    size_t len = line ? strlen(line) : 0;
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        --len;
    }
    if (strspn(line ? line : "", " \t") >= len || !shellSetOptionIsOn("history")) {
        gShellHistory.newest_is_prompt_line = false;
        return;
    }
    gShellHistory.newest_is_prompt_line = false;
    shellHistoryConfigurePersistenceFromEnv();
    char *copy = strndup(line, len);
    if (!copy || !shellHistoryTakes(copy)) {
        free(copy);
        return;
    }
    if (!shellHistoryPush(copy, time(NULL))) {
        return;
    }
    gShellHistory.newest_is_prompt_line = true;
    gShellHistory.session_lines++;
    if (shellRuntimeIsInteractive() && shellHistoryPersistenceEnabled()) {
        /* Written as it is entered, so `history -a` has nothing more to add for it. */
        shellHistoryAppendToFile();
        gShellHistory.session_lines = 0;
    }
    shellHistoryTrimMemoryLimit();
    if (gShellHistory.count == 0) {
        gShellHistory.newest_is_prompt_line = false; /* HISTSIZE=0 */
    }
}

/* What `history -s` adds: one entry, with no file write of its own. */
static void shellHistoryAddEntry(const char *line) {
    if (!line || !shellHistoryPush(strdup(line), time(NULL))) {
        return;
    }
    gShellHistory.session_lines++;
    gShellHistory.newest_is_prompt_line = false;
    shellHistoryTrimMemoryLimit();
}

static void shellHistoryDeleteAt(size_t index) {
    if (index >= gShellHistory.count) {
        return;
    }
    if (index >= gShellHistory.count - gShellHistory.session_lines && gShellHistory.session_lines > 0) {
        gShellHistory.session_lines--;
    }
    if (index + 1 == gShellHistory.count) {
        gShellHistory.newest_is_prompt_line = false;
    }
    free(gShellHistory.entries[index]);
    memmove(gShellHistory.entries + index, gShellHistory.entries + index + 1,
            (gShellHistory.count - index - 1) * sizeof(char *));
    memmove(gShellHistory.times + index, gShellHistory.times + index + 1,
            (gShellHistory.count - index - 1) * sizeof(time_t));
    gShellHistory.count--;
}

static void shellHistoryClear(void) {
    for (size_t i = 0; i < gShellHistory.count; ++i) {
        free(gShellHistory.entries[i]);
        gShellHistory.entries[i] = NULL;
    }
    gShellHistory.count = 0;
    gShellHistory.dropped = 0;
    gShellHistory.session_lines = 0;
    gShellHistory.newest_is_prompt_line = false;
}

size_t shellRuntimeHistoryCount(void) {
    return gShellHistory.count;
}

bool shellRuntimeHistoryGetEntry(size_t reverse_index, char **out_line) {
    if (!out_line) {
        return false;
    }
    *out_line = NULL;
    if (reverse_index >= gShellHistory.count) {
        return false;
    }
    const char *entry = gShellHistory.entries[gShellHistory.count - reverse_index - 1];
    if (!entry) {
        return false;
    }
    char *copy = strdup(entry);
    if (!copy) {
        return false;
    }
    *out_line = copy;
    return true;
}

void shellRuntimeSetScriptName(const char *path) {
    char *copy = path ? strdup(path) : NULL;
    free(gShellScriptName);
    gShellScriptName = copy;
}

const char *shellRuntimeGetScriptName(void) {
    return gShellScriptName;
}

void shellRuntimeSetArg0(const char *name) {
    char *copy = NULL;
    if (name && *name) {
        copy = strdup(name);
        if (!copy) {
            return;
        }
    }
    free(gShellArg0);
    gShellArg0 = copy;
}

const char *shellRuntimeGetArg0(void) {
    return gShellArg0;
}

int shellRuntimeCurrentCommandLine(void) {
    return gShellCurrentCommandLine;
}

int shellRuntimeCurrentCommandColumn(void) {
    return gShellCurrentCommandColumn;
}

void shellRuntimeInitJobControl(void) {
    gShellRuntime.monitor_enabled = true;
    shellEnsureJobControl();
}

void shellRuntimeRestoreForeground(void) {
    shellEnsureJobControl();
    shellJobControlTerminalBack(SHELL_TERMINAL_KEEP);
}

typedef enum {
    SHELL_HISTORY_EXPAND_OK,
    SHELL_HISTORY_EXPAND_NOT_FOUND,
    SHELL_HISTORY_EXPAND_INVALID
} ShellHistoryExpandResult;

static bool shellIsHistoryTerminator(char c) {
    switch (c) {
        case '\0':
        case ' ':
        case '\t':
        case '\n':
        case '\r':
        case ';':
        case '&':
        case '|':
        case '(':
        case ')':
        case '<':
        case '>':
            return true;
        default:
            return false;
    }
}

static ShellHistoryExpandResult shellExpandHistoryDesignatorAt(const char *input,
                                                               size_t *out_consumed,
                                                               char **out_line) {
    if (out_line) {
        *out_line = NULL;
    }
    if (out_consumed) {
        *out_consumed = 0;
    }
    if (!input || input[0] != '!') {
        return SHELL_HISTORY_EXPAND_INVALID;
    }

    const char *cursor = input + 1;
    if (*cursor == '\0') {
        if (out_consumed) {
            *out_consumed = 1;
        }
        return SHELL_HISTORY_EXPAND_INVALID;
    }

    const char *designator_start = NULL;
    size_t designator_len = 0;
    const char *entry = NULL;

    if (*cursor == '$' || *cursor == '*' || *cursor == '^') {
        designator_start = cursor;
        designator_len = 1;
        cursor++;
        entry = shellHistoryEntryByIndex(-1);
        if (!entry) {
            if (out_consumed) {
                *out_consumed = (size_t)(cursor - input);
            }
            return SHELL_HISTORY_EXPAND_NOT_FOUND;
        }
        if (out_consumed) {
            *out_consumed = (size_t)(cursor - input);
        }
        return shellApplyHistoryDesignator(entry, designator_start, designator_len, out_line)
                   ? SHELL_HISTORY_EXPAND_OK
                   : SHELL_HISTORY_EXPAND_INVALID;
    }

    long numeric_index = 0;
    bool has_index = false;
    const char *search_token_start = NULL;
    size_t search_token_len = 0;
    bool search_substring = false;
    bool search_regex = false;

    if (*cursor == '!') {
        numeric_index = -1;
        has_index = true;
        cursor++;
    } else if (*cursor == '-') {
        char *endptr = NULL;
        long value = strtol(cursor + 1, &endptr, 10);
        if (endptr == cursor + 1) {
            if (out_consumed) {
                *out_consumed = (size_t)(cursor + 1 - input);
            }
            return SHELL_HISTORY_EXPAND_INVALID;
        }
        numeric_index = -value;
        cursor = endptr;
        has_index = true;
    } else if (isdigit((unsigned char)*cursor)) {
        char *endptr = NULL;
        long value = strtol(cursor, &endptr, 10);
        if (endptr == cursor) {
            if (out_consumed) {
                *out_consumed = (size_t)(cursor - input);
            }
            return SHELL_HISTORY_EXPAND_INVALID;
        }
        numeric_index = value;
        cursor = endptr;
        has_index = true;
    } else if (*cursor == '?') {
        cursor++;
        const char *start = cursor;
        const char *closing = strchr(cursor, '?');
        if (!closing) {
            if (out_consumed) {
                *out_consumed = strlen(input);
            }
            return SHELL_HISTORY_EXPAND_INVALID;
        }
        search_token_start = start;
        search_token_len = (size_t)(closing - start);
        if (search_token_len >= 2 && start[0] == '/' && start[search_token_len - 1] == '/') {
            search_regex = true;
            search_token_start = start + 1;
            search_token_len -= 2;
            if (search_token_len == 0) {
                if (out_consumed) {
                    *out_consumed = (size_t)(cursor - input);
                }
                return SHELL_HISTORY_EXPAND_INVALID;
            }
        }
        cursor = closing + 1;
        search_substring = true;
    } else {
        const char *start = cursor;
        while (*cursor && !shellIsHistoryTerminator(*cursor) &&
               *cursor != ':' && *cursor != '$' && *cursor != '^' && *cursor != '*') {
            cursor++;
        }
        if (cursor == start) {
            if (out_consumed) {
                *out_consumed = (size_t)(cursor - input);
            }
            return SHELL_HISTORY_EXPAND_INVALID;
        }
        search_token_start = start;
        search_token_len = (size_t)(cursor - start);
    }

    if (*cursor == '$' || *cursor == '^' || *cursor == '*') {
        designator_start = cursor;
        designator_len = 1;
        cursor++;
    } else if (*cursor == ':') {
        cursor++;
        designator_start = cursor;
        while (*cursor && !shellIsHistoryTerminator(*cursor)) {
            cursor++;
        }
        designator_len = (size_t)(cursor - designator_start);
        if (designator_len == 0) {
            if (out_consumed) {
                *out_consumed = (size_t)(cursor - input);
            }
            return SHELL_HISTORY_EXPAND_INVALID;
        }
    }

    if (has_index) {
        entry = shellHistoryEntryByIndex(numeric_index);
    } else if (search_substring) {
        if (search_regex) {
            bool invalid = false;
            entry = shellHistoryFindByRegex(search_token_start, search_token_len, &invalid);
            if (!entry && invalid) {
                if (out_consumed) {
                    *out_consumed = (size_t)(cursor - input);
                }
                return SHELL_HISTORY_EXPAND_INVALID;
            }
        } else {
            entry = shellHistoryFindBySubstring(search_token_start, search_token_len);
        }
    } else {
        entry = shellHistoryFindByPrefix(search_token_start, search_token_len);
    }

    if (!entry) {
        if (out_consumed) {
            *out_consumed = (size_t)(cursor - input);
        }
        return SHELL_HISTORY_EXPAND_NOT_FOUND;
    }

    if (out_consumed) {
        *out_consumed = (size_t)(cursor - input);
    }

    if (designator_start && designator_len > 0) {
        return shellApplyHistoryDesignator(entry, designator_start, designator_len, out_line)
                   ? SHELL_HISTORY_EXPAND_OK
                   : SHELL_HISTORY_EXPAND_INVALID;
    }

    *out_line = strdup(entry);
    if (!*out_line) {
        return SHELL_HISTORY_EXPAND_INVALID;
    }
    return SHELL_HISTORY_EXPAND_OK;
}

/* Bash's own exceptions: $!, ${!name} and [!...] are not history references, and nor is a `!`
 * with nothing to name after it, so `! cmd` and `!` alone reach the parser. */
static bool shellBangIsShellSyntax(const char *input, size_t at) {
    char next = input[at + 1];
    if (next == '\0' || next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == '=') {
        return true;
    }
    if (at > 0 && input[at - 1] == '$') {
        return true;
    }
    if (at > 1 && input[at - 1] == '{' && input[at - 2] == '$' && strchr(input + at + 1, '}')) {
        return true;
    }
    return at > 0 && input[at - 1] == '[' && strchr(input + at + 1, ']');
}

bool shellRuntimeExpandHistoryReference(const char *input,
                                        char **out_line,
                                        bool *out_did_expand,
                                        char **out_error_token) {
    if (out_line) {
        *out_line = NULL;
    }
    if (out_did_expand) {
        *out_did_expand = false;
    }
    if (out_error_token) {
        *out_error_token = NULL;
    }
    if (!input || !out_line) {
        return false;
    }

    size_t capacity = strlen(input) + 1;
    if (capacity < 32) {
        capacity = 32;
    }
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        return false;
    }
    buffer[0] = '\0';
    size_t length = 0;

    bool in_single = false;
    bool in_double = false;

    for (size_t i = 0; input[i];) {
        char c = input[i];
        if (c == '\\' && !in_single) {
            if (input[i + 1] == '!') {
                shellBufferAppendChar(&buffer, &length, &capacity, '!');
                i += 2;
                continue;
            }
            shellBufferAppendChar(&buffer, &length, &capacity, c);
            i++;
            continue;
        }
        if (c == '\'') {
            if (!in_double) {
                in_single = !in_single;
            }
            shellBufferAppendChar(&buffer, &length, &capacity, c);
            i++;
            continue;
        }
        if (c == '"') {
            if (!in_single) {
                in_double = !in_double;
            }
            shellBufferAppendChar(&buffer, &length, &capacity, c);
            i++;
            continue;
        }
        if (c == '!' && !in_single && !shellBangIsShellSyntax(input, i)) {
            size_t consumed = 0;
            char *replacement = NULL;
            ShellHistoryExpandResult result =
                shellExpandHistoryDesignatorAt(input + i, &consumed, &replacement);
            if (result != SHELL_HISTORY_EXPAND_OK) {
                if (out_error_token) {
                    size_t error_len = consumed > 0 ? consumed : 1;
                    char *token = strndup(input + i, error_len);
                    *out_error_token = token;
                }
                free(replacement);
                free(buffer);
                return false;
            }
            if (replacement) {
                shellBufferAppendString(&buffer, &length, &capacity, replacement);
                free(replacement);
            }
            if (out_did_expand) {
                *out_did_expand = true;
            }
            i += consumed;
            continue;
        }
        shellBufferAppendChar(&buffer, &length, &capacity, c);
        i++;
    }

    *out_line = buffer;
    return true;
}

#if defined(PSCAL_TARGET_IOS)
static VmBuiltinFn shellIOSFrontendHandler(const char *name) {
    if (strcasecmp(name, "clike") == 0) {
        return vmBuiltinShellClike;
    } else if (strcasecmp(name, "pascal") == 0) {
        return vmBuiltinShellPascal;
    } else if (strcasecmp(name, "rea") == 0) {
        return vmBuiltinShellRea;
    } else if (strcasecmp(name, "aether") == 0) {
        return vmBuiltinShellAether;
    } else if (strcasecmp(name, "pscalvm") == 0) {
        return vmBuiltinShellPscalVm;
    } else if (strcasecmp(name, "pscaljson2bc") == 0) {
        return vmBuiltinShellPscalJson2bc;
    } else if (shellNameIsOwnShell(name)) {
        return vmBuiltinShellExshTool;
    }
    return NULL;
}

static bool shellDispatchIOSFrontendBuiltin(VM *vm, ShellCommand *cmd) {
    if (!cmd || !cmd->argv || !cmd->argv[0]) {
        return false;
    }
    char lookup_buf[PATH_MAX];
    const char *name = shellCommandLookupName(cmd->argv[0], lookup_buf, sizeof(lookup_buf));
    VmBuiltinFn handler = shellIOSFrontendHandler(name);
    if (!handler) {
        return false;
    }
    int arg_count = (cmd->argc > 0) ? (int)cmd->argc - 1 : 0;
    Value *args = NULL;
    if (arg_count > 0) {
        args = calloc((size_t)arg_count, sizeof(Value));
        if (!args) {
            shellUpdateStatus(1);
            return true;
        }
        for (int i = 0; i < arg_count; ++i) {
            args[i] = makeString(cmd->argv[i + 1]);
        }
    }
    const char *previous_name = shellRuntimeCurrentCommandName();
    shellRuntimeSetCurrentCommandName(name);
    bool previous_background = gShellCurrentBuiltinBackground;
    gShellCurrentBuiltinBackground = cmd->background;
    handler(vm, arg_count, args);
    gShellCurrentBuiltinBackground = previous_background;
    shellRuntimeSetCurrentCommandName(previous_name);
    if (args) {
        for (int i = 0; i < arg_count; ++i) {
            freeValue(&args[i]);
        }
        free(args);
    }
    return true;
}
#endif

static bool shellIsRuntimeBuiltin(const char *name) {
    if (!name || !*name) {
        return false;
    }
    if (shellRuntimeBuiltinDisabled(name)) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    /* Frontends are statically linked on iOS; treat them as builtins even if
     * their compiler ids were not resolved. */
    if (strcasecmp(name, "clike") == 0 ||
        strcasecmp(name, "pascal") == 0 ||
        strcasecmp(name, "rea") == 0 ||
        strcasecmp(name, "pscalvm") == 0 ||
        strcasecmp(name, "pscaljson2bc") == 0 ||
        shellNameIsOwnShell(name)) {
        return true;
    }
#endif
    return shellIsBuiltinName(name);
}

/* FUNCNEST: a call at this level is refused. 0 for no limit, which is also what a value that is no
 * number means. */
static bool shellParseLong(const char *text, long *out_value);
static size_t shellFuncNestLimit(void) {
    static PSCAL_THREAD_LOCAL bool looked = false;
    if (looked && !atomic_load_explicit(&gShellFuncNestSeen, memory_order_relaxed)) {
        return 0;
    }
    looked = true;
    char *text = shellLookupParameterValue("FUNCNEST", 8);
    if (!text) {
        return 0;
    }
    shellFuncNestNoteName("FUNCNEST");
    long limit = 0;
    if (!shellParseLong(text, &limit) || limit < 0) {
        limit = 0;
    }
    free(text);
    return (size_t)limit;
}

static bool shellInvokeFunction(VM *vm, ShellCommand *cmd) {
    if (!cmd || cmd->argc == 0) {
        return false;
    }
    const char *name = cmd->argv[0];
    ShellCompiledFunction *compiled = shellFindCompiledFunction(name);
    if (!compiled) {
        return false;
    }
    size_t most_levels = shellFuncNestLimit();
    if (pscalStackLacks(SHELL_CALL_ROOM) || (most_levels > 0 && shellRuntimeFunctionLevel() >= most_levels)) {
        shellRefuseCall(vm, name, "function", shellRuntimeFunctionLevel());
        return true;
    }
    char **saved_params = gParamValues;
    int saved_count = gParamCount;
    bool saved_owned = gShellPositionalOwned;
    char **function_params = NULL;
    int function_count = (cmd->argc > 1) ? (int)cmd->argc - 1 : 0;
    if (function_count > 0) {
        function_params = (char **)calloc((size_t)function_count, sizeof(char *));
        if (!function_params) {
            runtimeError(vm, "%s: out of memory", name);
            shellUpdateStatus(1);
            return true;
        }
        bool ok = true;
        for (int i = 0; i < function_count; ++i) {
            const char *arg = cmd->argv[i + 1] ? cmd->argv[i + 1] : "";
            function_params[i] = strdup(arg);
            if (!function_params[i]) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            for (int i = 0; i < function_count; ++i) {
                free(function_params[i]);
            }
            free(function_params);
            runtimeError(vm, "%s: out of memory", name);
            shellUpdateStatus(1);
            return true;
        }
        gParamValues = function_params;
        gParamCount = function_count;
        gShellPositionalOwned = true;
    } else {
        gParamValues = NULL;
        gParamCount = 0;
        gShellPositionalOwned = false;
    }
    bool scope_pushed = shellLocalScopePush();
    if (!scope_pushed) {
        runtimeError(vm, "%s: out of memory", name);
        shellUpdateStatus(1);
        if (gShellPositionalOwned) {
            shellFreeOwnedPositionalParameters();
        } else {
            gParamValues = NULL;
            gParamCount = 0;
        }
        gParamValues = saved_params;
        gParamCount = saved_count;
        gShellPositionalOwned = saved_owned;
        return true;
    }
    VM *invoke_vm = NULL;
    bool frame_pushed = false;
    bool caller_traps_back = false;
    InterpretResult result = INTERPRET_OK;
    size_t redirect_scope_depth = shellRuntimeRedirectScopeDepth();
    size_t loop_depth = gShellLoopStackSize;
    /* The loops around the call are not the function's to break. */
    size_t callers_loops = gShellCallersLoops;
    size_t callers_loops_around = gShellRuntime.loops_around;
    gShellCallersLoops = loop_depth;
    gShellRuntime.loops_around = 0;
    size_t case_depth = gShellCaseStack.count;
    int condition_depth = gShellConditionDepth;
    bool err_trap_at_call = shellTrapIsLive(&gShellErrTrap);
    ShellCallerTraps caller_traps;
    shellCallerTrapsPutAside(&caller_traps, shellFunctionIsTraced(name));
    /* A bare `return` in a function a trap calls is about the function. */
    bool saved_trap_status_valid = gShellTrapStatusValid;
    gShellTrapStatusValid = false;
    /* The pipeline that called the function is still the shell's: its negation and status
     * apply when the call returns, whatever the body's pipelines do. A stage's context may
     * be in use by the stages beside it, and those keep it. */
    ShellPipelineContext *caller_pipeline = &gShellRuntime.pipeline;
    ShellPipelineContext saved_pipeline = *caller_pipeline;
    bool pipeline_saved = caller_pipeline->stage_count <= 1;
    if (pipeline_saved) {
        memset(caller_pipeline, 0, sizeof(*caller_pipeline));
        caller_pipeline->pgid = -1;
    }
    invoke_vm = shellVmAcquire();
    if (!invoke_vm) {
        runtimeError(vm, "%s: out of memory", name);
        shellUpdateStatus(1);
        goto invoke_cleanup;
    }
    invoke_vm->frontendContext = vm ? vm->frontendContext : NULL;
    /* The body is the shell's own code: it starts and waits for threads in the
     * shell's pool. Its own pool held none, so WaitForThread in a function
     * called any thread the script had started an invalid id. */
    invoke_vm->threadOwner = (vm && vm->threadOwner) ? vm->threadOwner : (vm ? vm : invoke_vm);

    char *function_source = shellFunctionSourceCopy(name);
    bool frame_ok = shellRuntimePushCallFrame(name, function_source, cmd->line, true);
    free(function_source);
    if (!frame_ok) {
        runtimeError(vm, "%s: out of memory", name);
        shellUpdateStatus(1);
        goto invoke_cleanup;
    }
    frame_pushed = true;
    if (gShellCallStackCount == 1) {
        gShellOutermostArguments = saved_params;
        gShellOutermostArgumentCount = saved_count > 0 ? (size_t)saved_count : 0;
    }
    if (shellShoptOptionEnabled("extdebug")) {
        ShellCallFrame *frame = &gShellCallStack[gShellCallStackCount - 1];
        frame->arguments = shellParamCopyItems(gParamValues, (size_t)gParamCount);
        frame->argument_count = frame->arguments ? (size_t)gParamCount : 0;
        frame->arguments_kept = true;
    }

    gShellReturnScopeDepth++;
    /* Under set -T a DEBUG trap also runs as the function begins, at the line of its definition. */
    if (shellTrapIsLive(&gShellDebugTrap)) {
        const int line_here = gShellCurrentCommandLine;
        gShellCurrentCommandLine = shellFunctionLine(name);
        shellRuntimeRunDebugTrap();
        gShellCurrentCommandLine = line_here;
    }
    result = gShellExitRequested ? INTERPRET_OK
                                 : interpretBytecode(invoke_vm, &compiled->chunk,
                                                     globalSymbols, constGlobalSymbols, procedure_table, 0);
    shellRuntimeFinishChunk(invoke_vm);
    gShellCurrentCommandLine = cmd->line;
    bool returned = gShellReturnPending;
    if (returned || gShellDiscardPending) {
        /* It may have left a condition of its own. One the call is in still holds:
         * `set -e; if f; then` ignores a failure inside f. */
        gShellConditionDepth = condition_depth;
    }
    gShellReturnPending = false;
    int call_status = (result != INTERPRET_OK && !gShellExitRequested) ? 1 : shellRuntimeLastStatus();
    if (!gShellDiscardPending) {
        shellRuntimeRunReturnTrap(returned, call_status);
    }
    gShellReturnScopeDepth--;
    shellCallerTrapsBack(&caller_traps);
    caller_traps_back = true;
    gShellTrapStatusValid = saved_trap_status_valid;
    /* The caller's ERR trap and errexit answer to the call. */
    shellUpdateStatus(call_status);
    gShellErrTrapSkipOnce = !err_trap_at_call;
    if ((gShellExitRequested || gShellDiscardPending) && vm) {
        /* `exit` ended this chunk. It ends the one that called the function too. */
        vm->exit_requested = true;
    }

invoke_cleanup:
    if (!caller_traps_back) {
        shellCallerTrapsBack(&caller_traps);
        gShellTrapStatusValid = saved_trap_status_valid;
    }
    shellRuntimeUnwindRedirectScopes(redirect_scope_depth);
    shellUnwindChunk(loop_depth, case_depth);
    gShellCallersLoops = callers_loops;
    gShellRuntime.loops_around = callers_loops_around;
    if (pipeline_saved) {
        if (!shellRuntimeChunkLeftStages()) {
            shellResetPipeline();
        }
        *caller_pipeline = saved_pipeline;
    }
    shellVmRelease(invoke_vm);
    if (frame_pushed) {
        shellRuntimePopCallFrame();
    }
    if (scope_pushed) {
        shellLocalScopePop();
    }
    if (gShellPositionalOwned) {
        shellFreeOwnedPositionalParameters();
    } else {
        gParamValues = NULL;
        gParamCount = 0;
    }
    gParamValues = saved_params;
    gParamCount = saved_count;
    gShellPositionalOwned = saved_owned;
    return true;
}

#if !defined(PSCAL_TARGET_IOS)
static void shellChildDefaultSignal(int signo);
#endif

/* What a subshell does not inherit, or must not touch: the parent's pipeline (its pipe
 * ends are closed here or are not ours), jobs, job control and traps. */
static void shellSubshellResetState(pid_t dollar_pid) {
    gShellRuntime.subshell_parent_pid = dollar_pid;
    memset(&gShellWordContext, 0, sizeof(gShellWordContext)); /* a process substitution starts in the middle of a word */
    ShellPipelineContext *ctx = &gShellRuntime.pipeline;
    free(ctx->pids);
    free(ctx->merge_stderr);
    free(ctx->pipes);
    memset(ctx, 0, sizeof(*ctx));
    ctx->pgid = -1;
    for (size_t i = 0; i < gShellJobCount; ++i) {
        free(gShellJobs[i].pids);
        free(gShellJobs[i].command);
    }
    free(gShellJobs);
    gShellJobs = NULL;
    gShellJobCount = 0;
    gShellRuntime.finished_job_count = 0;
    gShellProcSubChildCount = 0;
    gShellRuntime.job_control_enabled = false;
    gShellRuntime.job_control_initialized = true;
    gShellRuntime.job_control_gone = true;
    gShellJobControlCtx.fg_pgid = 0;
    gShellRuntime.monitor_inherited = gShellRuntime.monitor_request > 0;
    for (int signo = 1; signo < NSIG; ++signo) {
        if (gShellSignalTraps[signo].action == SHELL_TRAP_ACTION_COMMAND) {
            shellTrapClearEntry(&gShellSignalTraps[signo]);
#if !defined(PSCAL_TARGET_IOS)
            /* A job ignores Ctrl-C and Ctrl-\, whatever the shell does about them. */
            shellChildDefaultSignal(signo);
#endif
        }
    }
    shellRuntimeRefreshTrapEnabled(); /* Without one it dies of the signal, not with a status like it. */
    if (gShellExitTrap.action == SHELL_TRAP_ACTION_COMMAND) {
        shellTrapClearEntry(&gShellExitTrap);
    }
    gShellRuntime.exit_trap_inherited = false;
    gShellRuntime.exit_trap_begun = false;
    gShellTextDepth = 0;
    /* set -E and set -T hand these on to a subshell. It lists them either way. In a trap's own text it runs only one
     * that it sets: under bash the trap starts itself again there, without end. */
    const unsigned running = gShellPseudoTrapsRunning;
    gShellPseudoTrapsRunning = 0;
    gShellErrTrap.dormant = gShellErrTrap.dormant || !gShellRuntime.errtrace_enabled || (running & SHELL_PSEUDO_ERR);
    gShellReturnTrap.dormant =
        gShellReturnTrap.dormant || !gShellRuntime.functrace_enabled || (running & SHELL_PSEUDO_RETURN);
    gShellDebugTrap.dormant = gShellDebugTrap.dormant || (running & SHELL_PSEUDO_DEBUG);
    if (!gShellRuntime.functrace_enabled) {
        shellTrapClearEntry(&gShellDebugTrap);
    }
#if !defined(PSCAL_TARGET_IOS)
    memset((void *)gShellPendingSignals, 0, sizeof(gShellPendingSignals));
    memset(&gShellSubstitutionSignals, 0, sizeof(gShellSubstitutionSignals));
    shellRuntimeCatchEndings();
    if (shellOutlivesTerm() && gShellSignalTraps[SIGTERM].action == SHELL_TRAP_ACTION_DEFAULT) {
        shellChildDefaultSignal(SIGTERM);
    }
#endif
    gShellRuntime.in_subshell = true;
#if !defined(PSCAL_TARGET_IOS)
    shellCommandSubForgetFrames();
#endif
    gShellRuntime.subshell_level++;
}

/* `jobs | wc -l`: the same, but it still sees the jobs, to list and not to wait for or take. */
static void shellSubshellResetStateListingJobs(pid_t dollar_pid) {
    ShellJob *jobs = gShellJobs;
    size_t job_count = gShellJobCount;
    size_t finished_job_count = gShellRuntime.finished_job_count;
    gShellJobs = NULL;
    gShellJobCount = 0;
    shellSubshellResetState(dollar_pid);
    gShellJobs = jobs;
    gShellJobCount = job_count;
    gShellRuntime.finished_job_count = finished_job_count;
    for (size_t i = 0; i < job_count; ++i) {
        gShellJobs[i].inherited = true;
    }
}

static void shellCallStackFree(ShellCallStack *stack) {
    for (size_t i = 0; i < stack->frame_count; ++i) {
        shellRuntimeFreeCallFrame(&stack->frames[i]);
    }
    free(stack->frames);
    free(stack->script_name);
    memset(stack, 0, sizeof(*stack));
}

/* This thread takes the copy on, and what it had goes in the copy's place. A push grows it
 * again, so a count will do as a capacity. */
static void shellCallStackSwap(ShellCallStack *stack) {
    ShellCallStack had = {gShellCallStack, gShellCallStackCount, gShellScriptName};
    gShellCallStack = stack->frames;
    gShellCallStackCount = stack->frame_count;
    gShellCallStackCapacity = stack->frame_count;
    gShellScriptName = stack->script_name;
    *stack = had;
}

/* The first VM of this thread's shell. Its threads are that one's, and it is the one that looks at the shell's task for a
 * stop, a kill and Ctrl-C. */
static PSCAL_THREAD_LOCAL VM *gShellOwnerVm = NULL;

VM *shellOwnerVm(void) {
    return gShellOwnerVm;
}

void shellSetOwnerVm(VM *vm) {
    gShellOwnerVm = vm;
}

typedef struct {
    ShellCallStack calls;
    char **params;
    int param_count;
    VM *owner;
    bool params_owned;
    bool in_background_job;
} ShellCaller;

/* A shell started as a command, on this thread: none of its caller's calls and parameters are its own, nor is it a
 * mere part of the caller's job. In an app its task can be the caller's as well, after an exec, and then nothing
 * but its own VM looks at that. */
void *shellRuntimeCallerPutAside(void) {
    ShellCaller *aside = (ShellCaller *)calloc(1, sizeof(ShellCaller));
    if (aside) {
        shellCallStackSwap(&aside->calls);
        aside->in_background_job = gShellInBackgroundJob;
        gShellInBackgroundJob = false;
        aside->params = gParamValues;
        aside->param_count = gParamCount;
        aside->params_owned = gShellPositionalOwned;
        gParamValues = NULL;
        gParamCount = 0;
        gShellPositionalOwned = false;
#if defined(PSCAL_TARGET_IOS)
        aside->owner = gShellOwnerVm;
        gShellOwnerVm = NULL;
#endif
    }
    return aside;
}

void shellRuntimeCallerBack(void *saved) {
    ShellCaller *aside = (ShellCaller *)saved;
    if (aside) {
        shellCallStackSwap(&aside->calls);
        shellCallStackFree(&aside->calls);
        gShellInBackgroundJob = aside->in_background_job;
        shellFreeOwnedPositionalParameters();
        gParamValues = aside->params;
        gParamCount = aside->param_count;
        gShellPositionalOwned = aside->params_owned;
#if defined(PSCAL_TARGET_IOS)
        gShellOwnerVm = aside->owner;
#endif
        free(aside);
    }
}

/* What $1 and on are, once the caller's were put aside: copies, for `set --` and `shift` to do with as they like. */
bool shellRuntimeSetParameters(char *const *values, int count) {
    char **copy = NULL;
    if (count > 0) {
        copy = (char **)calloc((size_t)count, sizeof(char *));
        for (int i = 0; copy && i < count; ++i) {
            copy[i] = strdup(values[i] ? values[i] : "");
            if (!copy[i]) {
                shellFreeParameterArray(copy, i);
                copy = NULL;
            }
        }
        if (!copy) {
            fprintf(stderr, "exsh: %s\n", strerror(ENOMEM));
            return false;
        }
    }
    gParamValues = copy;
    gParamCount = copy ? count : 0;
    gShellPositionalOwned = copy != NULL;
    return true;
}

#if defined(PSCAL_TARGET_IOS)
static void shellCallStackCapture(ShellCallStack *stack) {
    memset(stack, 0, sizeof(*stack));
    if (gShellCallStackCount > 0) {
        stack->frames = (ShellCallFrame *)calloc(gShellCallStackCount, sizeof(ShellCallFrame));
        for (size_t i = 0; stack->frames && i < gShellCallStackCount; ++i) {
            stack->frames[i].function = strdup(gShellCallStack[i].function);
            stack->frames[i].source = strdup(gShellCallStack[i].source);
            stack->frames[i].line = gShellCallStack[i].line;
            stack->frames[i].is_function = gShellCallStack[i].is_function;
            stack->frame_count = i + 1;
        }
    }
    stack->script_name = gShellScriptName ? strdup(gShellScriptName) : NULL;
}

static void shellBodyStateFree(ShellBodyState *state) {
    if (!state) {
        return;
    }
    if (state->ctx) {
        shellRuntimeDestroyContext(state->ctx);
    }
    vprocEnvRelease(state->env);
    if (state->params) {
        shellFreeParameterArray(state->params, state->param_count);
    }
    shellVariableAttributesFree(state->attributes, state->attribute_count);
    free(state->err_trap);
    free(state->return_trap);
    free(state->debug_trap);
    shellCallStackFree(&state->calls);
    free(state);
}

static ShellBodyState *shellBodyStateCapture(void) {
    ShellBodyState *state = (ShellBodyState *)calloc(1, sizeof(ShellBodyState));
    if (!state) {
        return NULL;
    }
    /* Now, not when the thread gets going: `f & unset -f f` still runs f. */
    state->ctx = shellRuntimeCreateContext();
    state->env = vprocEnvCapture();
    if (!state->ctx || !state->env) {
        shellBodyStateFree(state);
        return NULL;
    }
    shellRuntimeContextInheritLocals(state->ctx, 0);
    /* <(cmd) or >(cmd): copies of the shell's jobs, as in a command substitution. */
    state->lists_jobs = gShellProcSubStarting;
    ShellExportFlags *flags = shellExportFlagsSnapshot();
    if (flags) {
        vprocEnvSetAttachment(state->env, flags, shellExportFlagsFree);
    }
    if (gParamCount > 0 && gParamValues) {
        state->params = (char **)calloc((size_t)gParamCount, sizeof(char *));
        if (!state->params) {
            shellBodyStateFree(state);
            return NULL;
        }
        for (int i = 0; i < gParamCount; ++i) {
            state->params[i] = strdup(gParamValues[i] ? gParamValues[i] : "");
            state->param_count = i + 1;
            if (!state->params[i]) {
                shellBodyStateFree(state);
                return NULL;
            }
        }
    }
    if (!vprocShellGetcwdShim(state->cwd, sizeof(state->cwd))) {
        state->cwd[0] = '\0';
    }
    state->dollar_pid = shellRuntimeDollarPid();
    /* A thread's own, and the stage's thread is another. */
    state->ifs_unset = gShellIfsUnset;
    /* Per thread there, and the body's thread may be another. */
    if (gShellErrTrap.command) {
        state->err_trap = strdup(gShellErrTrap.command);
        state->traps_dormant_err = gShellErrTrap.dormant;
    }
    if (gShellReturnTrap.command) {
        state->return_trap = strdup(gShellReturnTrap.command);
        state->traps_dormant_return = gShellReturnTrap.dormant;
    }
    if (gShellDebugTrap.command) {
        state->debug_trap = strdup(gShellDebugTrap.command);
        state->traps_dormant_debug = gShellDebugTrap.dormant;
    }
    shellCallStackCapture(&state->calls);
    state->in_loop = gShellLoopStackSize > gShellCallersLoops || gShellRuntime.loops_around > 0;
    if (!shellVariableAttributesCopy(&state->attributes, &state->attribute_count)) {
        shellBodyStateFree(state);
        return NULL;
    }
    return state;
}

typedef struct {
    ShellRuntimeState *previous_ctx;
    VProcEnv *previous_env;
    int previous_subshell_pid;
    char **saved_params;
    int saved_param_count;
    bool saved_params_owned;
    ShellVariableAttribute *saved_attributes;
    size_t saved_attribute_count;
    bool saved_ifs_unset;
    ShellTrapEntry saved_err_trap;
    ShellTrapEntry saved_debug_trap;
    ShellTrapEntry saved_return_trap;
} ShellBodyScope;

static void shellBodyScopeEnter(ShellBodyState *state, ShellBodyScope *scope) {
    memset(scope, 0, sizeof(*scope));
    scope->previous_subshell_pid = vprocSubshellPid();
    scope->saved_params = gParamValues;
    scope->saved_param_count = gParamCount;
    scope->saved_params_owned = gShellPositionalOwned;
    /* On this shell's own thread: a signal may have ended it while it started the pipeline. */
    const bool shell_ends = gShellExitRequested;
    if (!state) {
        return;
    }
    scope->previous_ctx = shellRuntimeActivateContext(state->ctx);
    gShellRuntime.body_in_loop = state->in_loop;
    /* The body may run on the shell's own thread, whose traps come back with it. */
    scope->saved_err_trap = gShellErrTrap;
    scope->saved_debug_trap = gShellDebugTrap;
    scope->saved_return_trap = gShellReturnTrap;
    memset(&gShellErrTrap, 0, sizeof(gShellErrTrap));
    memset(&gShellDebugTrap, 0, sizeof(gShellDebugTrap));
    memset(&gShellReturnTrap, 0, sizeof(gShellReturnTrap));
    if (state->err_trap) {
        gShellErrTrap.action = SHELL_TRAP_ACTION_COMMAND;
        gShellErrTrap.command = state->err_trap;
        gShellErrTrap.dormant = state->traps_dormant_err;
        state->err_trap = NULL;
    }
    if (state->return_trap) {
        gShellReturnTrap.action = SHELL_TRAP_ACTION_COMMAND;
        gShellReturnTrap.command = state->return_trap;
        gShellReturnTrap.dormant = state->traps_dormant_return;
        state->return_trap = NULL;
    }
    if (state->debug_trap) {
        gShellDebugTrap.action = SHELL_TRAP_ACTION_COMMAND;
        gShellDebugTrap.command = state->debug_trap;
        gShellDebugTrap.dormant = state->traps_dormant_debug;
        state->debug_trap = NULL;
    }
    if (state->lists_jobs) {
        shellSubshellResetStateListingJobs(state->dollar_pid);
    } else {
        shellSubshellResetState(state->dollar_pid);
    }
    scope->previous_env = vprocEnvActivate(state->env);
    VProc *self = vprocCurrent();
    if (self) {
        vprocSetSubshellPid(vprocPid(self));
        vprocSetShellTask(vprocPid(self), true);
        state->over = !vprocSetEndsItself(vprocPid(self), state->is_stage) || shell_ends;
    }
    if (state->cwd[0]) {
        (void)vprocChdirShim(state->cwd);
    }
    gParamValues = state->params;
    gParamCount = state->param_count;
    gShellPositionalOwned = (state->params != NULL);
    state->params = NULL;
    scope->saved_attributes = gShellVariableAttributes;
    scope->saved_attribute_count = gShellVariableAttributeCount;
    gShellVariableAttributes = state->attributes;
    gShellVariableAttributeCount = state->attribute_count;
    state->attributes = NULL;
    state->attribute_count = 0;
    scope->saved_ifs_unset = gShellIfsUnset;
    gShellIfsUnset = state->ifs_unset;
    shellCallStackSwap(&state->calls);
    (void)vprocConsumeClosedPipe();
}

static void shellBodyScopeLeave(ShellBodyState *state, const ShellBodyScope *scope) {
    if (!state) {
        return;
    }
    if (gShellPositionalOwned) {
        shellFreeOwnedPositionalParameters();
    }
    gParamValues = scope->saved_params;
    gParamCount = scope->saved_param_count;
    gShellPositionalOwned = scope->saved_params_owned;
    shellVariableAttributesFree(gShellVariableAttributes, gShellVariableAttributeCount);
    gShellVariableAttributes = scope->saved_attributes;
    gShellVariableAttributeCount = scope->saved_attribute_count;
    gShellIfsUnset = scope->saved_ifs_unset;
    shellTrapClearEntry(&gShellErrTrap);
    shellTrapClearEntry(&gShellDebugTrap);
    shellTrapClearEntry(&gShellReturnTrap);
    gShellErrTrap = scope->saved_err_trap;
    gShellDebugTrap = scope->saved_debug_trap;
    gShellReturnTrap = scope->saved_return_trap;
    shellCallStackSwap(&state->calls);
    vprocEnvActivate(scope->previous_env);
    vprocSetSubshellPid(scope->previous_subshell_pid);
    shellRuntimeActivateContext(scope->previous_ctx);
    shellBodyStateFree(state);
}
#endif

/* A compound command run apart from the shell. On a host this is a forked child, which
 * has its own everything. On iOS it is this thread and the vproc it runs under, with what
 * shellBodyStateCapture took. `exit` ends the body, and its status is the command's. */
static bool shellRunBody(VM *vm, ShellCommand *cmd) {
    VM *body_vm = (VM *)malloc(sizeof(VM));
    if (!body_vm) {
        runtimeError(vm, "subshell: out of memory");
        shellUpdateStatus(1);
        return true;
    }
    initVM(body_vm);
    body_vm->frontendContext = vm ? vm->frontendContext : NULL;
#if defined(PSCAL_TARGET_IOS)
    ShellBodyState *state = cmd->body_state;
    cmd->body_state = NULL;
    ShellBodyScope scope;
    shellBodyScopeEnter(state, &scope);
    if (state) {
        body_vm->frontendContext = state->ctx;
    }
#endif
    /* The loops around it are the shell's: `( break; echo on )` in one says so and goes on. */
    gShellCallersLoops = gShellLoopStackSize;
    gShellRuntime.loops_around = 0;
    size_t redirect_scope_depth = shellRuntimeRedirectScopeDepth();
    InterpretResult result = INTERPRET_OK;
#if defined(PSCAL_TARGET_IOS)
    const bool over = state && state->over;
#else
    const bool over = false;
#endif
    if (over) {
        shellUpdateStatus(128 + SIGKILL);
    } else {
        result = interpretBytecode(body_vm, &cmd->body->chunk, globalSymbols, constGlobalSymbols, procedure_table, 0);
    }
    shellRuntimeFinishChunk(body_vm);
    shellRuntimeUnwindRedirectScopes(redirect_scope_depth);
    /* Whatever ended the body ends with it: it may run on the shell's own thread. */
    gShellReturnPending = false;
    gShellDiscardPending = false;
    bool exit_requested = shellRuntimeConsumeExitRequested();
    int status = (result == INTERPRET_OK || exit_requested) ? shellRuntimeLastStatus() : 1;
    shellRuntimeRunExitTrap();
    if (shellRuntimeConsumeExitRequested()) {
        status = shellRuntimeLastStatus();
    }
    if (shellRuntimeTakeLineInterrupt()) {
        status = 128 + SIGINT;
    }
    bool left_stages = shellRuntimeChunkLeftStages();
    if (!left_stages) {
        freeVM(body_vm);
        free(body_vm);
    }
#if defined(PSCAL_TARGET_IOS)
    if (left_stages && state) {
        state->ctx = NULL;
    }
    shellBodyScopeLeave(state, &scope);
#endif
    shellUpdateStatus(status);
    return true;
}

static void shellCheckBuiltinOutput(VM *vm, const char *name);

#if defined(PSCAL_TARGET_IOS)
static bool shellInvokeBuiltin(VM *vm, ShellCommand *cmd);

/* A function, eval or source as a stage runs apart too, as a process would under bash. The
 * stage's thread shares the shell's context, so the commands inside would count as stages
 * of the pipeline it is in: `echo a | f` lost f's output. */
static bool shellStageRunsShellCode(const ShellCommand *cmd) {
    if (!cmd || cmd->body || cmd->argc == 0 || !cmd->argv || !cmd->argv[0]) {
        return false;
    }
    const char *name = cmd->argv[0];
    if (!cmd->ignore_functions && shellFindCompiledFunction(name)) {
        return true;
    }
    return strcmp(name, "eval") == 0 || strcmp(name, "source") == 0 || strcmp(name, ".") == 0;
}

/* Shell code alone in a command is the shell going on with its script, so what it leaves running
 * is the shell's to wait for. `command` and `builtin` only pick how the name is looked up. */
static bool shellStageLeavesJobsToShell(const ShellCommand *cmd) {
    if (shellStageRunsShellCode(cmd)) {
        return true;
    }
    if (!cmd || cmd->body || !cmd->argv) {
        return false;
    }
    size_t word = 0;
    while (word < (size_t)cmd->argc && cmd->argv[word] &&
           (strcmp(cmd->argv[word], "command") == 0 || strcmp(cmd->argv[word], "builtin") == 0)) {
        word++;
        while (word < (size_t)cmd->argc && cmd->argv[word] && strcmp(cmd->argv[word], "-p") == 0) {
            word++;
        }
        if (word < (size_t)cmd->argc && cmd->argv[word] && strcmp(cmd->argv[word], "--") == 0) {
            word++;
        }
    }
    if (word == 0 || word >= (size_t)cmd->argc || !cmd->argv[word]) {
        return false;
    }
    const char *name = cmd->argv[word];
    return strcmp(name, "eval") == 0 || strcmp(name, "source") == 0 || strcmp(name, ".") == 0;
}

static bool shellCommandIsFrontendToolName(const char *name);

#endif

/* `jobs` as a stage's whole command, or under `command`: bash's stage keeps the listing for that,
 * and nothing else. `builtin jobs`, `eval jobs`, `{ jobs; }` and a function list nothing there. */
static bool shellCommandIsJobsListing(const ShellCommand *cmd) {
    if (!cmd || cmd->body || cmd->argc == 0 || !cmd->argv || !cmd->argv[0]) {
        return false;
    }
    size_t word = 0;
    if (strcmp(cmd->argv[0], "command") == 0) {
        word = 1;
        if (word < cmd->argc && strcmp(cmd->argv[word], "--") == 0) {
            word++;
        }
    }
    return word < cmd->argc && strcmp(cmd->argv[word], "jobs") == 0 && !shellFindCompiledFunction("jobs");
}

#if defined(PSCAL_TARGET_IOS)
/* A job runs apart from the shell as a forked child does, so what any builtin in it changes stays
 * there: `cd d &`, `read v <<< x &`, `alias a=b &`. printf (-v), pwd and kill (%n) are applets too,
 * but run as builtins here. What is only a program keeps to what it was handed. */
static bool shellJobNeedsOwnState(const ShellCommand *cmd) {
    if (shellStageRunsShellCode(cmd)) {
        return true;
    }
    if (!cmd || cmd->body || cmd->argc == 0 || !cmd->argv || !cmd->argv[0]) {
        return false;
    }
    char lookup_buf[PATH_MAX];
    const char *name = shellCommandLookupName(cmd->argv[0], lookup_buf, sizeof(lookup_buf));
    if (!shellIsRuntimeBuiltin(name) || shellCommandIsFrontendToolName(name) || shellIOSFrontendHandler(name)) {
        return false;
    }
    return !smallclueFindApplet(name) || strcmp(name, "printf") == 0 || strcmp(name, "pwd") == 0 ||
           strcmp(name, "kill") == 0;
}

/* So does a stage: `cd d | cat`, `echo x | read v`. Only `jobs | wc -l` can look at the shell's
 * jobs, as under bash; a stage's `kill %1` finds no such job there either. */
static ShellBodyState *shellStageStateCapture(const ShellCommand *cmd) {
    if (!shellJobNeedsOwnState(cmd)) {
        return NULL;
    }
    bool lists_jobs = shellCommandIsJobsListing(cmd) && !gShellRuntime.pipeline.async;
    if (lists_jobs) {
        /* What has ended is listed as that, and only this shell can tell. */
        shellCollectJobs();
    }
    ShellBodyState *state = shellBodyStateCapture();
    if (state) {
        state->lists_jobs = lists_jobs;
    }
    return state;
}

static bool shellRunShellCodeStage(VM *vm, ShellCommand *cmd) {
    VM *stage_vm = (VM *)malloc(sizeof(VM));
    if (!stage_vm) {
        runtimeError(vm, "subshell: out of memory");
        shellUpdateStatus(1);
        return true;
    }
    initVM(stage_vm);
    ShellBodyState *state = cmd->body_state;
    cmd->body_state = NULL;
    stage_vm->frontendContext = state->ctx;
    ShellBodyScope scope;
    /* `true | break` in a loop has only itself to leave, and says nothing, as under bash. */
    bool leaves_itself = state->in_loop && !shellStageRunsShellCode(cmd) &&
                         (strcmp(cmd->argv[0], "break") == 0 || strcmp(cmd->argv[0], "continue") == 0);
    shellBodyScopeEnter(state, &scope);
    bool ran = true;
    if (leaves_itself || state->over) {
        shellUpdateStatus(state->over ? 128 + SIGKILL : 0);
    } else {
        for (size_t i = 0; i < cmd->stage_fd_var_count; ++i) {
            shellFdVarAssign(cmd->stage_fd_vars[i].name, cmd->stage_fd_vars[i].fd);
        }
        ran = shellInvokeBuiltin(stage_vm, cmd);
    }
    (void)shellRuntimeConsumeExitRequested();
    int status = shellRuntimeLastStatus();
    shellRuntimeRunExitTrap();
    if (shellRuntimeConsumeExitRequested()) {
        status = shellRuntimeLastStatus();
    }
    freeVM(stage_vm);
    free(stage_vm);
    shellBodyScopeLeave(state, &scope);
    shellUpdateStatus(status);
    return ran;
}
#endif

/* Builtins that only write. One can wait for a pipe's reader, and a signal that ends the command ends that. */
static bool shellBuiltinOnlyWrites(const char *name) {
    static const char *const kNames[] = {"echo",    "printf", "pwd",  "type",  "help",  "alias", "set",
                                         "declare", "typeset", "export", "readonly", "history", "dirs", "jobs",
                                         "times",   "shopt",  "bind", "trap",  "kill",  "ulimit", "umask"};
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) {
        if (strcmp(name, kNames[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void shellOutputMayStop(bool on) {
#if defined(PSCAL_TARGET_IOS)
    vprocSetShellWaits(on ? (uint32_t)shellSignalsToActOn(false) : 0, true);
#else
    const bool key_stops = shellRuntimeGetSignalTrapAction(SIGINT) == SHELL_TRAP_ACTION_DEFAULT;
    gShellOutputMayStop = !on ? 0 : key_stops ? SHELL_OUTPUT_STOPS_FOR_KEY | SHELL_OUTPUT_STOPS_FOR_ENDINGS
                                              : SHELL_OUTPUT_STOPS_FOR_ENDINGS;
    if (!on && gShellOutputFlags >= 0) {
        (void)fcntl(STDOUT_FILENO, F_SETFL, gShellOutputFlags);
        gShellOutputFlags = -1;
    }
#endif
}

static bool shellInvokeBuiltin(VM *vm, ShellCommand *cmd) {
    if (!cmd || cmd->argc == 0 || !cmd->argv[0] || *cmd->argv[0] == '\0') {
        return false;
    }
    if (cmd->body) {
        return shellRunBody(vm, cmd);
    }
#if defined(PSCAL_TARGET_IOS)
    if (cmd->body_state) {
        return shellRunShellCodeStage(vm, cmd);
    }
#endif
    const char *name_raw = cmd->argv[0];
    if (!cmd->ignore_functions && shellFindCompiledFunction(name_raw)) {
        ShellExecRedirBackup *redir_backups = NULL;
        size_t redir_backup_count = 0;
        shellFlushStandardStreams();
        if (!shellApplyExecRedirections(cmd, &redir_backups, &redir_backup_count)) {
            return true;
        }
        bool ran = shellInvokeFunction(vm, cmd);
        shellFlushStandardStreams();
        shellRestoreExecRedirections(redir_backups, redir_backup_count);
        shellFreeExecRedirBackups(redir_backups, redir_backup_count);
        return ran;
    }
    char lookup_buf[PATH_MAX];
    const char *name = shellCommandLookupName(name_raw, lookup_buf, sizeof(lookup_buf));
    const char *canonical = shellBuiltinCanonicalName(name);
    const char *lookup = canonical ? canonical : name;
    if (shellRuntimeBuiltinDisabled(lookup)) {
        return false;
    }
    bool is_runtime_builtin = shellIsRuntimeBuiltin(lookup);
    if (!is_runtime_builtin) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    /* The VM's math and file routines of these names take values, not a command
     * line (`ln -s a b` called ln(x), `halt -w` called Halt("-w")). As commands they
     * mean the applets. poweroff and reboot get here as halt, their canonical name. */
    if ((strcasecmp(lookup, "ln") == 0 || strcasecmp(lookup, "mkdir") == 0 ||
         strcasecmp(lookup, "rmdir") == 0 || strcasecmp(lookup, "reset") == 0 ||
         strcasecmp(lookup, "halt") == 0) &&
        smallclueFindApplet(lookup) != NULL) {
        return false;
    }
#endif
    VmBuiltinFn handler = getVmBuiltinHandler(lookup);
    if (!handler && canonical && canonical != name) {
        handler = getVmBuiltinHandler(name);
    }
#if defined(PSCAL_TARGET_IOS)
    if (!handler && canonical) {
        if (strcasecmp(canonical, "clike") == 0) {
            handler = vmBuiltinShellClike;
        } else if (strcasecmp(canonical, "pascal") == 0) {
            handler = vmBuiltinShellPascal;
        } else if (strcasecmp(canonical, "rea") == 0) {
            handler = vmBuiltinShellRea;
        } else if (strcasecmp(canonical, "aether") == 0) {
            handler = vmBuiltinShellAether;
        } else if (strcasecmp(canonical, "pscalvm") == 0) {
            handler = vmBuiltinShellPscalVm;
        } else if (strcasecmp(canonical, "pscaljson2bc") == 0) {
            handler = vmBuiltinShellPscalJson2bc;
        } else if (shellNameIsOwnShell(canonical)) {
            handler = vmBuiltinShellExshTool;
        }
    }
#endif
    if (!handler && is_runtime_builtin) {
        /* Fallback to canonical lookup via builtin table if registry failed. */
        const char *fallback = shellBuiltinCanonicalName(name);
        if (fallback && fallback != canonical) {
            handler = getVmBuiltinHandler(fallback);
            canonical = fallback;
            lookup = canonical ? canonical : name;
        }
    }
#if defined(PSCAL_TARGET_IOS)
    if (!handler && is_runtime_builtin && shellDispatchIOSFrontendBuiltin(vm, cmd)) {
        return true;
    }
#endif
    if (!handler) {
        if (!is_runtime_builtin) {
            return false;
        }
        fprintf(stderr, "[builtin-missing] name=%s canonical=%s\n",
                name,
                canonical ? canonical : "<null>");
        const char *label = canonical ? canonical : name;
        if (vm) {
            runtimeError(vm, "shell builtin '%s': not available", label ? label : "<builtin>");
        } else {
            fprintf(stderr, "exsh: shell builtin '%s' is not available\n", label ? label : "<builtin>");
        }
        shellUpdateStatus(127);
        return true;
    }
    int arg_count = (cmd->argc > 0) ? (int)cmd->argc - 1 : 0;
    bool include_assignments_as_args = false;
    if (canonical) {
        if (strcmp(canonical, "local") == 0 ||
            strcmp(canonical, "declare") == 0 ||
            strcmp(canonical, "typeset") == 0) {
            include_assignments_as_args = true;
        }
    }
    int extra_assign_args = (include_assignments_as_args && cmd->assignment_count > 0)
                                ? (int)cmd->assignment_count
                                : 0;
    int total_args = arg_count + extra_assign_args;
    Value *args = NULL;
    int previous_line = gShellCurrentCommandLine;
    int previous_column = gShellCurrentCommandColumn;
    shellRuntimeSetCurrentCommandLocation(cmd->line, cmd->column);
    ShellExecRedirBackup *redir_backups = NULL;
    size_t redir_backup_count = 0;
    shellFlushStandardStreams();
    if (!shellApplyExecRedirections(cmd, &redir_backups, &redir_backup_count)) {
        if (args) {
            for (int i = 0; i < arg_count; ++i) {
                freeValue(&args[i]);
            }
            free(args);
        }
        shellRuntimeSetCurrentCommandLocation(previous_line, previous_column);
        return true;
    }

    const char *previous_name = shellRuntimeCurrentCommandName();
    shellRuntimeSetCurrentCommandName(name);
    bool previous_background = gShellCurrentBuiltinBackground;
    gShellCurrentBuiltinBackground = cmd->background;
    bool profile_enabled = vmOpcodeProfileIsEnabled();
    const char *profile_name = canonical ? canonical : name;
    if (profile_enabled) {
        vmProfileShellBuiltin(profile_name);
    }

    bool handled = false;
    if (canonical && strcmp(canonical, "test") == 0) {
        const char **expr_args = (const char **)(cmd->argv + 1);
        int expr_argc = (int)cmd->argc - 1;
        bool is_bracket = (name && strcmp(name, "[") == 0);
        bool fast_result = false;
        if (shellBuiltinTestFastEval(expr_args, expr_argc, is_bracket, &fast_result)) {
            shellUpdateStatus(fast_result ? 0 : 1);
            handled = true;
        }
    }
    if (!handled && canonical && strcmp(canonical, ":") == 0) {
        shellUpdateStatus(cmd->empty_stage_status);
        handled = true;
    }
    if (!handled && canonical && strcmp(canonical, "true") == 0) {
        shellUpdateStatus(0);
        handled = true;
    }
    if (!handled && canonical && strcmp(canonical, "false") == 0) {
        shellUpdateStatus(1);
        handled = true;
    }
    if (!handled && canonical && strcmp(canonical, "__shell_arithmetic") == 0) {
        const char *expression = (cmd->argc > 1 && cmd->argv[1]) ? cmd->argv[1] : NULL;
        int status = 0;
        if (expression && shellBuiltinArithmeticFastEval(expression, &status)) {
            shellUpdateStatus(status);
            handled = true;
        }
    }

    if (!handled) {
        if (total_args > 0) {
            args = calloc((size_t)total_args, sizeof(Value));
            if (!args) {
                runtimeError(vm, "shell builtin '%s': out of memory", name);
                shellUpdateStatus(1);
                gShellCurrentBuiltinBackground = previous_background;
                shellRuntimeSetCurrentCommandName(previous_name);
                shellFlushStandardStreams();
                shellRestoreExecRedirections(redir_backups, redir_backup_count);
                shellFreeExecRedirBackups(redir_backups, redir_backup_count);
                shellRuntimeSetCurrentCommandLocation(previous_line, previous_column);
                return true;
            }
            int arg_index = 0;
            for (; arg_index < arg_count; ++arg_index) {
                args[arg_index] = makeString(cmd->argv[arg_index + 1]);
            }
            if (extra_assign_args > 0) {
                for (size_t j = 0; j < cmd->assignment_count; ++j, ++arg_index) {
                    const char *text = cmd->assignments[j].text ? cmd->assignments[j].text : "";
                    args[arg_index] = makeString(text);
                }
            }
        }
        bool only_writes = shellBuiltinOnlyWrites(canonical ? canonical : name);
        if (only_writes) {
            shellOutputMayStop(true);
        }
        handler(vm, total_args, args);
        shellCheckBuiltinOutput(vm, name);
        if (only_writes) {
            shellOutputMayStop(false);
        }
    }
    gShellCurrentBuiltinBackground = previous_background;
    shellRuntimeSetCurrentCommandName(previous_name);
    shellFlushStandardStreams();
    shellRestoreExecRedirections(redir_backups, redir_backup_count);
    shellFreeExecRedirBackups(redir_backups, redir_backup_count);
    if (args) {
        for (int i = 0; i < total_args; ++i) {
            freeValue(&args[i]);
        }
        free(args);
    }
    shellRuntimeSetCurrentCommandLocation(previous_line, previous_column);
    return true;
}

static int shellStatusFromWait(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    if (WIFSTOPPED(status)) {
        return 128 + WSTOPSIG(status);
    }
    return status;
}

static void shellFreeJob(ShellJob *job) {
    if (!job) {
        return;
    }
    if (job->pids && job->pid_count > 0) {
        for (size_t i = 0; i < job->pid_count; ++i) {
            if (job->pids[i] > 0) {
                vprocSetJobId(job->pids[i], 0);
                vprocSetCommandLabel(job->pids[i], NULL);
            }
        }
    }
    if (shellGroupIsItsOwn(job->pgid)) {
        vprocSetJobId(job->pgid, 0);
        vprocSetCommandLabel(job->pgid, NULL);
    }
    free(job->command);
    job->command = NULL;
    free(job->pids);
    job->pids = NULL;
    job->pid_count = 0;
    job->pgid = -1;
    job->running = false;
    job->stopped = false;
    job->disowned = false;
    job->inherited = false;
    job->last_status = 0;
}

static void shellRemoveJobAt(size_t index) {
    if (index >= gShellJobCount) {
        return;
    }
    ShellJob *job = &gShellJobs[index];
    shellFreeJob(job);
    if (index + 1 < gShellJobCount) {
        memmove(&gShellJobs[index],
                &gShellJobs[index + 1],
                (gShellJobCount - index - 1) * sizeof(ShellJob));
    }
    gShellJobCount--;
    if (gShellJobCount == 0 && gShellJobs) {
        free(gShellJobs);
        gShellJobs = NULL;
    }
}

/* Call before the job leaves the table. As in bash the status stays known by the job's last pid
 * however often it is asked for. A disowned job gives 0: bash forgets it when told to, before it
 * has a status. */
/* A job's text outlives it, in copies of the finished list that are never freed one by one. There
 * are as many texts as `&`s in what the shell has read. */
static const char *shellJobTextIntern(const char *text) {
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    static char **texts = NULL;
    static size_t count = 0;
    static size_t capacity = 0;
    if (!text || !*text) {
        return NULL;
    }
    const char *found = NULL;
    pthread_mutex_lock(&mutex);
    for (size_t i = 0; i < count && !found; ++i) {
        if (strcmp(texts[i], text) == 0) {
            found = texts[i];
        }
    }
    if (!found && count < 4096) {
        if (count == capacity) {
            size_t grown_capacity = capacity ? capacity * 2 : 32;
            char **grown = (char **)realloc(texts, grown_capacity * sizeof(char *));
            if (grown) {
                texts = grown;
                capacity = grown_capacity;
            }
        }
        char *copy = count < capacity ? strdup(text) : NULL;
        if (copy) {
            texts[count++] = copy;
            found = copy;
        }
    }
    pthread_mutex_unlock(&mutex);
    return found;
}

static ShellFinishedJob *shellRememberFinishedJob(const ShellJob *job, bool reported) {
    ShellRuntimeState *ctx = shellGetContext();
    if (!ctx) {
        return NULL;
    }
    if (ctx->finished_job_count == SHELL_FINISHED_JOB_MAX) {
        ctx->finished_job_count--;
        memmove(&ctx->finished_jobs[0], &ctx->finished_jobs[1],
                ctx->finished_job_count * sizeof(ctx->finished_jobs[0]));
    }
    ShellFinishedJob *entry = &ctx->finished_jobs[ctx->finished_job_count++];
    entry->pgid = job->pgid;
    entry->last_pid = job->last_pid;
    entry->id = job->id;
    entry->status = job->disowned ? 0 : job->last_status;
    entry->has_id = !job->disowned;
    entry->reported = reported || job->disowned;
    entry->killed_now = job->killed_now;
    entry->next_repeats = false;
    entry->waits_since = 0;
    entry->term_signal = job->term_signal;
    entry->text = job->text ? job->text : shellJobTextIntern(job->command);
    entry->first_pid = job->first_pid > 0 ? job->first_pid : job->last_pid;
    return entry;
}

static ShellFinishedJob *shellFindFinishedJobByPid(pid_t pid) {
    ShellRuntimeState *ctx = shellGetContext();
    for (size_t i = ctx ? ctx->finished_job_count : 0; i > 0; --i) {
        ShellFinishedJob *entry = &ctx->finished_jobs[i - 1];
        if (entry->last_pid == pid || entry->pgid == pid) {
            return entry;
        }
    }
    return NULL;
}

static ShellFinishedJob *shellFindFinishedJobById(size_t id) {
    ShellRuntimeState *ctx = shellGetContext();
    for (size_t i = ctx ? ctx->finished_job_count : 0; i > 0; --i) {
        ShellFinishedJob *entry = &ctx->finished_jobs[i - 1];
        if (entry->has_id && entry->id == id) {
            return entry;
        }
    }
    return NULL;
}

/* A job is starting. What has been reported gives up its number. A pid the system has used again
 * means the new job from now on. */
static void shellFinishedJobsBeforeNewJob(const pid_t *pids, size_t pid_count) {
    ShellRuntimeState *ctx = shellGetContext();
    if (!ctx) {
        return;
    }
    size_t kept = 0;
    for (size_t i = 0; i < ctx->finished_job_count; ++i) {
        ShellFinishedJob entry = ctx->finished_jobs[i];
        /* Not by group: on iOS a subshell's jobs are all in the subshell's. */
        bool reused = false;
        for (size_t j = 0; j < pid_count && !reused; ++j) {
            reused = entry.last_pid == pids[j];
        }
        if (reused) {
            continue;
        }
        if (entry.reported) {
            entry.has_id = false;
        }
        ctx->finished_jobs[kept++] = entry;
    }
    ctx->finished_job_count = kept;
}

/* `jobs` has reported it, or a prompt has. Its pid still works, %n no longer does, and wait -n
 * passes it by. */
static void shellFinishedJobReported(ShellFinishedJob *entry) {
    entry->reported = true;
    entry->has_id = false;
}

/* A fork, or `jobs`: what `wait` has used is gone from the numbers now. */
static void shellFinishedJobsForgetWaited(void) {
    ShellRuntimeState *ctx = shellGetContext();
    for (size_t i = 0; ctx && i < ctx->finished_job_count; ++i) {
        if (ctx->finished_jobs[i].reported) {
            ctx->finished_jobs[i].has_id = false;
        }
    }
}

#if defined(PSCAL_TARGET_IOS)
static ShellJob *shellFindJobByPid(pid_t pid);
#endif

/* A subshell numbers the jobs it started, and so do a substitution and a shell started as a
 * command. The session's others are not its to wait for, and a stamp on its own would have the
 * shell above mirror them. */
static bool shellNumbersItsOwnJobs(void) {
    return gShellRuntime.in_subshell || gShellCommandSubFrame || gShellRuntime.started_as_command;
}

/* One past the highest still known, as bash numbers them. */
static size_t shellAllocateJobId(void) {
    size_t highest = 0;
#if defined(PSCAL_TARGET_IOS)
    int shell_pid = vprocGetShellSelfPid();
    int current_sid = (shell_pid > 0) ? vprocGetSid(shell_pid) : 0;
    size_t snap_cap = shellNumbersItsOwnJobs() ? 0 : vprocSnapshot(NULL, 0);
    if (snap_cap > 0) {
        VProcSnapshot *snaps = (VProcSnapshot *)calloc(snap_cap, sizeof(VProcSnapshot));
        if (snaps) {
            size_t snap_count = vprocSnapshot(snaps, snap_cap);
            for (size_t i = 0; i < snap_count; ++i) {
                const VProcSnapshot *s = &snaps[i];
                if (s->pid <= 0 || s->job_id <= 0 || (current_sid > 0 && s->sid > 0 && s->sid != current_sid)) {
                    continue;
                }
                if ((size_t)s->job_id > highest) {
                    highest = (size_t)s->job_id;
                }
            }
            free(snaps);
        }
    }
#endif
    for (size_t i = 0; i < gShellJobCount; ++i) {
        if (gShellJobs[i].id > highest) {
            highest = gShellJobs[i].id;
        }
    }
    ShellRuntimeState *ctx = shellGetContext();
    for (size_t i = 0; ctx && i < ctx->finished_job_count; ++i) {
        if (ctx->finished_jobs[i].has_id && ctx->finished_jobs[i].id > highest) {
            highest = ctx->finished_jobs[i].id;
        }
    }
    return highest + 1;
}

static ShellJob *shellRegisterJob(pid_t pgid, const pid_t *pids, size_t pid_count, const ShellCommand *cmd) {
    if (pgid <= 0 || !pids || pid_count == 0) {
        return NULL;
    }
    pid_t *pid_copy = malloc(sizeof(pid_t) * pid_count);
    if (!pid_copy) {
        return NULL;
    }
    memcpy(pid_copy, pids, sizeof(pid_t) * pid_count);
    shellFinishedJobsBeforeNewJob(pids, pid_count);

    char label_buf[128] = {0};
    char *summary = NULL;
    if (cmd && cmd->argc > 0 && cmd->argv) {
        size_t len = 0;
        for (size_t i = 0; i < cmd->argc; ++i) {
            len += strlen(cmd->argv[i]) + 1;
        }
        summary = malloc(len + 1);
        if (summary) {
            summary[0] = '\0';
            for (size_t i = 0; i < cmd->argc; ++i) {
                strcat(summary, cmd->argv[i]);
                if (i + 1 < cmd->argc) {
                    strcat(summary, " ");
                }
            }
        }
    }

    if (!summary) {
        /* Try to reuse any stored label from the vproc table. */
        if (!vprocGetCommandLabel(pgid, label_buf, sizeof(label_buf)) && pid_count > 0) {
            (void)vprocGetCommandLabel(pids[0], label_buf, sizeof(label_buf));
        }
        if (label_buf[0]) {
            summary = strdup(label_buf);
        } else {
            summary = strdup("unknown");
        }
    }
    if (summary && label_buf[0] == '\0') {
        strncpy(label_buf, summary, sizeof(label_buf) - 1);
        label_buf[sizeof(label_buf) - 1] = '\0';
    }

    ShellJob *new_jobs = realloc(gShellJobs, sizeof(ShellJob) * (gShellJobCount + 1));
    if (!new_jobs) {
        free(summary);
        free(pid_copy);
        return NULL;
    }

    gShellJobs = new_jobs;
    ShellJob *job = &gShellJobs[gShellJobCount++];
    /* realloc leaves what an old job left, and choosing a number looks at every slot. */
    memset(job, 0, sizeof(*job));
    /* Preserve any existing vproc job id; otherwise allocate a new one and stamp it. A shell with
     * numbers of its own does neither: its jobs share its group, whose row holds the number its
     * shell gave it. */
    bool own_numbers = shellNumbersItsOwnJobs();
    /* A group's row is the job's only if the group is. */
    bool own_group = shellGroupIsItsOwn(pgid);
    int job_id = (own_numbers || !own_group) ? 0 : vprocGetJobId(pgid);
    if (!own_numbers && job_id <= 0 && pid_count > 0) {
        job_id = vprocGetJobId(pids[0]);
    }
    if (job_id > 0) {
        for (size_t i = 0; i < gShellJobCount; ++i) {
            ShellJob *existing = &gShellJobs[i];
            if (existing->id != (size_t)job_id) {
                continue;
            }
            bool same_job = (existing->pgid == pgid);
            if (!same_job && existing->pids && existing->pid_count > 0) {
                for (size_t j = 0; j < existing->pid_count; ++j) {
                    if (existing->pids[j] <= 0) {
                        continue;
                    }
                    for (size_t k = 0; k < pid_count; ++k) {
                        if (existing->pids[j] == pids[k]) {
                            same_job = true;
                            break;
                        }
                    }
                    if (same_job) {
                        break;
                    }
                }
            }
            if (!same_job) {
                job_id = 0;
            }
            break;
        }
    }
    if (job_id <= 0) {
        job_id = (int)shellAllocateJobId();
        if (!own_numbers) {
            if (own_group) {
                vprocSetJobId(pgid, job_id);
            }
            for (size_t i = 0; i < pid_count; ++i) {
                vprocSetJobId(pids[i], job_id);
            }
        }
    }
    job->id = (size_t)job_id;
    job->pgid = pgid;
    job->pids = pid_copy;
    job->pid_count = pid_count;
    job->last_pid = pids[pid_count - 1];
    job->first_pid = pids[0];
    if (cmd) {
        job->text = gShellRuntime.pending_job_text;
        gShellRuntime.pending_job_text = NULL;
    }
    for (size_t i = 0; i < pid_count; ++i) {
        vprocSetCommandLabel(pids[i], summary);
        if (pgid > 0) {
            vprocSetPgid(pids[i], (int)pgid);
            int shell_pid = vprocGetShellSelfPid();
            if (shell_pid > 0 && pids[i] != shell_pid) {
                int sid = vprocGetSid((int)pids[i]);
                /* Never rewrite the session leader's parent (kernel/sid). */
                if (sid > 0 && sid == (int)pids[i]) {
                    continue;
                }
                /* The vproc that starts a job is the one whose `wait` must find it. A task
                 * mirrored from the vproc table (no command) keeps its parent. */
                VProc *waiter = cmd ? vprocCurrent() : NULL;
                int waiter_pid = waiter ? vprocPid(waiter) : -1;
                if (waiter_pid > 0 && waiter_pid != pids[i]) {
                    vprocSetParent(pids[i], waiter_pid);
                } else if (!cmd) {
                    vprocSetParent(pids[i], shell_pid);
                }
            }
        }
    }
    if (own_group) {
        vprocSetCommandLabel(pgid, summary);
    }
    job->running = true;
    job->stopped = false;
    job->disowned = false;
    job->inherited = false;
    job->last_status = 0;
    job->command = summary;
    /* One mirrored from the vproc table may be anyone's. */
    if (cmd) {
        shellCommandSubRecordJob(pids, pid_count);
    }
    return job;
}

static void shellJobMarkRunning(ShellJob *job) {
    if (!job) {
        return;
    }
    job->running = true;
    job->stopped = false;
}

static void shellJobHasStopped(ShellJob *job, int signo) {
    job->notified = job->notified && job->stopped;
    job->running = false;
    job->stopped = true;
    job->stop_signal = signo;
}

static void shellJobMarkStopped(ShellJob *job, int status) {
    if (!job) {
        return;
    }
    shellJobHasStopped(job, status > 128 ? status - 128 : 0);
    job->last_status = status;
}

static bool shellJobSendSignal(const ShellJob *job, int signo, bool prefer_group) {
    if (!job || signo <= 0) {
        return false;
    }
    bool delivered = false;
    prefer_group = prefer_group && shellGroupIsItsOwn(job->pgid);
    if (prefer_group) {
        if (shellJobControlSendPgid(job->pgid, signo) == 0) {
            delivered = true;
        }
    }
    if (!prefer_group || !delivered) {
        for (size_t i = 0; i < job->pid_count; ++i) {
            pid_t pid = job->pids[i];
            if (pid <= 0) {
                continue;
            }
            if (shellJobControlSendPid(pid, signo) == 0) {
                delivered = true;
            }
        }
    }
    return delivered;
}

static bool shellJobContinue(ShellJob *job, bool prefer_group) {
    if (!job) {
        return false;
    }
    bool ok = shellJobSendSignal(job, SIGCONT, prefer_group);
    if (ok) {
        shellJobMarkRunning(job);
    }
    return ok;
}

static int shellCollectJobs(void) {
    bool prompt_dbg = false;
    shellCommandSubReapOrphans();
#if defined(PSCAL_TARGET_IOS)
    int shell_pid = 0;
    int current_sid = 0;
    /* Mirror synthetic vproc tasks into the job table if they were launched
     * without registering a ShellJob.
     *
     * Important: do NOT treat every synthetic vproc task as a "job". Jobs are
     * shell-managed background pipelines. We only mirror entries that already
     * carry a non-zero vproc job id, otherwise core session entities (kernel,
     * shell, pumps, etc.) pollute the job table and break job-spec semantics. */
    bool dbg = SHELL_KILL_DEBUG();
    prompt_dbg = getenv("PSCALI_PROMPT_DEBUG") != NULL;
    if (prompt_dbg) {
        fprintf(stderr, "[jobs] collect begin count=%zu\n", gShellJobCount);
    }
    shell_pid = vprocGetShellSelfPid();
    current_sid = (shell_pid > 0) ? vprocGetSid(shell_pid) : 0;
    /* A subshell's jobs are the ones it started, not its shell's that run beside it. So are a
     * substitution's, and those of a shell started as a command, which would also collect the
     * caller's. */
    size_t snap_cap = shellNumbersItsOwnJobs() ? 0 : vprocSnapshot(NULL, 0);
    if (snap_cap > 0) {
            VProcSnapshot *snaps = (VProcSnapshot *)calloc(snap_cap, sizeof(VProcSnapshot));
            if (snaps) {
                size_t snap_count = vprocSnapshot(snaps, snap_cap);
                if (prompt_dbg) {
                    fprintf(stderr, "[jobs] snapshot count=%zu\n", snap_count);
                }
                if (dbg) {
                    fprintf(stderr, "[jobs-ios] snapshot count=%zu\n", snap_count);
                }
    for (size_t i = 0; i < snap_count; ++i) {
        const VProcSnapshot *s = &snaps[i];
        if (!s || s->pid <= 0 || s->exited) {
            continue;
        }
        /* When multiple shells/windows are active in the same process, vproc
         * snapshots can include tasks from other sessions. Only mirror tasks
         * that belong to the current shell session. */
        if (current_sid > 0 && s->sid > 0 && s->sid != current_sid) {
            continue;
        }
        bool has_jobid = (s->job_id > 0);
        if (!has_jobid) {
            continue;
        }
        /* Ignore snapshots that have no command label; these are typically
         * helper threads (output pumps, etc.) that should not appear as
         * jobs. */
        if (s->command[0] == '\0') {
            continue;
        }
        /* Skip snapshots whose label is the shell (self) to avoid mirroring the
         * foreground shell as a background job after reaping. */
        if (strcmp(s->command, "shell") == 0) {
            continue;
        }
        if (shell_pid > 0 && s->pid == shell_pid) {
            continue;
        }
        if (s->pid == vprocGetShellSelfPid() ||
            pthread_equal(s->tid, pthread_self())) {
            continue;
        }
                    if (dbg) {
                        fprintf(stderr, "[jobs-ios] snapshot pid=%d tid=%p exited=%d stopped=%d status=%d label='%s'\n",
                                (int)s->pid,
                                (void *)s->tid,
                                (int)s->exited,
                                (int)s->stopped,
                                s->status,
                                s->command);
                    }
                    if (shellFindJobByPid((pid_t)s->pid)) {
                        continue;
                    }
                    pid_t pid_copy[1] = { (pid_t)s->pid };
                    ShellJob *job = shellRegisterJob((pid_t)s->pid, pid_copy, 1, NULL);
                    if (job) {
                        job->running = !s->exited && !s->stopped;
                        job->stopped = s->stopped;
                        job->last_status = s->status;
                        if (!job->command && s->command[0]) {
                            job->command = strdup(s->command);
                        }
                        /* If the snapshot carries a job id, keep it stable so %n works. */
                        if (s->job_id > 0) {
                            job->id = (size_t)s->job_id;
                            vprocSetJobId(s->pid, s->job_id);
                        }
                    }
                }
                free(snaps);
            }
        }
#endif
    int reaped = 0;
    for (size_t i = 0; i < gShellJobCount;) {
        ShellJob *job = &gShellJobs[i];
        bool job_active = false;
        if (job->inherited) {
            ++i;
            continue;
        }
        if (prompt_dbg) {
            fprintf(stderr,
                    "[jobs] scan job[%zu] id=%zu pgid=%d stopped=%d running=%d pid_count=%zu\n",
                    i,
                    job->id,
                    (int)job->pgid,
                    (int)job->stopped,
                    (int)job->running,
                    job->pid_count);
        }

#if defined(PSCAL_TARGET_IOS)
        if (current_sid > 0 && job && job->pgid > 0) {
            int job_sid = vprocGetSid((int)job->pgid);
            if (job_sid > 0 && job_sid != current_sid) {
                shellRemoveJobAt(i);
                reaped++;
                continue;
            }
        }
        int stored_id = vprocGetJobId(job->pgid);
        if (stored_id <= 0 && job->pid_count > 0) {
            stored_id = vprocGetJobId(job->pids[0]);
        }
        if (stored_id > 0 && !shellNumbersItsOwnJobs()) {
            job->id = (size_t)stored_id;
        }
#endif

        if (!job->pids || job->pid_count == 0) {
            shellRemoveJobAt(i);
            reaped++;
            continue;
        }

        for (size_t j = 0; j < job->pid_count; ++j) {
            pid_t pid = job->pids[j];
            if (pid <= 0) {
                continue;
            }
            if (prompt_dbg) {
                fprintf(stderr, "[jobs] waitpid pid=%d opts=WNOHANG|WUNTRACED|WCONTINUED\n", (int)pid);
            }
            int status = 0;
            pid_t res = vprocWaitPidShim(pid, &status, WNOHANG | WUNTRACED | WCONTINUED);
            if (prompt_dbg) {
                fprintf(stderr, "[jobs] waitpid pid=%d -> res=%d errno=%d status=%d\n",
                        (int)pid, (int)res, errno, status);
            }
            if (res == 0) {
                job_active = true;
                continue;
            }
            if (res < 0) {
                if (errno == EINTR) {
                    job_active = true;
                    continue;
                }
                if (errno == ECHILD) {
                    /* Synthetic tasks may not be parented to the shell; treat as still active. */
                    job_active = true;
                    continue;
                }
                job->pids[j] = -1;
                continue;
            }
            if (WIFSTOPPED(status)) {
                shellJobHasStopped(job, WSTOPSIG(status));
                job_active = true;
            } else if (WIFCONTINUED(status)) {
                shellJobMarkRunning(job);
                job_active = true;
            } else {
                /* A job gives what its last command gave, whichever ended last. */
                if (j + 1 == job->pid_count) {
                    job->last_status = shellStatusFromWait(status);
                    job->term_signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
                }
                job->pids[j] = -1;
            }
        }

        if (!job->stopped) {
            for (size_t j = 0; j < job->pid_count; ++j) {
                if (job->pids[j] > 0) {
                    job_active = true;
                    job->running = true;
                    break;
                }
            }
        }

        bool all_done = true;
        for (size_t j = 0; j < job->pid_count; ++j) {
            if (job->pids[j] > 0) {
                all_done = false;
                break;
            }
        }

        if (all_done) {
            /* Its status is for `wait`. A job finishing is no command the script ran, so
             * it leaves $? and set -e alone. */
            shellRememberFinishedJob(job, false);
            shellRemoveJobAt(i);
            reaped++;
            continue;
        }

        if (!job_active && !job->stopped) {
            job->running = true;
        }

        ++i;
    }
    if (prompt_dbg) {
        fprintf(stderr, "[jobs] collect end reaped=%d count=%zu\n", reaped, gShellJobCount);
    }
#if defined(PSCAL_TARGET_IOS)
    if (dbg) {
        fprintf(stderr, "[jobs-ios] table after collect count=%zu\n", gShellJobCount);
        for (size_t i = 0; i < gShellJobCount; ++i) {
            ShellJob *job = &gShellJobs[i];
            fprintf(stderr, "[jobs-ios]   job id=%zu pgid=%d running=%d stopped=%d pid_count=%zu command='%s'\n",
                    job->id,
                    (int)job->pgid,
                    (int)job->running,
                    (int)job->stopped,
                    job->pid_count,
                    job->command ? job->command : "");
            for (size_t j = 0; j < job->pid_count; ++j) {
                fprintf(stderr, "[jobs-ios]     pid[%zu]=%d\n", j, (int)job->pids[j]);
            }
        }
    }
#endif
    return reaped;
}

/* What `jobs` lists: the table, and what has ended and not been reported. A job spec can also name
 * one `wait` has used, until the next fork or `jobs`. */
typedef struct {
    size_t id;
    ShellJob *job;
    ShellFinishedJob *ended;
} ShellJobRow;

static int shellJobRowCompare(const void *left, const void *right) {
    size_t lhs = ((const ShellJobRow *)left)->id;
    size_t rhs = ((const ShellJobRow *)right)->id;
    return lhs < rhs ? -1 : (lhs > rhs ? 1 : 0);
}

/* By number. The caller frees them. */
static size_t shellJobRows(ShellJobRow **out, bool nameable) {
    *out = NULL;
    ShellRuntimeState *ctx = shellGetContext();
    size_t capacity = gShellJobCount + (ctx ? ctx->finished_job_count : 0);
    ShellJobRow *rows = capacity > 0 ? (ShellJobRow *)calloc(capacity, sizeof(ShellJobRow)) : NULL;
    if (!rows) {
        return 0;
    }
    size_t count = 0;
    for (size_t i = 0; i < gShellJobCount; ++i) {
        if (!gShellJobs[i].disowned) {
            rows[count].id = gShellJobs[i].id;
            rows[count++].job = &gShellJobs[i];
        }
    }
    for (size_t i = 0; ctx && i < ctx->finished_job_count; ++i) {
        ShellFinishedJob *entry = &ctx->finished_jobs[i];
        if (entry->has_id && (nameable || !entry->reported)) {
            rows[count].id = entry->id;
            rows[count++].ended = entry;
        }
    }
    qsort(rows, count, sizeof(ShellJobRow), shellJobRowCompare);
    *out = rows;
    return count;
}

/* +: the newest stopped job, or else the newest. -: the next by the same order. */
static void shellJobRowMarks(const ShellJobRow *rows, size_t count, size_t *current, size_t *previous) {
    *current = SIZE_MAX;
    *previous = SIZE_MAX;
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = count; i > 0; --i) {
            bool stopped = rows[i - 1].job && rows[i - 1].job->stopped;
            if ((pass == 0 && !stopped) || (pass == 1 && stopped)) {
                continue;
            }
            if (*current == SIZE_MAX) {
                *current = i - 1;
            } else if (*previous == SIZE_MAX) {
                *previous = i - 1;
            }
        }
    }
}

static const char *shellJobRowText(const ShellJobRow *row) {
    const char *text = row->ended ? row->ended->text : (row->job->text ? row->job->text : row->job->command);
    return text ? text : "";
}

static pid_t shellJobRowPid(const ShellJobRow *row) {
    if (row->ended) {
        return row->ended->first_pid;
    }
    return row->job->first_pid > 0 ? row->job->first_pid : row->job->last_pid;
}

/* [1]+  Running                 sleep 9 &
 * The width is the one bash has on Linux: on macOS 5.3 pads further. */
static void shellJobRowPrint(int fd, const ShellJobRow *row, char marker, bool with_pid) {
    char state[64];
    if (row->job) {
        snprintf(state, sizeof(state), "%s", row->job->stopped ? "Stopped" : "Running");
    } else if (row->ended->term_signal > 0) {
        snprintf(state, sizeof(state), "%s", strsignal(row->ended->term_signal));
    } else if (row->ended->status == 0) {
        snprintf(state, sizeof(state), "Done");
    } else {
        snprintf(state, sizeof(state), "Exit %d", row->ended->status);
    }
    const char *suffix = row->job && !row->job->stopped ? " &" : "";
    if (with_pid) {
        shellFdPrintf(fd, "[%zu]%c %5ld %-24s%s%s\n", row->id, marker, (long)shellJobRowPid(row), state,
                      shellJobRowText(row), suffix);
    } else {
        shellFdPrintf(fd, "[%zu]%c  %-24s%s%s\n", row->id, marker, state, shellJobRowText(row), suffix);
    }
}

typedef enum {
    SHELL_JOB_SPEC_NONE,
    SHELL_JOB_SPEC_FOUND,
    SHELL_JOB_SPEC_AMBIGUOUS
} ShellJobSpecResult;

/* What follows the % in a job spec. `%` and `%+` are the current job, `%-` the previous, or the
 * current when there is only one. A number is that job, `%?text` one whose text holds it and
 * `%text` one whose text starts with it. */
static ShellJobSpecResult shellJobSpecFindIn(const ShellJobRow *rows, size_t count, const char *spec, size_t *out) {
    size_t current = SIZE_MAX;
    size_t previous = SIZE_MAX;
    shellJobRowMarks(rows, count, &current, &previous);
    if (count == 0) {
        return SHELL_JOB_SPEC_NONE;
    }
    if (!*spec || strcmp(spec, "%") == 0 || strcmp(spec, "+") == 0) {
        *out = current;
        return SHELL_JOB_SPEC_FOUND;
    }
    if (*spec == '-') {
        *out = previous != SIZE_MAX ? previous : current;
        return SHELL_JOB_SPEC_FOUND;
    }
    const char *digit = spec;
    while (isdigit((unsigned char)*digit)) {
        digit++;
    }
    if (!*digit) {
        size_t number = (size_t)strtoul(spec, NULL, 10);
        for (size_t i = 0; i < count; ++i) {
            if (rows[i].id == number) {
                *out = i;
                return SHELL_JOB_SPEC_FOUND;
            }
        }
        return SHELL_JOB_SPEC_NONE;
    }
    bool anywhere = *spec == '?';
    const char *wanted = anywhere ? spec + 1 : spec;
    size_t matches = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *text = shellJobRowText(&rows[i]);
        if (anywhere ? strstr(text, wanted) != NULL : strncmp(text, wanted, strlen(wanted)) == 0) {
            *out = i;
            matches++;
        }
    }
    return matches == 0 ? SHELL_JOB_SPEC_NONE : (matches == 1 ? SHELL_JOB_SPEC_FOUND : SHELL_JOB_SPEC_AMBIGUOUS);
}

static ShellJobSpecResult shellJobSpecFind(const char *spec, ShellJobRow *out) {
    ShellJobRow *rows = NULL;
    size_t count = shellJobRows(&rows, true);
    size_t index = 0;
    ShellJobSpecResult result = shellJobSpecFindIn(rows, count, spec, &index);
    if (result == SHELL_JOB_SPEC_FOUND) {
        *out = rows[index];
    }
    free(rows);
    return result;
}

static char shellJobMark(const ShellJob *job) {
    ShellJobRow *rows = NULL;
    size_t count = shellJobRows(&rows, false);
    size_t current = SIZE_MAX;
    size_t previous = SIZE_MAX;
    shellJobRowMarks(rows, count, &current, &previous);
    char mark = ' ';
    if (current < count && rows[current].job == job) {
        mark = '+';
    } else if (previous < count && rows[previous].job == job) {
        mark = '-';
    }
    free(rows);
    return mark;
}

/* The shell that is typed into, and none that it or a script made. */
static bool shellIsAtItsPrompt(void) {
    return shellRuntimeIsInteractive() && !gShellRuntime.in_subshell && !gShellCommandSubFrame && !gShellScriptName;
}

/* What was in front has stopped. bash says so at once, and in a script not at all. */
static void shellFrontJobHasStopped(ShellJob *job) {
    if (!job || !shellIsAtItsPrompt()) {
        return;
    }
#if defined(PSCAL_TARGET_IOS)
    /* The terminal does not show the key there. */
    shellFdPrintf(STDERR_FILENO, "%s\n", job->stop_signal == SIGTSTP ? "^Z" : "");
#else
    shellFdPrintf(STDERR_FILENO, "\n");
#endif
    const ShellJobRow row = { .id = job->id, .job = job };
    shellJobRowPrint(STDERR_FILENO, &row, shellJobMark(job), false);
    job->notified = true;
}

/* A prompt is about to print, and bash reports there what has ended, or stopped in the background. What `kill` just
 * ended it has not heard of yet, so that waits for the prompt after. */
void shellRuntimeJobsBeforePrompt(void) {
    shellCollectJobs();
    ShellJobRow *rows = NULL;
    size_t count = shellJobRows(&rows, false);
    size_t current = SIZE_MAX;
    size_t previous = SIZE_MAX;
    shellJobRowMarks(rows, count, &current, &previous);
    for (size_t i = 0; i < count; ++i) {
        ShellJob *job = rows[i].job;
        if (job ? job->stopped && !job->notified : !rows[i].ended->killed_now) {
            shellJobRowPrint(STDERR_FILENO, &rows[i], i == current ? '+' : (i == previous ? '-' : ' '), false);
            if (job) {
                job->notified = true;
            }
        }
    }
    free(rows);
    ShellRuntimeState *ctx = shellGetContext();
    for (size_t i = 0; ctx && i < ctx->finished_job_count; ++i) {
        ShellFinishedJob *entry = &ctx->finished_jobs[i];
        if (entry->killed_now) {
            entry->killed_now = false;
        } else {
            shellFinishedJobReported(entry);
        }
    }
    for (size_t i = 0; i < gShellJobCount; ++i) {
        gShellJobs[i].killed_now = false;
    }
}

#if defined(PSCAL_TARGET_IOS)
static size_t shellJobVisibleCount(void) {
    size_t count = 0;
    for (size_t i = 0; i < gShellJobCount; ++i) {
        ShellJob *job = &gShellJobs[i];
        if (!job->disowned) {
            ++count;
        }
    }
    return count;
}
#endif

static bool shellJobFindVisibleIndex(size_t visible_number, size_t *out_index) {
    if (!out_index || visible_number == 0) {
        return false;
    }
    bool dbg = SHELL_KILL_DEBUG();
    size_t ordinal = 0;
    for (size_t i = 0; i < gShellJobCount; ++i) {
        ShellJob *job = &gShellJobs[i];
        if (job->disowned) {
            continue;
        }
        ++ordinal;
        if (dbg) {
            fprintf(stderr, "[jobs-ios] vis=%zu ordinal=%zu id=%zu pgid=%d running=%d stopped=%d\n",
                    visible_number, ordinal, job->id, (int)job->pgid,
                    (int)job->running, (int)job->stopped);
        }
        if (job->id == visible_number || ordinal == visible_number) {
            *out_index = i;
            return true;
        }
    }
    return false;
}

static bool shellFindJobIndexByPid(pid_t pid, size_t *out_index) {
    if (!out_index || pid <= 0) {
        return false;
    }
    for (size_t i = 0; i < gShellJobCount; ++i) {
        ShellJob *job = &gShellJobs[i];
        if (!job->pids || job->pid_count == 0) {
            continue;
        }
        for (size_t j = 0; j < job->pid_count; ++j) {
            if (job->pids[j] == pid) {
                *out_index = i;
                return true;
            }
        }
    }
    return false;
}

/* %spec, with what bash says for each way it can fail. */
static bool shellJobSpecResolve(VM *vm, const char *name, const char *spec, ShellJobRow *out) {
    ShellJobSpecResult result = shellJobSpecFind(spec[0] == '%' ? spec + 1 : spec, out);
    if (result == SHELL_JOB_SPEC_FOUND) {
        return true;
    }
    if (result == SHELL_JOB_SPEC_AMBIGUOUS) {
        const char *text = spec[0] == '%' ? spec + 1 : spec;
        runtimeError(vm, "%s: %s: ambiguous job spec", name, text[0] == '?' ? text + 1 : text);
    }
    runtimeError(vm, "%s: %s: no such job", name, spec);
    return false;
}

static bool shellParseJobSpecifier(VM *vm, const char *name, Value spec, size_t *out_index) {
    if (VALUE_TYPE(spec) == TYPE_STRING && AS_STRING(spec)) {
        const char *text = AS_STRING(spec);
        if (text[0] == '%') {
            ShellJobRow row;
            if (!shellJobSpecResolve(vm, name, text, &row)) {
                return false;
            }
            if (!row.job) {
                runtimeError(vm, "%s: job has terminated", name);
                return false;
            }
            *out_index = (size_t)(row.job - gShellJobs);
            return true;
        }
        if (*text == '\0') {
            runtimeError(vm, "%s: invalid job spec", name);
            return false;
        }
        char *end = NULL;
        long index = strtol(text, &end, 10);
        if (*end != '\0' || index <= 0) {
            runtimeError(vm, "%s: %s: no such job", name, AS_STRING(spec));
            return false;
        }
        size_t pid_index = 0;
        if (shellFindJobIndexByPid((pid_t)index, &pid_index)) {
            *out_index = pid_index;
            return true;
        }
        if (!shellJobFindVisibleIndex((size_t)index, out_index)) {
            runtimeError(vm, "%s: %s: no such job", name, AS_STRING(spec));
            return false;
        }
        return true;
    }

    if (IS_INTLIKE(spec)) {
        long index = (long)AS_INTEGER(spec);
        if (index <= 0) {
            runtimeError(vm, "%s: invalid job index", name);
            return false;
        }
        size_t pid_index = 0;
        if (shellFindJobIndexByPid((pid_t)index, &pid_index)) {
            *out_index = pid_index;
            return true;
        }
        if (shellJobFindVisibleIndex((size_t)index, out_index)) {
            return true;
        }
        runtimeError(vm, "%s: invalid job index", name);
        return false;
    }

    runtimeError(vm, "%s: job spec must be a string or integer", name);
    return false;
}

static bool shellResolveJobIndex(VM *vm, const char *name, int arg_count, Value *args, size_t *out_index) {
#if defined(PSCAL_TARGET_IOS)
    if (shellJobVisibleCount() == 0) {
        /* If jobs were not registered, try to mirror from vproc snapshots. */
        shellCollectJobs();
    }
#endif
    if (arg_count == 0) {
        ShellJobRow row;
        if (shellJobSpecFind("", &row) != SHELL_JOB_SPEC_FOUND) {
            runtimeError(vm, "%s: current: no such job", name);
            return false;
        }
        if (!row.job) {
            runtimeError(vm, "%s: job has terminated", name);
            return false;
        }
        *out_index = (size_t)(row.job - gShellJobs);
        return true;
    }
    if (arg_count > 1) {
        runtimeError(vm, "%s: too many arguments", name);
        return false;
    }

    if (shellParseJobSpecifier(vm, name, args[0], out_index)) {
        return true;
    }
#if defined(PSCAL_TARGET_IOS)
    /* One more attempt after refreshing vproc snapshot. */
    shellCollectJobs();
    return shellParseJobSpecifier(vm, name, args[0], out_index);
#else
    return false;
#endif
}

/* Every command comes with a `key=value;key=value` string, so it is read where it lies. */
typedef struct {
    const char *key;
    size_t key_len;
    const char *value;
    size_t value_len;
} ShellMetaField;

static bool shellMetaNextField(const char **cursor, ShellMetaField *field) {
    const char *at = *cursor;
    while (*at) {
        const char *end = at;
        const char *eq = NULL;
        while (*end && *end != ';') {
            if (*end == '=' && !eq) {
                eq = end;
            }
            end++;
        }
        *cursor = *end ? end + 1 : end;
        if (eq) {
            field->key = at;
            field->key_len = (size_t)(eq - at);
            field->value = eq + 1;
            field->value_len = (size_t)(end - (eq + 1));
            return true;
        }
        at = *cursor;
    }
    return false;
}

static inline bool shellMetaKeyIs(const ShellMetaField *field, const char *key) {
    size_t len = strlen(key);
    return field->key_len == len && memcmp(field->key, key, len) == 0;
}

static void shellMetaBool(const ShellMetaField *field, bool *out_flag) {
    if (field->value_len == 1 && (field->value[0] == '0' || field->value[0] == '1')) {
        *out_flag = field->value[0] == '1';
        return;
    }
    char text[16];
    if (field->value_len < sizeof(text)) {
        memcpy(text, field->value, field->value_len);
        text[field->value_len] = '\0';
        shellParseBool(text, out_flag);
    }
}

/* atoi for what the compiler writes, and atoi itself for anything else. */
static int shellMetaInt(const ShellMetaField *field) {
    size_t start = field->value_len > 0 && field->value[0] == '-' ? 1 : 0;
    size_t digits = field->value_len - start;
    if (digits == 0 || digits > 9) {
        return atoi(field->value);
    }
    int number = 0;
    for (size_t i = start; i < field->value_len; ++i) {
        char c = field->value[i];
        if (c < '0' || c > '9') {
            return atoi(field->value);
        }
        number = number * 10 + (c - '0');
    }
    return start ? -number : number;
}

static void shellParseMetadata(const char *meta, ShellCommand *cmd) {
    if (!meta || !cmd) {
        return;
    }
    const char *cursor = meta;
    ShellMetaField field;
    while (shellMetaNextField(&cursor, &field)) {
        if (shellMetaKeyIs(&field, "bg")) {
            shellMetaBool(&field, &cmd->background);
        } else if (shellMetaKeyIs(&field, "pipe")) {
            cmd->pipeline_index = shellMetaInt(&field);
        } else if (shellMetaKeyIs(&field, "head")) {
            shellMetaBool(&field, &cmd->is_pipeline_head);
        } else if (shellMetaKeyIs(&field, "tail")) {
            shellMetaBool(&field, &cmd->is_pipeline_tail);
        } else if (shellMetaKeyIs(&field, "line")) {
            cmd->line = shellMetaInt(&field);
        } else if (shellMetaKeyIs(&field, "col")) {
            cmd->column = shellMetaInt(&field);
        } else if (shellMetaKeyIs(&field, "simple")) {
            shellMetaBool(&field, &cmd->body_is_job);
        } else if (shellMetaKeyIs(&field, "sub")) {
            shellMetaBool(&field, &cmd->is_subshell);
        } else if (shellMetaKeyIs(&field, "job")) {
            shellMetaBool(&field, &cmd->job_tail);
        } else if (shellMetaKeyIs(&field, "jobnull")) {
            shellMetaBool(&field, &cmd->job_stdin_null);
        } else if (shellMetaKeyIs(&field, "cat")) {
            shellMetaBool(&field, &cmd->prints_input);
        }
    }
}

static bool shellWordTextHasQuotes(const char *text) {
    return strchr(text, SHELL_QUOTE_MARK_SINGLE) || strchr(text, SHELL_QUOTE_MARK_DOUBLE);
}

/* One word's fields: brace expansion, the expansions, splitting and globbing. */
static bool shellExpandWordFields(const char *text,
                                  uint8_t flags,
                                  const char *meta,
                                  size_t meta_len,
                                  bool allow_braces,
                                  ShellStringArray *out) {
    if (allow_braces) {
        ShellStringArray pieces = (ShellStringArray){0};
        if (shellBraceExpandWord(text, &pieces)) {
            bool ok = true;
            for (size_t i = 0; i < pieces.count && ok; ++i) {
                ok = shellExpandWordFields(pieces.items[i], flags, NULL, 0, false, out);
            }
            shellStringArrayFree(&pieces);
            return ok;
        }
    }
    bool *quoted_map = NULL;
    size_t quoted_len = 0;
    bool zero_array = false;
    bool *literal_map = NULL;
    /* With no $ or ` nothing in the word can have come from a split-able expansion. */
    bool splittable = strpbrk(text, "$`") != NULL;
    char *expanded = shellExpandWordEx(text, flags, meta, meta_len, &quoted_map, &quoted_len, &zero_array,
                                       splittable ? &literal_map : NULL);
    if (!expanded) {
        return false;
    }
    bool marked = !quoted_map || shellMarkQuotedGlobChars(&expanded, &quoted_map, &quoted_len, literal_map);
    free(literal_map);
    if (!marked) {
        free(expanded);
        free(quoted_map);
        return false;
    }
    char **fields = NULL;
    size_t field_count = 0;
    uint8_t split_flags = (splittable || !expanded[0]) ? flags : (uint8_t)(flags | SHELL_WORD_FLAG_DOUBLE_QUOTED);
    bool split = shellSplitExpandedWord(expanded, split_flags, quoted_map, quoted_len, zero_array, &fields, &field_count);
    /* a=("" x): quotes make a field even with nothing in them. */
    if (split && field_count == 0 && !zero_array && !expanded[0] && shellWordTextHasQuotes(text)) {
        fields = (char **)calloc(1, sizeof(char *));
        if (fields) {
            fields[0] = strdup("");
            field_count = 1;
        }
    }
    free(expanded);
    free(quoted_map);
    if (!split) {
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < field_count; ++i) {
        char *field = fields[i];
        fields[i] = NULL;
        if (!field) {
            continue;
        }
        if (!ok) {
            free(field);
            continue;
        }
        bool appended = false;
        bool extglob = shellWordHasExtglob(text, field);
        if (!gShellRuntime.noglob_enabled && shellWordShouldGlob(flags, field, extglob) &&
            shellFieldIsGlobPattern(field, extglob)) {
            char **glob_matches = NULL;
            size_t glob_count = 0;
            char *glob_pattern = shellGlobPatternFromField(field, extglob);
            int glob_status = glob_pattern ? shellExpandGlobWithOptions(glob_pattern, &glob_matches, &glob_count)
                                           : GLOB_NOSPACE;
            free(glob_pattern);
            if (glob_status == 0) {
                for (size_t g = 0; g < glob_count; ++g) {
                    char *match = glob_matches[g];
                    glob_matches[g] = NULL;
                    if (!ok || !match || !shellStringArrayAppend(out, match)) {
                        free(match);
                        ok = false;
                    }
                }
                free(glob_matches);
                appended = true;
            } else if (glob_status == GLOB_NOMATCH && shellShoptOptionEnabled("failglob")) {
                shellStripGlobMarks(field);
                shellReportRecoverableError(gShellCurrentVm, true, "no match: %s", field);
                shellExpansionFail();
                appended = true;
            } else if (glob_status == GLOB_NOMATCH && shellShoptOptionEnabled("nullglob")) {
                appended = true;
            } else if (glob_status != GLOB_NOMATCH) {
                fprintf(stderr, "exsh: glob failed for '%s'\n", field);
            }
        }
        if (appended) {
            free(field);
        } else {
            shellStripGlobMarks(field);
            if (!shellStringArrayAppend(out, field)) {
                free(field);
                ok = false;
            }
        }
    }
    free(fields);
    return ok;
}

/* The `]` that closes a subscript whose text starts at i, or len. */
static size_t shellSubscriptClose(const char *text, size_t len, size_t i) {
    bool in_single = false;
    bool in_double = false;
    int depth = 1;
    while (i < len) {
        if (!in_single && !in_double) {
            if (text[i] == ']' && --depth == 0) {
                return i;
            }
            depth += text[i] == '[' ? 1 : 0;
        }
        i = shellBraceSkip(text, len, i, &in_single, &in_double);
    }
    return len;
}

/* NAME[SUBSCRIPT]=VALUE, or [SUBSCRIPT]=VALUE in a literal, as written. */
typedef struct {
    const char *subscript;
    size_t subscript_len;
    const char *value; /* from its `=` on */
    size_t value_len;
    bool append;
} ShellElementWord;

/* open is where its `[` would be. */
static bool shellSplitElementWord(const char *text, size_t len, size_t open, ShellElementWord *word) {
    if (open >= len || text[open] != '[') {
        return false;
    }
    size_t close = shellSubscriptClose(text, len, open + 1);
    size_t eq = close + 1;
    word->append = eq < len && text[eq] == '+';
    eq += word->append ? 1 : 0;
    if (eq >= len || text[eq] != '=') {
        return false;
    }
    word->subscript = text + open + 1;
    word->subscript_len = close - open - 1;
    word->value = text + eq;
    word->value_len = len - eq;
    return true;
}

/* A subscript or a value, expanded and not split. It starts with the `[` or the `=` in front of it: `~` counts behind
 * the one and not behind the other. */
static char *shellExpandAssignmentPart(const char *from, size_t len) {
    char *copy = strndup(from, len);
    char *expanded = copy ? shellExpandWhole(copy, *from == '=' ? SHELL_WORD_FLAG_ASSIGNMENT : 0, NULL, 0, NULL, NULL) : NULL;
    free(copy);
    if (expanded) {
        memmove(expanded, expanded + 1, strlen(expanded));
    }
    return expanded;
}

/* A word as set -x shows it: in quotes if the shell would read it as anything else. */
static char *shellTraceQuote(const char *word) {
    if (*word && *word != '~' && *word != '#' && !strpbrk(word, " \t\n'\"\\|&;()<>!{}*[]?^$`") && !strstr(word, "=~") &&
        !strstr(word, ":~")) {
        const char *cursor = word;
        while (*cursor && !iscntrl((unsigned char)*cursor)) {
            cursor++;
        }
        return *cursor ? shellParamQuote(word) : strdup(word);
    }
    char *quoted = NULL;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferAppendChar(&quoted, &length, &capacity, '\'');
    for (const char *cursor = word; *cursor; ++cursor) {
        if (*cursor == '\'') {
            shellBufferAppendString(&quoted, &length, &capacity, "'\\''");
        } else {
            shellBufferAppendChar(&quoted, &length, &capacity, *cursor);
        }
    }
    shellBufferAppendChar(&quoted, &length, &capacity, '\'');
    return quoted;
}

/* A piece of a word for a message. Its quotes are marks by now. */
static char *shellWordAsWritten(const char *text, size_t len) {
    char *out = (char *)malloc(len + 1);
    size_t used = 0;
    for (size_t i = 0; out && i < len; ++i) {
        char c = text[i];
        if (c == SHELL_QUOTE_MARK_BYTE && i + 1 < len) {
            c = text[++i];
        } else if (c == SHELL_QUOTE_MARK_SINGLE) {
            c = '\'';
        } else if (c == SHELL_QUOTE_MARK_DOUBLE) {
            c = '"';
        }
        out[used++] = c;
    }
    if (out) {
        out[used] = '\0';
    }
    return out;
}

static char *decodeHexString(const char *hex, size_t *out_len);

/* A word of a command as it was typed, but for the quotes that didn't need to be there. */
static void shellTextAddTypedWord(ShellText *out, const char *spec) {
    const char *text = spec;
    (void)shellDecodeWordSpec(spec, &text, NULL, NULL, NULL);
    bool in_double = false;
    bool escapes = false; /* single quotes in double ones stand for backslashes */
    for (const char *at = text; *at; ++at) {
        if (*at == SHELL_QUOTE_MARK_SINGLE && in_double) {
            escapes = !escapes;
        } else if (*at == SHELL_QUOTE_MARK_SINGLE) {
            shellTextAdd(out, "'");
        } else if (*at == SHELL_QUOTE_MARK_DOUBLE) {
            shellTextAdd(out, "\"");
            in_double = !in_double;
        } else {
            if (*at == SHELL_QUOTE_MARK_BYTE && at[1]) {
                at++;
                shellTextAdd(out, !in_double || (!escapes && strchr("$`\"\\", *at)) ? "\\" : "");
            }
            shellTextAdd(out, escapes ? "\\" : "");
            shellTextAddSlice(out, at, 1);
        }
    }
}

/* `2> file`, from what the compiler made of it. */
static void shellTextAddTypedRedirection(ShellText *out, const char *spec) {
    char *copy = strdup(spec + strlen("redir:"));
    const char *fd = "";
    const char *type = "";
    const char *word = "";
    const char *body = "";
    char *save = NULL;
    for (char *field = copy ? strtok_r(copy, ";", &save) : NULL; field; field = strtok_r(NULL, ";", &save)) {
        char *value = strchr(field, '=');
        if (!value) {
            continue;
        }
        *value++ = '\0';
        fd = strcmp(field, "fd") == 0 ? value : fd;
        type = strcmp(field, "type") == 0 ? value : type;
        word = strcmp(field, "word") == 0 ? value : word;
        body = strcmp(field, "here") == 0 ? value : body;
    }
    const bool duplicates = strcmp(type, ">&") == 0 || strcmp(type, "<&") == 0;
    const bool here_document = strcmp(type, "<<") == 0;
    shellTextAdd(out, *fd ? fd : !duplicates ? "" : *type == '>' ? "1" : "0");
    shellTextAdd(out, type);
    shellTextAdd(out, duplicates || here_document ? "" : " ");
    char *target = decodeHexString(word, NULL);
    shellTextAddTypedWord(out, target ? target : "");
    if (here_document) {
        char *text = decodeHexString(body, NULL);
        shellTextAdd(out, "\n");
        shellTextAdd(out, text ? text : "");
        shellTextAddTypedWord(out, target ? target : "");
        shellTextAdd(out, "\n");
        free(text);
    }
    free(target);
    free(copy);
}

/* A simple command from the arguments of its call, of which the first says where it stands. */
static char *shellCommandTextOf(const Value *args, int count) {
    ShellText out = {0};
    shellTextAdd(&out, "");
    for (int i = 1; i < count; ++i) {
        const char *spec = VALUE_TYPE(args[i]) == TYPE_STRING && AS_STRING(args[i]) ? AS_STRING(args[i]) : "";
        shellTextAdd(&out, i > 1 ? " " : "");
        if (strncmp(spec, "redir:", 6) == 0) {
            shellTextAddTypedRedirection(&out, spec);
        } else {
            shellTextAddTypedWord(&out, spec);
        }
    }
    return out.text;
}

/* What += makes of a value: the sum for declare -i, else the one text behind the other. */
static char *shellAppendedValue(const char *name, const char *old_value, const char *value, const char *builtin_name) {
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    if (shellVariableHasAttribute(name, SHELL_VAR_ATTR_INTEGER)) {
        long long old_number = 0;
        long long number = 0;
        if (shellArithmeticEvaluateText(old_value, 0, &old_number, builtin_name) &&
            shellArithmeticEvaluateText(value, 0, &number, builtin_name)) {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%lld", (long long)((unsigned long long)old_number + (unsigned long long)number));
            return strdup(buffer);
        }
        shellArithmeticExpansionFail();
    } else {
        shellBufferAppendString(&out, &length, &capacity, old_value);
        shellBufferAppendString(&out, &length, &capacity, value);
    }
    return out ? out : strdup("");
}

/* The key an assignment goes to: text for an associative array, else the index its arithmetic gives. With no such
 * place or wrong arithmetic the rest of the line goes, as under bash, and this gives NULL. */
static char *shellAssignmentKey(const char *name, const char *subscript, const char *written) {
    const ShellArrayVariable *var = shellArrayRegistryFindConst(name);
    char *key = NULL;
    if (shellArrayIsKeyed(var)) {
        key = *subscript ? strdup(subscript) : NULL;
    } else if (*written && strcmp(written, "@") != 0 && strcmp(written, "*") != 0) {
        long long index = 0;
        if (!shellArithmeticEvaluateText(subscript, 0, &index, "")) {
            shellArithmeticExpansionFail();
            return NULL;
        }
        bool is_set = var != NULL;
        if (index < 0 && !var) {
            free(shellLookupParameterValueInternal(name, strlen(name), &is_set));
        }
        key = shellIndexKey(index, var ? shellArrayEnd(var) : is_set ? 1 : 0);
    }
    if (!key) {
        shellReportRecoverableError(gShellCurrentVm, true, "%s[%s]: bad array subscript", name, written);
        shellArithmeticExpansionFail();
    }
    return key;
}

/* NAME[SUBSCRIPT]+=VALUE, as set -x shows it. No subscript is NULL. */
static char *shellTracedAssignment(const char *name, const char *subscript, bool append, const char *value) {
    char *quoted = *value ? shellTraceQuote(value) : NULL;
    char *shown = NULL;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferAppendString(&shown, &length, &capacity, name);
    if (subscript) {
        shellBufferAppendChar(&shown, &length, &capacity, '[');
        shellBufferAppendString(&shown, &length, &capacity, subscript);
        shellBufferAppendChar(&shown, &length, &capacity, ']');
    }
    shellBufferAppendString(&shown, &length, &capacity, append ? "+=" : "=");
    shellBufferAppendString(&shown, &length, &capacity, quoted ? quoted : "");
    free(quoted);
    return shown;
}

/* a[i + 1]=x, a[$k]+=y. The value comes first, and then the subscript, once. False only without memory. */
static bool shellAddElementAssignment(ShellCommand *cmd, const char *text, size_t name_len, const ShellElementWord *word) {
    char *name = strndup(text, name_len);
    char *written = shellWordAsWritten(word->subscript, word->subscript_len);
    char *value = NULL;
    char *subscript = NULL;
    char *key = NULL;
    bool ok = name && written;
    if (ok && cmd->argc > 0) {
        /* A command's environment has no elements. */
        shellReportRecoverableError(gShellCurrentVm, true, "`%s[%s]': not a valid identifier", name, written);
    } else if (ok && word->value_len > 1 && word->value[1] == '(') {
        shellReportRecoverableError(gShellCurrentVm, true, "%s[%s]: cannot assign list to array member", name, written);
        shellArithmeticExpansionFail();
    } else if (ok) {
        value = shellExpandAssignmentPart(word->value, word->value_len);
        if (value && !gShellExpansionFailed) {
            subscript = shellExpandAssignmentPart(word->subscript - 1, word->subscript_len + 1);
        }
        if (subscript && !gShellExpansionFailed) {
            key = shellAssignmentKey(name, subscript, written);
        }
        ok = gShellExpansionFailed || key;
    }
    char *added = key && word->append && gShellRuntime.xtrace_enabled ? strdup(value) : NULL;
    if (key && word->append) {
        char *old_value = shellElementValue(name, name_len, key);
        char *joined = shellAppendedValue(name, old_value ? old_value : "", value, "");
        free(old_value);
        free(value);
        value = joined;
        ok = value != NULL;
    }
    if (ok && key && !gShellExpansionFailed) {
        char *entry_text = NULL;
        size_t length = 0;
        size_t capacity = 0;
        shellBufferAppendString(&entry_text, &length, &capacity, name);
        shellBufferAppendChar(&entry_text, &length, &capacity, '[');
        shellBufferAppendString(&entry_text, &length, &capacity, key);
        shellBufferAppendString(&entry_text, &length, &capacity, "]=");
        shellBufferAppendString(&entry_text, &length, &capacity, value);
        ok = entry_text && shellCommandAppendAssignmentOwned(cmd, entry_text, false);
        if (ok) {
            ShellAssignmentEntry *entry = &cmd->assignments[cmd->assignment_count - 1];
            entry->is_element = true;
            entry->key_len = strlen(key);
            if (gShellRuntime.xtrace_enabled) {
                entry->shown = shellTracedAssignment(name, written, word->append, added ? added : value);
            }
        }
    }
    free(added);
    free(name);
    free(written);
    free(value);
    free(subscript);
    free(key);
    return ok;
}

/* What a literal is put together in: under keys for declare -A, else in the order of the indices. */
typedef struct {
    bool keyed;
    char **keys;
    long long *indices;
    char **values;
    size_t count;
    size_t capacity;
    ShellKeyIndex index;
} ShellLiteralArray;

static void shellLiteralFree(ShellLiteralArray *array) {
    for (size_t i = 0; i < array->count; ++i) {
        free(array->keys[i]);
        free(array->values[i]);
    }
    shellKeyIndexDrop(&array->index);
    free(array->keys);
    free(array->indices);
    free(array->values);
}

/* Where a key or an index is, or where it would go. */
static size_t shellLiteralFind(ShellLiteralArray *array, const char *key, long long index, bool *found) {
    size_t at = 0;
    if (array->keyed) {
        at = shellKeyFind(&array->index, array->keys, array->count, key);
        *found = at < array->count;
        return at;
    }
    at = array->count;
    while (at > 0 && array->indices[at - 1] >= index) {
        at--;
    }
    *found = at < array->count && array->indices[at] == index;
    return at;
}

/* Takes both texts. What is there under that key or index gets the new value. */
static bool shellLiteralPut(ShellLiteralArray *array, char *key, long long index, char *value) {
    bool found = false;
    bool ok = value && (key || !array->keyed);
    size_t at = ok ? shellLiteralFind(array, key, index, &found) : 0;
    if (ok && found) {
        free(key);
        free(array->values[at]);
        array->values[at] = value;
        return true;
    }
    if (ok && array->count == array->capacity) {
        size_t grown = array->capacity ? array->capacity * 2 : 16;
        char **keys = (char **)realloc(array->keys, grown * sizeof(*keys));
        array->keys = keys ? keys : array->keys;
        long long *indices = (long long *)realloc(array->indices, grown * sizeof(*indices));
        array->indices = indices ? indices : array->indices;
        char **values = (char **)realloc(array->values, grown * sizeof(*values));
        array->values = values ? values : array->values;
        ok = keys && indices && values;
        array->capacity = ok ? grown : array->capacity;
    }
    if (!ok) {
        free(key);
        free(value);
        return false;
    }
    size_t behind = array->count - at;
    memmove(array->keys + at + 1, array->keys + at, behind * sizeof(*array->keys));
    memmove(array->indices + at + 1, array->indices + at, behind * sizeof(*array->indices));
    memmove(array->values + at + 1, array->values + at, behind * sizeof(*array->values));
    array->keys[at] = key;
    array->indices[at] = index;
    array->values[at] = value;
    array->count++;
    if (array->keyed) {
        shellKeyIndexAdd(&array->index, array->keys, array->count);
    }
    return true;
}

/* The literal the array parser reads. Indices 0, 1, 2... are a plain list unless every one is asked for, and anything
 * else keeps its keys. */
static char *shellLiteralText(const char *name, const ShellLiteralArray *array, bool declaration, bool all_indices) {
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    bool dense = !array->keyed && !all_indices && (array->count == 0 || array->indices[array->count - 1] == (long long)array->count - 1);
    shellBufferAppendString(&out, &length, &capacity, name);
    shellBufferAppendChar(&out, &length, &capacity, '=');
    if (declaration) {
        shellBufferAppendChar(&out, &length, &capacity, SHELL_ARRAY_LITERAL_MARK);
    }
    shellBufferAppendChar(&out, &length, &capacity, '(');
    for (size_t i = 0; i < array->count; ++i) {
        if (i > 0) {
            shellBufferAppendChar(&out, &length, &capacity, ' ');
        }
        if (!dense) {
            char index[32];
            snprintf(index, sizeof(index), "%lld", array->indices[i]);
            shellBufferAppendChar(&out, &length, &capacity, '[');
            shellBufferAppendQuoted(&out, &length, &capacity, array->keyed ? array->keys[i] : index);
            shellBufferAppendString(&out, &length, &capacity, "]=");
        }
        shellBufferAppendQuoted(&out, &length, &capacity, array->values[i]);
    }
    shellBufferAppendChar(&out, &length, &capacity, ')');
    return out;
}

/* A word of a literal, expanded. */
typedef struct {
    char *subscript; /* NULL without one */
    char *value;
    bool append;
} ShellLiteralWord;

typedef struct {
    ShellLiteralWord *items;
    size_t count;
    size_t capacity;
} ShellLiteralWords;

/* Takes both texts. */
static bool shellLiteralAddWord(ShellLiteralWords *words, char *subscript, bool has_subscript, char *value, bool append) {
    bool ok = value && (subscript || !has_subscript);
    if (ok && words->count == words->capacity) {
        size_t grown = words->capacity ? words->capacity * 2 : 16;
        ShellLiteralWord *items = (ShellLiteralWord *)realloc(words->items, grown * sizeof(*items));
        ok = items != NULL;
        if (ok) {
            words->items = items;
            words->capacity = grown;
        }
    }
    if (!ok) {
        free(subscript);
        free(value);
        return false;
    }
    words->items[words->count++] = (ShellLiteralWord){subscript, value, append};
    return true;
}

/* The words between the parentheses. For declare -A they are keys and values in turn, unless the first one starts
 * with a `[`. False if an expansion has failed, or there is no memory. */
static bool shellExpandLiteralWords(const char *name, const char *body, size_t body_len, bool keyed, ShellLiteralWords *out) {
    bool pairs = false;
    size_t pos = 0;
    for (bool first = true;; first = false) {
        while (pos < body_len && strchr(" \t\r\n", body[pos])) {
            pos++;
        }
        if (pos >= body_len) {
            return true;
        }
        const char *word = body + pos;
        if (*word == '[') {
            /* [i + 1]=x holds blanks. */
            size_t close = shellSubscriptClose(body, body_len, pos + 1);
            pos = close < body_len ? close : pos;
        }
        bool in_single = false;
        bool in_double = false;
        while (pos < body_len && (in_single || in_double || !strchr(" \t\r\n", body[pos]))) {
            pos = shellBraceSkip(body, body_len, pos, &in_single, &in_double);
        }
        size_t len = (size_t)(body + pos - word);
        pairs = first ? keyed && *word != '[' : pairs;
        ShellElementWord element;
        bool ok = true;
        if (!pairs && shellSplitElementWord(word, len, 0, &element)) {
            char *subscript = shellExpandAssignmentPart(element.subscript - 1, element.subscript_len + 1);
            ok = shellLiteralAddWord(out, subscript, true, shellExpandAssignmentPart(element.value, element.value_len),
                                     element.append);
        } else if (keyed && !pairs) {
            char *written = shellWordAsWritten(word, len);
            shellReportRecoverableError(gShellCurrentVm, true,
                                        "%s: '%s': must use subscript when assigning associative array", name,
                                        written ? written : "");
            free(written);
        } else {
            char *copy = strndup(word, len);
            if (pairs) {
                char *whole = copy ? shellExpandWhole(copy, 0, NULL, 0, NULL, NULL) : NULL;
                ok = shellLiteralAddWord(out, NULL, false, whole, false);
            } else {
                ShellStringArray fields = (ShellStringArray){0};
                ok = copy && shellExpandWordFields(copy, 0, NULL, 0, true, &fields);
                for (size_t i = 0; i < fields.count && ok; ++i) {
                    ok = shellLiteralAddWord(out, NULL, false, fields.items[i], false);
                    fields.items[i] = NULL;
                }
                shellStringArrayFree(&fields);
            }
            free(copy);
        }
        if (!ok || gShellExpansionFailed) {
            return false;
        }
    }
}

/* A declaration's option letter, if it is there. */
static bool shellDeclarationHasOption(const ShellCommand *cmd, char option) {
    for (size_t i = 1; i < cmd->argc && (cmd->argv[i][0] == '-' || cmd->argv[i][0] == '+'); ++i) {
        if (cmd->argv[i][0] == '-' && strchr(cmd->argv[i], option)) {
            return true;
        }
    }
    return false;
}

/* Whether what the command declares is, or will be, the function's own. */
static bool shellDeclarationIsLocal(const ShellCommand *cmd) {
    return shellLocalScopeDepth() > 0 && strcmp(cmd->argv[0], "export") != 0 && strcmp(cmd->argv[0], "readonly") != 0 &&
           !shellDeclarationHasOption(cmd, 'g');
}

/* NAME=(...) and NAME+=(...) as the literal the array parser reads, or NULL if an expansion has failed or there is no
 * memory. Bash's arrays keep each element's quoting, a=("b c" d) has two, so the words are split off here. All of them
 * are expanded, and then they go in one by one, each subscript worked out when its turn comes. */
static char *shellExpandArrayLiteralAssignment(const ShellCommand *cmd, const char *text, bool declaration, bool *out_adds) {
    const char *eq = strchr(text, '=');
    const char *open = eq ? strchr(eq, '(') : NULL;
    const char *close = open ? strrchr(open, ')') : NULL;
    if (!close) {
        return NULL;
    }
    bool append = eq > text && eq[-1] == '+';
    char *name = strndup(text, (size_t)(eq - text) - (append ? 1 : 0));
    if (!name) {
        return NULL;
    }
    /* `local a+=(x)` starts from nothing unless the function has an a. */
    bool visible = !(declaration && shellDeclarationIsLocal(cmd)) ||
                   shellLocalScopeFrameFind(&gShellLocalScopeStack[gShellLocalScopeDepth - 1], name);
    const ShellArrayVariable *existing = visible ? shellArrayRegistryFindConst(name) : NULL;
    ShellLiteralArray array = (ShellLiteralArray){0};
    array.keyed = shellArrayIsKeyed(existing) || (declaration && shellDeclarationHasOption(cmd, 'A'));
    bool ok = true;
    /* Only what is new is put together, if nothing before it on the line can change the array: filling one by a+=(x)
     * would copy the whole of it each time. */
    const bool adds = append && existing && !declaration && cmd->assignment_count == 0;
    *out_adds = adds;
    for (size_t i = 0; append && existing && !adds && i < existing->count && ok; ++i) {
        char index[32];
        snprintf(index, sizeof(index), "%zu", i);
        const char *key = existing->keys && existing->keys[i] ? existing->keys[i] : index;
        ok = shellLiteralPut(&array, array.keyed ? strdup(key) : NULL, strtoll(key, NULL, 10),
                             strdup(existing->values[i] ? existing->values[i] : ""));
    }
    if (append && !existing && visible) {
        bool is_set = false;
        char *held = shellLookupParameterValueInternal(name, strlen(name), &is_set);
        if (is_set) {
            ok = shellLiteralPut(&array, array.keyed ? strdup("0") : NULL, 0, held);
        } else {
            free(held);
        }
    }

    ShellLiteralWords words = (ShellLiteralWords){0};
    bool expanded = ok && shellExpandLiteralWords(name, open + 1, (size_t)(close - open - 1), array.keyed, &words);
    const long long old_end = adds && !array.keyed ? shellArrayEnd(existing) : 0;
    long long next = array.count > 0 && !array.keyed ? array.indices[array.count - 1] + 1 : old_end;
    for (size_t i = 0; expanded && ok && i < words.count; ++i) {
        ShellLiteralWord *word = &words.items[i];
        char *key = word->subscript;
        word->subscript = NULL;
        long long index = next;
        bool refused = false;
        if (array.keyed && !key) {
            /* A pair: the next word is its value. */
            key = word->value;
            word->value = NULL;
            word = i + 1 < words.count ? &words.items[++i] : word;
            word->value = word->value ? word->value : strdup("");
        }
        if (array.keyed) {
            refused = !*key;
        } else if (key) {
            refused = !*key || strcmp(key, "@") == 0 || strcmp(key, "*") == 0;
            if (!refused && !shellArithmeticEvaluateText(key, 0, &index, "")) {
                shellArithmeticExpansionFail();
                free(key);
                break;
            }
            const long long own_end = array.count > 0 ? array.indices[array.count - 1] + 1 : 0;
            index += index < 0 ? (own_end > old_end ? own_end : old_end) : 0;
            refused = refused || index < 0;
        }
        if (refused) {
            shellReportRecoverableError(gShellCurrentVm, true, "[%s]%s=%s: bad array subscript", key, word->append ? "+" : "",
                                        word->value);
            free(key);
            continue;
        }
        char *value = word->value;
        word->value = NULL;
        if (value && word->append) {
            bool found = false;
            size_t at = shellLiteralFind(&array, key, index, &found);
            char place[32];
            snprintf(place, sizeof(place), "%lld", index);
            char *held = adds && !found ? shellElementValue(name, strlen(name), array.keyed ? key : place) : NULL;
            char *joined = shellAppendedValue(name, found ? array.values[at] : held ? held : "", value, "");
            free(held);
            free(value);
            value = joined;
        }
        if (value && !declaration && !gShellExpansionFailed) {
            char *attributed = shellApplyVariableAttributes(name, value);
            if (attributed) {
                free(value);
                value = attributed;
            }
        }
        if (gShellExpansionFailed) {
            free(key);
            free(value);
            break;
        }
        if (!array.keyed) {
            free(key);
            key = NULL;
        }
        ok = shellLiteralPut(&array, key, index, value);
        next = index + 1;
    }
    char *literal = expanded && ok ? shellLiteralText(name, &array, declaration, adds) : NULL;
    if (literal && gShellExpansionFailed) {
        /* A wrong subscript or number: what came before it is assigned, as under bash. */
        if (adds) {
            shellArrayAddElements(name, literal + strlen(name) + 1);
        } else if (!declaration) {
            shellAssignVariable(name, literal + strlen(name) + 1, true);
        }
        free(literal);
        literal = NULL;
    }
    for (size_t i = 0; i < words.count; ++i) {
        free(words.items[i].subscript);
        free(words.items[i].value);
    }
    free(words.items);
    shellLiteralFree(&array);
    free(name);
    return literal;
}

/* x+=y as the x=... it comes to. The array forms are handled before this. */
static bool shellResolveAppendAssignment(char **assignment) {
    char *text = *assignment;
    char *eq = strchr(text, '=');
    if (!eq || eq == text || eq[-1] != '+') {
        return true;
    }
    char *name = strndup(text, (size_t)(eq - 1 - text));
    if (!name || !shellIsValidEnvName(name)) {
        bool have_memory = name != NULL;
        free(name);
        return have_memory;
    }
    bool is_set = false;
    char *old_value = shellLookupParameterValueInternal(name, strlen(name), &is_set);
    char *value = shellAppendedValue(name, is_set && old_value ? old_value : "", eq + 1, "");
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    if (value) {
        shellBufferAppendString(&out, &length, &capacity, name);
        shellBufferAppendChar(&out, &length, &capacity, '=');
        shellBufferAppendString(&out, &length, &capacity, value);
    }
    free(name);
    free(old_value);
    free(value);
    if (!out) {
        return false;
    }
    free(text);
    *assignment = out;
    return true;
}

static bool shellCommandIsDeclaration(const char *name) {
    return strcmp(name, "declare") == 0 || strcmp(name, "typeset") == 0 || strcmp(name, "local") == 0 ||
           strcmp(name, "export") == 0 || strcmp(name, "readonly") == 0;
}

/* What [[ reads as an operator. One that came out of quotes or an expansion is an operand: `x='!'; [[ $x == '!' ]]`. */
static bool shellCondTextLooksLikeOperator(const char *text) {
    static const char *const kOps[] = {"&&", "||", "(", ")", "!", "==", "=", "!=", "=~", "<", ">"};
    if (text[0] == '-') {
        return true;
    }
    for (size_t i = 0; i < sizeof(kOps) / sizeof(kOps[0]); ++i) {
        if (strcmp(text, kOps[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* The text after =~: what came from quotes matches literally. */
static char *shellRegexFromExpanded(const char *expanded, const bool *map, size_t map_len) {
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    size_t n = strlen(expanded);
    for (size_t i = 0; i < n; ++i) {
        if (map && i < map_len && map[i] && strchr(".^$*+?()[]{}|\\", expanded[i])) {
            shellBufferAppendChar(&out, &length, &capacity, '\\');
        }
        shellBufferAppendChar(&out, &length, &capacity, expanded[i]);
    }
    return out ? out : strdup("");
}

/* Bash expands an operand when the test gets to it, and not at all if it doesn't: [[ -z ${x-} || $x == a ]]. So this
 * only takes it down. An unquoted operator is taken as its text, which no operand can be: see shellCondOperand. */
static bool shellAddDoubleBracketWord(ShellCommand *cmd, const char *spec, const char *text, bool *saw_command_word) {
    static const char marks[] = {SHELL_QUOTE_MARK_SINGLE, SHELL_QUOTE_MARK_DOUBLE, SHELL_QUOTE_MARK_BYTE, '$', '`', '\0'};
    const bool is_operator =
        cmd->argc == 0 || strcmp(text, "]]") == 0 || (shellCondTextLooksLikeOperator(text) && !strpbrk(text, marks));
    char *word = strdup(is_operator ? text : spec);
    if (!word || !shellCommandAppendArgOwned(cmd, word)) {
        return false;
    }
    if (saw_command_word) {
        *saw_command_word = true;
    }
    return true;
}

static bool shellAddArg(ShellCommand *cmd, const char *arg, bool *saw_command_word) {
    if (!cmd || !arg) {
        return false;
    }
    const char *text = NULL;
    const char *meta = NULL;
    size_t meta_len = 0;
    uint8_t flags = 0;
    if (!shellDecodeWordSpec(arg, &text, &flags, &meta, &meta_len)) {
        return false;
    }
    bool has_command = saw_command_word ? *saw_command_word : cmd->argc > 0;
    bool assignment_word = (flags & SHELL_WORD_FLAG_ASSIGNMENT) != 0;
    bool at_assignment = assignment_word && !has_command;
    bool declaration = assignment_word && has_command && cmd->argc > 0 && shellCommandIsDeclaration(cmd->argv[0]);

    size_t name_len = 0;
    ShellElementWord element;
    if (at_assignment && consumeShellIdentifier(text, strlen(text), &name_len, false) &&
        shellSplitElementWord(text, strlen(text), name_len, &element)) {
        return shellAddElementAssignment(cmd, text, name_len, &element);
    }
    if ((at_assignment || declaration) && shellAssignmentIsArrayLiteral(text, flags)) {
        bool adds = false;
        char *assignment = shellExpandArrayLiteralAssignment(cmd, text, declaration, &adds);
        if (!assignment) {
            return gShellExpansionFailed;
        }
        if (declaration) {
            return shellCommandAppendArgOwned(cmd, assignment);
        }
        if (!shellCommandAppendAssignmentOwned(cmd, assignment, true)) {
            return false;
        }
        cmd->assignments[cmd->assignment_count - 1].adds_elements = adds;
        if (gShellRuntime.xtrace_enabled) {
            cmd->assignments[cmd->assignment_count - 1].shown = shellWordAsWritten(text, strlen(text));
        }
        return true;
    }

    if ((cmd->argc == 0 && !has_command && strcmp(text, "[[") == 0) ||
        (cmd->argc > 0 && !at_assignment && strcmp(cmd->argv[0], "[[") == 0)) {
        cmd->disable_field_splitting = true;
        return shellAddDoubleBracketWord(cmd, arg, text, saw_command_word);
    }

    if (at_assignment || declaration || cmd->disable_field_splitting) {
        char *expanded = shellExpandWhole(text, flags, meta, meta_len, NULL, NULL);
        if (!expanded) {
            return false;
        }
        /* A declaration's own += waits for the attributes it gives. */
        const char *plus = at_assignment && gShellRuntime.xtrace_enabled ? strstr(expanded, "+=") : NULL;
        char *shown = NULL;
        if (plus && consumeShellIdentifier(expanded, strlen(expanded), &name_len, false) && plus == expanded + name_len) {
            char *name = strndup(expanded, name_len);
            shown = name ? shellTracedAssignment(name, NULL, true, plus + 2) : NULL;
            free(name);
        }
        if (at_assignment && !shellResolveAppendAssignment(&expanded)) {
            free(expanded);
            free(shown);
            return false;
        }
        if (at_assignment && shellLooksLikeAssignment(expanded)) {
            if (!shellCommandAppendAssignmentOwned(cmd, expanded, false)) {
                free(shown);
                return false;
            }
            cmd->assignments[cmd->assignment_count - 1].shown = shown;
            return true;
        }
        free(shown);
        if (declaration || cmd->disable_field_splitting) {
            if (!shellCommandAppendArgOwned(cmd, expanded)) {
                return false;
            }
            if (saw_command_word) {
                *saw_command_word = true;
            }
            return true;
        }
        free(expanded);
    }

    ShellStringArray fields = (ShellStringArray){0};
    bool ok = shellExpandWordFields(text, flags, meta, meta_len, !at_assignment, &fields);
    for (size_t i = 0; i < fields.count && ok; ++i) {
        ok = shellCommandAppendArgOwned(cmd, fields.items[i]);
        fields.items[i] = NULL;
    }
    if (ok && fields.count > 0 && saw_command_word) {
        *saw_command_word = true;
    }
    shellStringArrayFree(&fields);
    return ok;
}

static int decodeHexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    return -1;
}

static char *decodeHexString(const char *hex, size_t *out_len) {
    if (out_len) {
        *out_len = 0;
    }
    if (!hex || *hex == '\0') {
        if (out_len) {
            *out_len = 0;
        }
        return strdup("");
    }
    size_t len = strlen(hex);
    if ((len & 1) != 0) {
        return NULL;
    }
    size_t decoded_len = len / 2;
    char *decoded = (char *)malloc(decoded_len + 1);
    if (!decoded) {
        return NULL;
    }
    for (size_t i = 0; i < decoded_len; ++i) {
        int high = decodeHexDigit(hex[i * 2]);
        int low = decodeHexDigit(hex[i * 2 + 1]);
        if (high < 0 || low < 0) {
            free(decoded);
            return NULL;
        }
        decoded[i] = (char)((high << 4) | low);
    }
    decoded[decoded_len] = '\0';
    if (out_len) {
        *out_len = decoded_len;
    }
    return decoded;
}

static bool shellAppendCombinedRedirect(ShellCommand *cmd, const char *path, bool append);

/* What a redirection opens: its word expands as an argument does, patterns included, and must give
 * exactly one. If it doesn't, that is ambiguous, and this is the word as written. */
static char *shellExpandRedirectTarget(const char *text, uint8_t flags, const char *meta, size_t meta_len,
                                       bool *ambiguous) {
    ShellStringArray fields = (ShellStringArray){0};
    char *target = NULL;
    if (shellExpandWordFields(text, flags, meta, meta_len, true, &fields)) {
        *ambiguous = fields.count != 1;
        if (*ambiguous) {
            target = strdup(text);
            for (char *at = target; at && *at; ++at) {
                *at = *at == SHELL_QUOTE_MARK_DOUBLE ? '"' : *at == SHELL_QUOTE_MARK_SINGLE ? '\'' : *at;
            }
        } else {
            target = fields.items[0];
            fields.items[0] = NULL;
        }
    }
    shellStringArrayFree(&fields);
    return target;
}

/* Bash expands each redirection's word when its turn comes. Here they expand together, which only
 * shows where the redirections before a word can change what it says: a {name} sets a variable,
 * and a substitution can read what they opened. Those wait. A process substitution does not: on
 * iOS what happens around the command depends on its having started by then. */
static bool shellRedirectionWordTakesTurn(const ShellCommand *cmd, const char *word) {
    if (cmd->redir_count == 0 || strstr(word, "<(") || strstr(word, ">(")) {
        return false;
    }
    if (strstr(word, "$(") || strchr(word, '`')) {
        return true;
    }
    if (!strchr(word, '$')) {
        return false;
    }
    for (size_t i = 0; i < cmd->redir_count; ++i) {
        if (cmd->redirs[i].fd_var) {
            return true;
        }
    }
    return false;
}

static bool shellAddRedirection(ShellCommand *cmd, const char *spec) {
    if (!cmd || !spec) {
        return false;
    }
    if (strncmp(spec, "redir:", 6) != 0) {
        return false;
    }
    const char *payload = spec + 6;
    char *copy = strdup(payload);
    if (!copy) {
        return false;
    }

    const char *fd_text = "";
    const char *type_text = "";
    const char *word_hex = "";
    const char *here_hex = "";
    const char *here_string_hex = "";
    bool here_quoted = false;

    char *cursor = copy;
    while (cursor && *cursor) {
        char *next = strchr(cursor, ';');
        if (next) {
            *next = '\0';
        }
        char *eq = strchr(cursor, '=');
        const char *key = cursor;
        const char *value = "";
        if (eq) {
            *eq = '\0';
            value = eq + 1;
        }
        if (strcmp(key, "fd") == 0) {
            fd_text = value;
        } else if (strcmp(key, "type") == 0) {
            type_text = value;
        } else if (strcmp(key, "word") == 0) {
            word_hex = value;
        } else if (strcmp(key, "here") == 0) {
            here_hex = value;
        } else if (strcmp(key, "hereq") == 0) {
            shellParseBool(value, &here_quoted);
        } else if (strcmp(key, "hstr") == 0) {
            here_string_hex = value;
        }
        if (!next) {
            break;
        }
        cursor = next + 1;
    }

    if (!type_text || *type_text == '\0') {
        free(copy);
        return false;
    }

    int fd = -1;
    if (fd_text && fd_text[0] == '{') {
        /* {name}> f: the runtime picks it. */
    } else if (fd_text && *fd_text) {
        fd = atoi(fd_text);
    } else if (strcmp(type_text, "<") == 0 || strcmp(type_text, "<<") == 0 || strcmp(type_text, "<<<") == 0 || strcmp(type_text, "<&") == 0 || strcmp(type_text, "<>") == 0) {
        fd = STDIN_FILENO;
    } else {
        fd = STDOUT_FILENO;
    }

    ShellRedirection redir;
    memset(&redir, 0, sizeof(redir));
    redir.fd = fd;

    char *word_encoded = decodeHexString(word_hex, NULL);
    const char *target_spec = (word_encoded && *word_encoded) ? word_encoded : "";
    const char *target_text = NULL;
    const char *target_meta = NULL;
    size_t target_meta_len = 0;
    uint8_t target_flags = 0;
    if (target_spec && *target_spec) {
        shellDecodeWordSpec(target_spec, &target_text, &target_flags, &target_meta, &target_meta_len);
    }

    char *expanded_target = NULL;
    bool ambiguous_target = false;
    if (strcmp(type_text, "<<") != 0 && target_text && shellRedirectionWordTakesTurn(cmd, target_text)) {
        redir.takes_turn = strdup(spec);
        if (!redir.takes_turn) {
            free(word_encoded);
            free(copy);
            return false;
        }
        /* What a job's stdin asks of it before it has its turn. */
        if (strcmp(type_text, "<&") == 0 || strcmp(type_text, ">&") == 0) {
            redir.kind = SHELL_RUNTIME_REDIR_DUP;
            redir.dup_target_fd = -1;
        } else if (strcmp(type_text, "<<<") == 0) {
            redir.kind = SHELL_RUNTIME_REDIR_HERE_STRING;
        } else {
            redir.kind = SHELL_RUNTIME_REDIR_OPEN;
            redir.flags = strcmp(type_text, "<") == 0 ? O_RDONLY : (strcmp(type_text, "<>") == 0 ? O_RDWR : O_WRONLY);
        }
        goto add_redirection;
    }
    if (strcmp(type_text, "<<") != 0) {
        if (!target_spec || *target_spec == '\0') {
            free(word_encoded);
            free(copy);
            return false;
        }
        if (strcmp(type_text, "<<<") == 0) {
            expanded_target = shellExpandWhole(target_text, target_flags, target_meta, target_meta_len, NULL, NULL);
        } else {
            expanded_target = shellExpandRedirectTarget(target_text, target_flags, target_meta, target_meta_len,
                                                        &ambiguous_target);
        }
        if (!expanded_target) {
            free(word_encoded);
            free(copy);
            return false;
        }
    }

    if (ambiguous_target) {
        redir.kind = SHELL_RUNTIME_REDIR_DUP;
        redir.ambiguous = true;
        redir.dup_target_fd = -1;
        redir.path = expanded_target;
        expanded_target = NULL;
    } else if (strcmp(type_text, "<") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_OPEN;
        redir.flags = O_RDONLY;
        redir.mode = 0;
        redir.path = expanded_target;
        expanded_target = NULL;
    } else if (strcmp(type_text, ">") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_OPEN;
        redir.flags = O_WRONLY | O_CREAT | O_TRUNC;
        if (gShellRuntime.noclobber_enabled) {
            /* set -C: a regular file stays as it is, and /dev/null still works. */
            struct stat st;
            if (stat(expanded_target, &st) != 0 || S_ISREG(st.st_mode)
#if defined(PSCAL_TARGET_IOS)
                /* What a descriptor's name leads to is known when it opens. */
                || vprocPathNamedFd(expanded_target) >= 0
#endif
            ) {
                redir.flags = O_WRONLY | O_CREAT | O_EXCL;
            }
        }
        redir.mode = 0666;
        redir.path = expanded_target;
        expanded_target = NULL;
    } else if (strcmp(type_text, ">>") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_OPEN;
        redir.flags = O_WRONLY | O_CREAT | O_APPEND;
        redir.mode = 0666;
        redir.path = expanded_target;
        expanded_target = NULL;
    } else if (strcmp(type_text, "&>") == 0 || strcmp(type_text, "&>>") == 0) {
        /* Redirect both stdout and stderr. */
        bool append = (strcmp(type_text, "&>>") == 0);
        redir.kind = SHELL_RUNTIME_REDIR_OPEN;
        redir.flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
        redir.mode = 0666;
        redir.path = expanded_target;
        expanded_target = NULL;

        /* Prepare a dup redirection for stderr to stdout. */
        ShellRedirection dup_redir;
        memset(&dup_redir, 0, sizeof(dup_redir));
        dup_redir.fd = STDERR_FILENO;
        dup_redir.kind = SHELL_RUNTIME_REDIR_DUP;
        dup_redir.dup_target_fd = STDOUT_FILENO;

        ShellRedirection *new_redirs = realloc(cmd->redirs,
                                               sizeof(ShellRedirection) * (cmd->redir_count + 2));
        if (!new_redirs) {
            free(redir.path);
            free(expanded_target);
            free(word_encoded);
            free(copy);
            return false;
        }
        cmd->redirs = new_redirs;
        cmd->redirs[cmd->redir_count++] = redir;
        cmd->redirs[cmd->redir_count++] = dup_redir;
        free(word_encoded);
        free(copy);
        return true;
    } else if (strcmp(type_text, "<>") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_OPEN;
        redir.flags = O_RDWR | O_CREAT;
        redir.mode = 0666;
        redir.path = expanded_target;
        expanded_target = NULL;
    } else if (strcmp(type_text, ">|") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_OPEN;
        redir.flags = O_WRONLY | O_CREAT | O_TRUNC;
        redir.mode = 0666;
        redir.path = expanded_target;
        expanded_target = NULL;
    } else if (strcmp(type_text, "<&") == 0 || strcmp(type_text, ">&") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_DUP;
        if (!expanded_target) {
            free(word_encoded);
            free(copy);
            return false;
        }
        if (strcmp(expanded_target, "-") == 0) {
            redir.close_target = true;
        } else {
            char *endptr = NULL;
            errno = 0;
            long value = strtol(expanded_target, &endptr, 10);
            if (errno != 0 || !endptr || *endptr != '\0' || *expanded_target == '\0') {
                if (fd == STDOUT_FILENO && strcmp(type_text, ">&") == 0 && *expanded_target) {
                    /* `>&word` that is not a descriptor means `&>word`. */
                    bool added = shellAppendCombinedRedirect(cmd, expanded_target, false);
                    free(expanded_target);
                    free(word_encoded);
                    free(copy);
                    return added;
                }
                redir.ambiguous = true;
                redir.dup_target_fd = -1;
                redir.path = expanded_target;
                expanded_target = NULL;
            } else {
                redir.dup_target_fd = (int)value;
            }
        }
        free(expanded_target);
        expanded_target = NULL;
    } else if (strcmp(type_text, "<<") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_HEREDOC;
        size_t body_len = 0;
        char *decoded = decodeHexString(here_hex ? here_hex : "", &body_len);
        if (!decoded) {
            free(word_encoded);
            free(copy);
            return false;
        }
        char *expanded = shellExpandHereDocument(decoded, here_quoted);
        if (!expanded) {
            expanded = decoded;
        } else {
            free(decoded);
        }
        redir.here_doc = expanded;
        redir.here_doc_length = expanded ? strlen(expanded) : 0;
        redir.here_doc_quoted = here_quoted;
    } else if (strcmp(type_text, "<<<") == 0) {
        redir.kind = SHELL_RUNTIME_REDIR_HERE_STRING;
        if (!expanded_target) {
            free(word_encoded);
            free(copy);
            return false;
        }
        char *literal = decodeHexString(here_string_hex ? here_string_hex : "", NULL);
        if (!literal) {
            free(expanded_target);
            free(word_encoded);
            free(copy);
            return false;
        }
        redir.here_string_literal = literal;
        redir.here_string = expanded_target;
        redir.here_string_length = expanded_target ? strlen(expanded_target) : 0;
        expanded_target = NULL;
    } else {
        free(expanded_target);
        free(word_encoded);
        free(copy);
        return false;
    }

add_redirection:;
    ShellRedirection *new_redirs = realloc(cmd->redirs, sizeof(ShellRedirection) * (cmd->redir_count + 1));
    if (!new_redirs) {
        free(expanded_target);
        free(redir.takes_turn);
        free(redir.path);
        free(redir.here_doc);
        free(redir.here_string_literal);
        free(redir.here_string);
        free(word_encoded);
        free(copy);
        return false;
    }
    cmd->redirs = new_redirs;
    if (fd_text && fd_text[0] == '{') {
        redir.fd_var = strndup(fd_text + 1, strlen(fd_text) - 2);
    }
    cmd->redirs[cmd->redir_count++] = redir;
    free(word_encoded);
    free(copy);
    return true;
}
