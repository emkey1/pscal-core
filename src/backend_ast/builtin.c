/* These sources hold host descriptors as well as the task's, and call vprocFcntlShim where they
 * mean the task's. vproc_shim.h's fcntl would send every call through the task's table. */
#ifdef fcntl
#undef fcntl
#endif
#include "backend_ast/builtin.h"
#include "common/glyph_width_tables.h"
#include "lexer/lexer.h"
#include "compiler/compiler.h"
#include "core/utils.h"
#include "core/version.h"
#include "symbol/symbol.h"
#include "core/globals.h"                  // Assuming globals.h is directly in src/
#include "common/frontend_kind.h"
#include "common/runtime_tty.h"
#include "backend_ast/builtin_network_api.h"
#include "vm/vm.h"
#include "vm/string_sentinels.h"
#include "vm/vm_fx_policy.h"

// Standard library includes remain the same
#include <math.h>
#include <termios.h> // For tcgetattr, tcsetattr, etc. (Terminal I/O)
#include <poll.h>
#include <signal.h>  // For signal handling (SIGINT)
#include <unistd.h>  // For read, write, STDIN_FILENO, STDOUT_FILENO, isatty
#include <ctype.h>   // For isdigit
#include <errno.h>   // For errno
#include <stdatomic.h>
#include <sys/ioctl.h> // For ioctl, FIONREAD (Terminal I/O)
#include <stdint.h>  // For fixed-width integer types like uint8_t
#include <stdbool.h> // For bool, true, false (IMPORTANT - GCC needs this for 'bool')
#include <string.h>  // For strlen, strdup
#include <strings.h> // For strcasecmp
#include <dirent.h>  // For directory traversal
#include <sys/stat.h> // For file attributes
#include <stdlib.h>  // For system(), getenv, malloc
#include <stdarg.h>  // For va_list operations in JSON helpers
#include <limits.h>
#include <time.h>    // For date/time functions
#include <sys/time.h> // For gettimeofday
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <wordexp.h>
#include <stdio.h>   // For printf, fprintf
#if defined(__linux__)
#include <stdio_ext.h>   // __fpurge; musl: __freadahead
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <signal.h>
#include <fcntl.h>

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak))
#endif
bool shellRuntimeIsSharedFileStream(FILE *stream) {
    (void)stream;
    return false;
}

/* Has this FILE read ahead? At the terminal Read and Eof go through a FILE and Readln
 * takes the input directly, so Readln has to empty the FILE first. */
static bool vmInputHasBuffered(FILE *stream) {
#if defined(__APPLE__)
    return stream && (stream->_r > 0 || stream->_ur > 0);
#elif defined(__GLIBC__)
    return stream && stream->_IO_read_ptr < stream->_IO_read_end;
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__UCLIBC__)
    return stream && __freadahead(stream) > 0;   // musl
#else
    (void)stream;
    return false;
#endif
}

#include "runtime/vproc/vproc.h"
#if defined(PSCAL_TARGET_IOS)
/* A program's file builtins follow the vproc's directory and take the app's absolute paths. */
#include "common/path_virtualization.h"
#if defined(__APPLE__)
extern VProcSessionStdio *PSCALRuntimeGetCurrentRuntimeStdio(void) __attribute__((weak_import));
#else
extern VProcSessionStdio *PSCALRuntimeGetCurrentRuntimeStdio(void) __attribute__((weak));
#endif
typedef struct {
    _Atomic(FILE *) fp;
    int host_fd;
    int std_fd;
    dev_t host_dev;
    ino_t host_ino;
    bool host_identity_valid;
    bool write_out_at_thread_end;
    /* The news (gVprocStdioNews) and the task as they were when the stream was last looked up. */
    atomic_uint seen_news;
    _Atomic(const void *) seen_task;
} VmVprocStream;

typedef struct {
    FILE *stream;
    int std_fd;
    bool can_read;
    bool can_write;
    bool redirected_stdin;
    bool terminal_stdin;
    bool given_up;
} VmVprocShimCookie;

typedef struct VmShimCookieNode {
    void *cookie;
    struct VmShimCookieNode *next;
} VmShimCookieNode;

/* A thread's streams, which the threads it makes share, as a process does its stdout: with one for each, what
 * they printed came out in another order. Closed when the last of them ends, or each frontend run with
 * stdout on a host descriptor left that descriptor open for the life of the app. On the heap because a
 * key's destructor is the one thing that sees every end, exit() and cancel too, and by then Darwin has
 * already cleared the thread's __thread variables. */
typedef struct {
    VmVprocStream out;
    VmVprocStream err;
    VmVprocStream in;
    /* The thread's stdin while fd 0 is a file or pipe, apart from the terminal's FILE so
     * that neither sees the other's buffer. */
    VmVprocStream redirected_in;
    pthread_mutex_t opening;
    atomic_int threads;
} VmVprocThreadStreams;

#define VM_VPROC_THREAD_STREAMS_INIT { \
    .out = { NULL, -1, STDOUT_FILENO }, \
    .err = { NULL, -1, STDERR_FILENO }, \
    .in = { NULL, -1, STDIN_FILENO }, \
    .redirected_in = { NULL, -1, STDIN_FILENO }, \
    .opening = PTHREAD_MUTEX_INITIALIZER, \
    .threads = 1 }

static __thread VmVprocThreadStreams *gVmVprocThreadStreams = NULL;
/* Out of memory: the streams work, and stay open. */
static __thread VmVprocThreadStreams gVmVprocThreadStreamsNoHeap = VM_VPROC_THREAD_STREAMS_INIT;
static pthread_key_t gVmVprocThreadStreamsKey;
static pthread_once_t gVmVprocThreadStreamsOnce = PTHREAD_ONCE_INIT;

static void vmVprocThreadStreamEnd(VmVprocStream *stream) {
    if (stream->fp) {
        vprocStreamEndWithThread(stream->fp, stream->write_out_at_thread_end);
    }
}

void pscalRuntimeVmDropStreams(void *shared) {
    VmVprocThreadStreams *streams = (VmVprocThreadStreams *)shared;
    if (!streams || atomic_fetch_sub(&streams->threads, 1) > 1) {
        return;
    }
    vmVprocThreadStreamEnd(&streams->out);
    vmVprocThreadStreamEnd(&streams->err);
    vmVprocThreadStreamEnd(&streams->in);
    vmVprocThreadStreamEnd(&streams->redirected_in);
    pthread_mutex_destroy(&streams->opening);
    free(streams);
}

static void vmVprocThreadStreamsEnd(void *streams) {
    pscalRuntimeVmDropStreams(streams);
    /* A destructor after this one that prints gets a new set, and the key runs again. */
    gVmVprocThreadStreams = NULL;
}

static void vmVprocThreadStreamsMakeKey(void) {
    (void)pthread_key_create(&gVmVprocThreadStreamsKey, vmVprocThreadStreamsEnd);
}

static VmVprocThreadStreams *vmVprocThreadStreams(void) {
    if (gVmVprocThreadStreams) {
        return gVmVprocThreadStreams;
    }
    VmVprocThreadStreams *streams = (VmVprocThreadStreams *)malloc(sizeof(VmVprocThreadStreams));
    if (!streams) {
        return &gVmVprocThreadStreamsNoHeap;
    }
    *streams = (VmVprocThreadStreams)VM_VPROC_THREAD_STREAMS_INIT;
    (void)pthread_once(&gVmVprocThreadStreamsOnce, vmVprocThreadStreamsMakeKey);
    if (pthread_setspecific(gVmVprocThreadStreamsKey, streams) != 0) {
        free(streams);
        return &gVmVprocThreadStreamsNoHeap;
    }
    gVmVprocThreadStreams = streams;
    return streams;
}

void *pscalRuntimeVmShareStreams(void) {
    VmVprocThreadStreams *streams = vmVprocThreadStreams();
    if (frontendIsShell() || streams == &gVmVprocThreadStreamsNoHeap) {
        return NULL; /* where a shell's standard output goes changes from one command to the next */
    }
    atomic_fetch_add(&streams->threads, 1);
    return streams;
}

void pscalRuntimeVmGiveBackInput(void) {
    FILE *in = gVmVprocThreadStreams ? gVmVprocThreadStreams->redirected_in.fp : NULL;
    if (in) {
        vprocStreamGiveBack(in, STDIN_FILENO);
    }
}

void pscalRuntimeVmTakeStreams(void *shared) {
    if (shared && (gVmVprocThreadStreams || pthread_setspecific(gVmVprocThreadStreamsKey, shared) != 0)) {
        pscalRuntimeVmDropStreams(shared);
    } else if (shared) {
        gVmVprocThreadStreams = (VmVprocThreadStreams *)shared;
    }
}

#define gVmVprocStdout (vmVprocThreadStreams()->out)
#define gVmVprocStderr (vmVprocThreadStreams()->err)
#define gVmVprocStdin (vmVprocThreadStreams()->in)
#define gVmVprocRedirectedStdin (vmVprocThreadStreams()->redirected_in)
static VmVprocStream gVmStdoutSharedShim = { NULL, -1, STDOUT_FILENO };
static VmVprocStream gVmStderrSharedShim = { NULL, -1, STDERR_FILENO };
static VmVprocStream gVmStdinSharedShim = { NULL, -1, STDIN_FILENO };
static pthread_mutex_t gVmSharedShimLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gVmShimCookieLock = PTHREAD_MUTEX_INITIALIZER;
static VmShimCookieNode *gVmShimCookieHead = NULL;

static void vmShimCookieTrackAdd(void *cookie) {
    if (!cookie) {
        return;
    }
    VmShimCookieNode *node = (VmShimCookieNode *)calloc(1, sizeof(VmShimCookieNode));
    if (!node) {
        return;
    }
    node->cookie = cookie;
    pthread_mutex_lock(&gVmShimCookieLock);
    node->next = gVmShimCookieHead;
    gVmShimCookieHead = node;
    pthread_mutex_unlock(&gVmShimCookieLock);
}

static bool vmShimCookieTrackRemove(void *cookie) {
    if (!cookie) {
        return false;
    }
    bool found = false;
    pthread_mutex_lock(&gVmShimCookieLock);
    VmShimCookieNode *prev = NULL;
    VmShimCookieNode *cur = gVmShimCookieHead;
    while (cur) {
        if (cur->cookie == cookie) {
            if (prev) {
                prev->next = cur->next;
            } else {
                gVmShimCookieHead = cur->next;
            }
            free(cur);
            found = true;
            break;
        }
        prev = cur;
        cur = cur->next;
    }
    pthread_mutex_unlock(&gVmShimCookieLock);
    return found;
}

static FILE *vmVprocStreamFallback(int std_fd) {
    if (std_fd == STDIN_FILENO) {
        return stdin;
    }
    if (std_fd == STDOUT_FILENO) {
        return stdout;
    }
    return stderr;
}

static int vmVprocShimRead(void *cookie, char *buf, int len) {
    VmVprocShimCookie *ctx = (VmVprocShimCookie *)cookie;
    if (!ctx || !ctx->can_read || !buf || len <= 0) {
        errno = EBADF;
        return -1;
    }
    ssize_t res;
    VProcSessionStdio *session = ctx->terminal_stdin ? vprocSessionStdioCurrent() : NULL;
    if (session && vprocSessionStdioIsDefault(session) && PSCALRuntimeGetCurrentRuntimeStdio) {
        /* As readln: a VM thread can start on the default session, and the keys are the
         * runtime's. Reading the default one raced the session's reader for each key. */
        VProcSessionStdio *runtime_stdio = PSCALRuntimeGetCurrentRuntimeStdio();
        if (runtime_stdio && !vprocSessionStdioIsDefault(runtime_stdio)) {
            session = runtime_stdio;
            vprocSessionStdioActivate(session);
        }
    }
    bool terminal = session && session->stdin_pscal_fd;
    if (ctx->redirected_stdin || terminal) {
        /* Without waiting: see vmInputGetc. Not cancellable either, because Ctrl-C can
         * cancel this thread, and the FILE's lock would then stay held for good. */
        int cancel_state;
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
        res = terminal ? vprocSessionReadInputShimMode(buf, (size_t)len, true)
                       : vprocReadRedirectedStdin(buf, (size_t)len);
        int read_errno = errno;
        pthread_setcancelstate(cancel_state, NULL);
        errno = read_errno;
    } else {
        res = vprocStreamRead(ctx->stream, ctx->std_fd, buf, len);
    }
    if (res < 0) {
        return -1;
    }
    if (res > INT_MAX) {
        res = INT_MAX;
    }
    return (int)res;
}

/* While a buffer is on its way out. The FILE has let go of it, so a kill that acted in there lost it, although
 * there was room. A wait for room sees by itself that the task is being killed. */
static int vmVprocHoldKills(void) {
    int before = PTHREAD_CANCEL_ENABLE;
    (void)pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &before);
    return before;
}

/* A write waits a little for a slow reader even when the program is being ended. The program's threads wait one
 * after the other, though, so when one has waited in vain the others don't try. */
static int vmVprocWrote(ssize_t res, bool *given_up) {
    if (res < 0) {
        const int why = errno;
        *given_up = why == EINTR && (vmWaitState() == VPROC_WAIT_IS_OVER || vprocCurrentDyingSignal() != 0);
        errno = why;
        return -1;
    }
    return res > INT_MAX ? INT_MAX : (int)res;
}

static int vmVprocShimWrite(void *cookie, const char *buf, int len) {
    VmVprocShimCookie *ctx = (VmVprocShimCookie *)cookie;
    if (!ctx || !ctx->can_write || !buf || len <= 0) {
        errno = EBADF;
        return -1;
    }
    if (ctx->given_up) {
        errno = EINTR;
        return -1;
    }
    const int kills = vmVprocHoldKills();
    const int wrote = vmVprocWrote(vprocWriteShim(ctx->std_fd, buf, (size_t)len), &ctx->given_up);
    (void)pthread_setcancelstate(kills, NULL);
    return wrote;
}

static int vmVprocShimClose(void *cookie) {
    if (!vmShimCookieTrackRemove(cookie)) {
        return 0;
    }
    free(cookie);
    return 0;
}

/* This and the next: the stream that is there, or a new one, and in *REPLACED one that has to be closed. */
static FILE *vmVprocStreamOpenShim(int std_fd,
                                   VmVprocStream *cache,
                                   const char *mode,
                                   int buf_mode,
                                   FILE **replaced) {
    if (!cache || !mode) {
        return vmVprocStreamFallback(std_fd);
    }

    if (cache->fp && cache->host_fd < 0) {
        return cache->fp;
    }

    *replaced = cache->fp;
    cache->fp = NULL;
    cache->host_fd = -1;
    cache->host_identity_valid = false;
    cache->write_out_at_thread_end = false;

    VmVprocShimCookie *cookie = (VmVprocShimCookie *)calloc(1, sizeof(VmVprocShimCookie));
    if (!cookie) {
        return vmVprocStreamFallback(std_fd);
    }
    cookie->std_fd = std_fd;
    cookie->can_read = strchr(mode, 'r') != NULL;
    cookie->can_write = (strchr(mode, 'w') != NULL) || (strchr(mode, 'a') != NULL);
    cookie->redirected_stdin = (cache == &gVmVprocRedirectedStdin);
    cookie->terminal_stdin = (cache == &gVmVprocStdin);
    vmShimCookieTrackAdd(cookie);

    FILE *fp = funopen(cookie,
                       cookie->can_read ? vmVprocShimRead : NULL,
                       cookie->can_write ? vmVprocShimWrite : NULL,
                       NULL,
                       vmVprocShimClose);
    if (!fp) {
        (void)vmShimCookieTrackRemove(cookie);
        free(cookie);
        return vmVprocStreamFallback(std_fd);
    }
    cookie->stream = fp;
    if (buf_mode >= 0) {
        setvbuf(fp, NULL, buf_mode, 0);
    }
    vprocStreamSkipFlushAll(fp);
    cache->fp = fp;
    cache->host_fd = -1;
    cache->host_identity_valid = false;
    return fp;
}

#if defined(PSCAL_TARGET_IOS)
/* A thread's stdout or stderr on a pipe, FIFO or socket: a FILE over its own dup, as on a file,
 * but whose writes wait where a kill can act. libc's write under fdopen is the nocancel one, so
 * a killed frontend whose reader had stalled stayed in it for good, holding the descriptor. */
typedef struct {
    int fd;
    int pid;
    bool given_up;
} VmVprocPipeCookie;

static int vmVprocPipeWrite(void *cookie, const char *buf, int len) {
    VmVprocPipeCookie *ctx = (VmVprocPipeCookie *)cookie;
    if (ctx->given_up) {
        errno = EINTR;
        return -1;
    }
    const int kills = vmVprocHoldKills();
    const int wrote = vmVprocWrote(vprocHostWriteForTask(ctx->pid, ctx->fd, buf, (size_t)len), &ctx->given_up);
    (void)pthread_setcancelstate(kills, NULL);
    return wrote;
}

static int vmVprocPipeClose(void *cookie) {
    VmVprocPipeCookie *ctx = (VmVprocPipeCookie *)cookie;
    int rc = vprocHostClose(ctx->fd);
    free(ctx);
    return rc;
}

static FILE *vmVprocPipeOpen(int dup_fd, int pid) {
    VmVprocPipeCookie *ctx = (VmVprocPipeCookie *)calloc(1, sizeof(VmVprocPipeCookie));
    if (!ctx) {
        return NULL;
    }
    ctx->fd = dup_fd;
    ctx->pid = pid;
    FILE *fp = funopen(ctx, NULL, vmVprocPipeWrite, NULL, vmVprocPipeClose);
    if (!fp) {
        free(ctx);
    }
    return fp;
}
#endif

static FILE *vmVprocStreamOpen(int std_fd,
                               VmVprocStream *cache,
                               const char *mode,
                               int buf_mode,
                               FILE **replaced) {
    if (!cache || !mode) {
        return vmVprocStreamFallback(std_fd);
    }

    int host_fd = std_fd;
    bool use_host_stream = true;
    VProc *vp = vprocCurrent();
    if (vp) {
        int translated = vprocTranslateFd(vp, std_fd);
        if (translated >= 0) {
            host_fd = translated;
        } else {
            use_host_stream = false;
        }
    } else {
        VProcSessionStdio *session = vprocSessionStdioCurrent();
        if (session && !vprocSessionStdioIsDefault(session)) {
            use_host_stream = false;
        }
    }

    if (!use_host_stream) {
        return vmVprocStreamOpenShim(std_fd, cache, mode, buf_mode, replaced);
    }

    if (host_fd < 0) {
        return vmVprocStreamFallback(std_fd);
    }

    if (cache->fp && cache->host_fd == host_fd) {
        if (!cache->host_identity_valid) {
            return cache->fp;
        }
        struct stat current_st;
        /* By slot: fstat is the shim, and a host number is not a slot. See shellVprocStreamOpen. */
        if (fstat(std_fd, &current_st) == 0 &&
            current_st.st_dev == cache->host_dev &&
            current_st.st_ino == cache->host_ino) {
            return cache->fp;
        }
    }

    *replaced = cache->fp;
    cache->fp = NULL;
    cache->host_fd = -1;
    cache->host_identity_valid = false;
    cache->write_out_at_thread_end = false;

    int dup_fd = -1;
#ifdef F_DUPFD_CLOEXEC
    dup_fd = fcntl(host_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0 && errno == EINVAL) {
        dup_fd = -1;
    }
#endif
    if (dup_fd < 0) {
        /* Not dup, whose shim takes a slot, or vprocHostDup: the FILE owns this one. */
        dup_fd = fcntl(host_fd, F_DUPFD, 0);
    }
    if (dup_fd < 0) {
        return vmVprocStreamFallback(std_fd);
    }

    struct stat host_st;
    bool have_host_st = fstat(std_fd, &host_st) == 0;
    FILE *fp = NULL;
#if defined(PSCAL_TARGET_IOS)
    if (vp && have_host_st && strchr(mode, 'r') == NULL &&
        (S_ISFIFO(host_st.st_mode) || S_ISSOCK(host_st.st_mode))) {
        fp = vmVprocPipeOpen(dup_fd, vprocPid(vp));
    } else
#endif
    {
        fp = (fdopen)(dup_fd, mode); /* the thread's, not the task's */
    }
    if (!fp) {
        vprocHostClose(dup_fd);
        return vmVprocStreamFallback(std_fd);
    }
    if (buf_mode >= 0) {
        setvbuf(fp, NULL, buf_mode, 0);
    }
    vprocStreamSkipFlushAll(fp);
    cache->fp = fp;
    cache->host_fd = host_fd;
    if (have_host_st) {
        cache->host_dev = host_st.st_dev;
        cache->host_ino = host_st.st_ino;
        cache->host_identity_valid = true;
        cache->write_out_at_thread_end = S_ISREG(host_st.st_mode) && strchr(mode, 'r') == NULL;
    }
    return fp;
}

static unsigned vmVprocStdioNews(void) {
    return __atomic_load_n(&gVprocStdioNews, __ATOMIC_ACQUIRE);
}

/* What is replaced is written out and closed without LOCK: a thread that has that stream's own lock, in the
 * middle of a write, may be waiting for this one. NEWS as they were before the caller looked at anything. */
static FILE *vmVprocStreamUnderLock(pthread_mutex_t *lock, unsigned news, bool shim, VmVprocStream *cache,
                                    const char *mode, int buf_mode) {
    FILE *replaced = NULL;
    const int kills = vmVprocHoldKills();
    pthread_mutex_lock(lock);
    FILE *fp = shim ? vmVprocStreamOpenShim(cache->std_fd, cache, mode, buf_mode, &replaced)
                    : vmVprocStreamOpen(cache->std_fd, cache, mode, buf_mode, &replaced);
    if (fp == cache->fp) {
        atomic_store(&cache->seen_task, vprocCurrentAddress());
        atomic_store(&cache->seen_news, news);
    }
    pthread_mutex_unlock(lock);
    (void)pthread_setcancelstate(kills, NULL);
    if (replaced) {
        fflush(replaced);
        fclose(replaced);
    }
    return fp;
}

/* The stream, when nothing has happened since it was last looked up. The builtins name these streams several
 * times in each call, and to look one up takes a lock and some system calls. */
static FILE *vmVprocStreamAsBefore(VmVprocStream *cache) {
    const void *task = vprocCurrentAddress();
    if (!task || atomic_load(&cache->seen_news) != vmVprocStdioNews() ||
        atomic_load(&cache->seen_task) != task) {
        return NULL;
    }
    return cache->fp;
}

/* These three are what `stdout`, `stderr` and `stdin` stand for here, and a name leaves errno alone: what goes to
 * stderr often ends in strerror(errno). */
static FILE *vmVprocStdout(void) {
    VmVprocThreadStreams *streams = vmVprocThreadStreams();
    FILE *fp = vmVprocStreamAsBefore(&streams->out);
    if (fp) {
        return fp;
    }
    const int kept = errno;
    const unsigned news = vmVprocStdioNews();
    int buf_mode = pscalRuntimeStdoutIsInteractive() ? _IOLBF : _IOFBF;
    fp = vmVprocStreamUnderLock(&streams->opening, news, false, &streams->out, "w", buf_mode);
    errno = kept;
    return fp;
}

static FILE *vmVprocStderr(void) {
    VmVprocThreadStreams *streams = vmVprocThreadStreams();
    FILE *fp = vmVprocStreamAsBefore(&streams->err);
    if (!fp) {
        const int kept = errno;
        fp = vmVprocStreamUnderLock(&streams->opening, vmVprocStdioNews(), false, &streams->err, "w", _IONBF);
        errno = kept;
    }
    return fp;
}

static FILE *vmVprocStdin(void) {
    VmVprocThreadStreams *streams = vmVprocThreadStreams();
    FILE *fp = vmVprocStreamAsBefore(&streams->redirected_in);
    if (fp || (fp = vmVprocStreamAsBefore(&streams->in))) {
        return fp;
    }
    const int kept = errno;
    const unsigned news = vmVprocStdioNews();
    /* Through the shim whatever fd 0 is: a FILE over a dup of it would stay open after
     * the thread ends, and would block where Ctrl-C cannot reach it. */
    const bool redirected = vprocStdinIsRedirected();
    fp = vmVprocStreamUnderLock(&streams->opening, news, redirected,
                                redirected ? &streams->redirected_in : &streams->in, "r", _IOFBF);
    errno = kept;
    return fp;
}

/* What this thread's program wrote and has not flushed. Nothing else reaches it: see
 * vprocStreamSkipFlushAll. */
void pscalRuntimeVmFlushOutput(void) {
    FILE *out = gVmVprocStdout.fp;
    if (out) {
        fflush(out);
    }
}

/* The FILE to read for `stream`. On fd 0 Read, Readln and Eof must all use one: the stdin
 * that CLike names is a FILE of its own over the same fd 0, shared by every program in the
 * app, and what it buffers the others never see, so a loop of eof(stdin) and scanf lost
 * lines. */
static FILE *vmInputStream(FILE *stream) {
    if (stream && (stream == gVmStdinSharedShim.fp || stream == gVmVprocStdin.fp ||
                   stream == gVmVprocRedirectedStdin.fp)) {
        return vmVprocStdin();
    }
    return stream;
}

/* The same for writing. What a program prints without naming a file waits in its thread's stream, so
 * `writeln(output, ...)` and `fprintf(stdout, ...)` came out before it, and `flush(output)` did nothing. */
static FILE *vmOutputStream(FILE *stream) {
    if (stream && stream == gVmStdoutSharedShim.fp) {
        return vmVprocStdout();
    }
    if (stream && stream == gVmStderrSharedShim.fp) {
        return vmVprocStderr();
    }
    return stream;
}

static bool vmFdMatchesFileIdentity(int fd, int other_fd) {
    if (fd < 0 || other_fd < 0) {
        return false;
    }
    struct stat fd_st;
    struct stat other_st;
    if (fstat(fd, &fd_st) != 0 || fstat(other_fd, &other_st) != 0) {
        return false;
    }
    return fd_st.st_dev == other_st.st_dev && fd_st.st_ino == other_st.st_ino;
}

static bool vmStreamTargetsSharedStdin(FILE *stream) {
    if (!stream) {
        return false;
    }
    if (stream == stdin) {
        return true;
    }
    if (pscalRuntimeVmIsSharedFileStream(stream)) {
        return true;
    }
    int fd = fileno(stream);
    if (fd < 0) {
        return false;
    }
    if (vmFdMatchesFileIdentity(fd, STDIN_FILENO)) {
        return true;
    }
#if defined(PSCAL_TARGET_IOS)
    VProc *vp = vprocCurrent();
    if (vp) {
        int translated = vprocTranslateFd(vp, STDIN_FILENO);
        if (translated >= 0 && vmFdMatchesFileIdentity(fd, vprocTagHostFd(translated))) {
            return true;
        }
    }
    VProcSessionStdio *session = vprocSessionStdioCurrent();
    if (session && !vprocSessionStdioIsDefault(session) &&
        session->stdin_host_fd >= 0 &&
        vmFdMatchesFileIdentity(fd, vprocTagHostFd(session->stdin_host_fd))) {
        return true;
    }
#endif
    return false;
}

static FILE *vmVprocSharedShimStream(VmVprocStream *cache,
                                     const char *mode,
                                     int buf_mode) {
    return vmVprocStreamUnderLock(&gVmSharedShimLock, vmVprocStdioNews(), true, cache, mode, buf_mode);
}

FILE* pscalRuntimeVmStdin(void) {
    return vmVprocSharedShimStream(&gVmStdinSharedShim, "r", _IOFBF);
}

FILE* pscalRuntimeVmStdout(void) {
    return vmVprocSharedShimStream(&gVmStdoutSharedShim, "w", _IONBF);
}

FILE* pscalRuntimeVmStderr(void) {
    return vmVprocSharedShimStream(&gVmStderrSharedShim, "w", _IONBF);
}

bool pscalRuntimeVmIsSharedFileStream(FILE* stream) {
    if (!stream) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    if (stream == stdin || stream == stdout || stream == stderr) {
        return true;
    }
    if (stream == gVmVprocStdin.fp || stream == gVmVprocStdout.fp || stream == gVmVprocStderr.fp ||
        stream == gVmVprocRedirectedStdin.fp) {
        return true;
    }
    if (stream == gVmStdinSharedShim.fp || stream == gVmStdoutSharedShim.fp || stream == gVmStderrSharedShim.fp) {
        return true;
    }
    if (shellRuntimeIsSharedFileStream && shellRuntimeIsSharedFileStream(stream)) {
        return true;
    }
    return false;
#else
    if (shellRuntimeIsSharedFileStream && shellRuntimeIsSharedFileStream(stream)) {
        return true;
    }
    return stream == stdin || stream == stdout || stream == stderr;
#endif
}

#undef stdin
#undef stdout
#undef stderr
#define stdin vmVprocStdin()
#define stdout vmVprocStdout()
#define stderr vmVprocStderr()
#endif

#if !defined(PSCAL_TARGET_IOS)
static bool vmFdMatchesFileIdentity(int fd, int other_fd) {
    if (fd < 0 || other_fd < 0) {
        return false;
    }
    struct stat fd_st;
    struct stat other_st;
    if (fstat(fd, &fd_st) != 0 || fstat(other_fd, &other_st) != 0) {
        return false;
    }
    return fd_st.st_dev == other_st.st_dev && fd_st.st_ino == other_st.st_ino;
}

static bool vmStreamTargetsSharedStdin(FILE *stream) {
    if (!stream) {
        return false;
    }
    if (stream == stdin) {
        return true;
    }
    if (pscalRuntimeVmIsSharedFileStream(stream)) {
        return true;
    }
    int fd = fileno(stream);
    if (fd < 0) {
        return false;
    }
    if (vmFdMatchesFileIdentity(fd, STDIN_FILENO)) {
        return true;
    }
    return false;
}

void pscalRuntimeVmFlushOutput(void) {
}

void *pscalRuntimeVmShareStreams(void) {
    return NULL;
}

void pscalRuntimeVmTakeStreams(void *shared) {
    (void)shared;
}

void pscalRuntimeVmDropStreams(void *shared) {
    (void)shared;
}

static FILE *vmInputStream(FILE *stream) {
    return stream;
}

static FILE *vmOutputStream(FILE *stream) {
    return stream;
}

FILE* pscalRuntimeVmStdin(void) {
    return stdin;
}

FILE* pscalRuntimeVmStdout(void) {
    return stdout;
}

FILE* pscalRuntimeVmStderr(void) {
    return stderr;
}

bool pscalRuntimeVmIsSharedFileStream(FILE* stream) {
    if (!stream) {
        return false;
    }
    if (shellRuntimeIsSharedFileStream && shellRuntimeIsSharedFileStream(stream)) {
        return true;
    }
    return stream == stdin || stream == stdout || stream == stderr;
}
#endif

#if !defined(PSCAL_TARGET_IOS)
/* The FIFOs that vmOpenFile gave out, a bit for each descriptor. A number that something else has now is
 * looked at again when it counts. */
static atomic_ullong gVmOpenedFiles[16];
/* Which of standard output and error have been told not to wait, one bit each. */
static atomic_int gVmOutputLetGo;

void vmLetGoOfPipes(bool output_too) {
    const int before = errno;
    for (int fd = output_too ? STDOUT_FILENO : STDERR_FILENO + 1;
         fd < 64 * (int)(sizeof(gVmOpenedFiles) / sizeof(gVmOpenedFiles[0])); ++fd) {
        const bool output = fd <= STDERR_FILENO;
        struct stat st;
        if ((!output && !(atomic_load(&gVmOpenedFiles[fd / 64]) >> (fd % 64) & 1)) || fstat(fd, &st) != 0 ||
            !(S_ISFIFO(st.st_mode) || (output && S_ISSOCK(st.st_mode)))) {
            continue;
        }
        const int flags = fcntl(fd, F_GETFL);
        if (flags != -1 && !(flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 && output) {
            atomic_fetch_or(&gVmOutputLetGo, 1 << fd);
        }
    }
    errno = before;
}

/* For a signal handler, too. */
static void vmTakeOutputBack(void) {
    const int let_go = atomic_exchange(&gVmOutputLetGo, 0);
    for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; ++fd) {
        const int flags = let_go >> fd & 1 ? fcntl(fd, F_GETFL) : -1;
        if (flags != -1) {
            (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        }
    }
}

void vmLeaveOutputPipes(void) {
    if ((atomic_load(&gVmOutputLetGo) >> STDOUT_FILENO & 1) && ftrylockfile(stdout) == 0) {
        if (fflush(stdout) != 0) {
#if defined(__APPLE__)
            (void)fpurge(stdout);
#else
            __fpurge(stdout);
#endif
        }
        funlockfile(stdout);
    }
    vmTakeOutputBack();
}
#endif

FILE *vmOpenFile(VM *vm, const char *path, const char *mode) {
    if (!vmWaitBegin(vm)) {
        return NULL;
    }
    FILE *file = fopen(path, mode);
    vmWaitEnd(vm);
#if !defined(PSCAL_TARGET_IOS)
    const int fd = file ? fileno(file) : -1;
    struct stat st;
    if (fd >= 0 && fd < 64 * (int)(sizeof(gVmOpenedFiles) / sizeof(gVmOpenedFiles[0])) && fstat(fd, &st) == 0 &&
        S_ISFIFO(st.st_mode)) {
        atomic_fetch_or(&gVmOpenedFiles[fd / 64], 1ull << (fd % 64));
    }
#endif
    return file;
}

/* A read that was broken off leaves its stream marked as failed, and standard input is every thread's. */
static void vmReadBrokenOff(VM *vm, FILE *stream) {
    if (errno == EINTR && ferror(stream) && vmIsEnding(vm)) {
        clearerr(stream);
    }
}

size_t vmReadFile(VM *vm, void *into, size_t size, size_t count, FILE *stream) {
    const size_t wanted = size * count;
    size_t got = 0;
    while (got < wanted && vmWaitBegin(vm)) {
        errno = 0;
        got += fread((char *)into + got, 1, wanted - got, stream);
        vmWaitEnd(vm);
        if (got == wanted || !ferror(stream)) {
            break;
        }
#if defined(PSCAL_TARGET_IOS)
        /* Standard input's read doesn't wait there: see vmInputGetc. */
        const bool empty = errno == EAGAIN;
#else
        const bool empty = false;
#endif
        if (!empty && errno != EINTR) {
            break;
        }
        clearerr(stream);
        if (vmWaitMustUnwind(vm)) {
            errno = EINTR;
            break;
        }
        if (empty) {
            usleep(10 * 1000);
        }
    }
    return size ? got / size : 0;
}

/* fgetc in the same way. */
static int vmReadChar(VM *vm, FILE *stream) {
    if (vmInputHasBuffered(stream)) {
        return fgetc(stream);
    }
    if (!vmWaitBegin(vm)) {
        return EOF;
    }
    int ch = fgetc(stream);
    vmWaitEnd(vm);
    if (ch == EOF) {
        vmReadBrokenOff(vm, stream);
    }
    return ch;
}

/* The last text of a file can wait for a pipe's reader, and a thread that reads the file has its stream
 * until input comes. Nobody waits for the run's lock meanwhile, and Ctrl-C ends the wait: the stream is
 * then left to the end of the program. */
static void vmMaybeCloseFileValue(VM *vm, Value *file_value) {
    if (!file_value || VALUE_TYPE(*file_value) != TYPE_FILE || !AS_FILE(*file_value)) {
        return;
    }
    FILE *fp = AS_FILE(*file_value);
    AS_FILE(*file_value) = NULL;
    const int locks = vmRunLockRelease(vm);
    bool ours = ftrylockfile(fp) == 0;
    for (useconds_t pause_us = 50; !ours && !vmCallInterrupted(vm); ours = ftrylockfile(fp) == 0) {
        usleep(pause_us);
        if (pause_us < 5000) {
            pause_us *= 2;
        }
    }
    if (ours) {
        funlockfile(fp);
        if (pscalRuntimeVmIsSharedFileStream(fp)) {
            fflush(fp);
        } else {
            fclose(fp);
        }
    }
    vmRunLockRetake(vm, locks);
}

#if defined(__APPLE__)
extern void shellRuntimeSetLastStatus(int status) __attribute__((weak_import));
extern void shellRuntimeSetLastStatusSticky(int status) __attribute__((weak_import));
#elif defined(__GNUC__)
extern void shellRuntimeSetLastStatus(int status) __attribute__((weak));
extern void shellRuntimeSetLastStatusSticky(int status) __attribute__((weak));
#else
void shellRuntimeSetLastStatus(int status);
void shellRuntimeSetLastStatusSticky(int status);
#endif

// Maximum number of arguments allowed for write/writeln
#define MAX_WRITE_ARGS_VM 32

/* SDL-backed builtins are registered dynamically when available. */
#ifdef SDL
#include "backend_ast/pscal_sdl_runtime.h"
#define SDL_READKEY_BUFFER_CAPACITY 8
static int gSdlReadKeyBuffer[SDL_READKEY_BUFFER_CAPACITY];
static int gSdlReadKeyBufferStart = 0;
static int gSdlReadKeyBufferCount = 0;

#endif

/* Free Pascal's Crt writes no control sequences when its output is not a
 * terminal: a program's GotoXY, ClrScr or TextColor leave a pipe or a file
 * holding only the text. Pascal programs do the same; the other front ends
 * keep writing them. */
static bool vmShouldBypassTerminalControl(void) {
    return frontendIsPascal() && !pscalRuntimeStdoutIsInteractive();
}

/* The next line of a window begins at the window's left edge, not at the screen's. */
static void windowLineBegins(FILE* stream) {
    if (gWindowLeft > 1 && pscalRuntimeStdoutIsInteractive()) {
        fprintf(stream, "\r\x1B[%dC", gWindowLeft - 1);
    }
}

/* A window makes the terminal scroll only the window's rows, also for whatever runs after the program. */
static volatile PSCAL_THREAD_LOCAL sig_atomic_t gTerminalScrollsRows = 0;
static const char kScrollWholeScreen[] = "\x1B" "7\x1B[r\x1B" "8";  // the cursor would go to the corner without the rest

static int getCursorPosition(int *row, int *col);
static void vmWriteUnlockStream(void *stream);
#include "crt_screen.inc"

/* Several threads may draw: each routine has the screen, and stdout, for itself. */
static Value crtHoldingScreen(Value (*routine)(VM *, int, Value *), VM *vm, int arg_count, Value *args) {
    Value result;
    flockfile(stdout);
    pthread_cleanup_push(vmWriteUnlockStream, stdout);
    result = routine(vm, arg_count, args);
    pthread_cleanup_pop(1);
    return result;
}

static const Value* resolveStringPointerBuiltin(const Value* value) {
    const Value* current = value;
    int depth = 0;
    while (current && VALUE_TYPE(*current) == TYPE_POINTER &&
           PTR_BASE_TYPE_NODE(*current) != STRING_CHAR_PTR_SENTINEL &&
           PTR_BASE_TYPE_NODE(*current) != SERIALIZED_CHAR_PTR_SENTINEL &&
           PTR_BASE_TYPE_NODE(*current) != STRING_LENGTH_SENTINEL &&
           PTR_BASE_TYPE_NODE(*current) != BYTE_ARRAY_PTR_SENTINEL &&
           PTR_BASE_TYPE_NODE(*current) != SHELL_FUNCTION_PTR_SENTINEL &&
           PTR_BASE_TYPE_NODE(*current) != OPAQUE_POINTER_SENTINEL) {
        if (!AS_POINTER(*current)) {
            return NULL;
        }
        current = (const Value*)AS_POINTER(*current);
        if (++depth > 16) {
            return NULL;
        }
    }
    return current;
}

static int builtinValueIsStringLike(const Value* value) {
    if (!value) return 0;
    if (isPascalStringType(VALUE_TYPE(*value))) return 1;
    if (VALUE_TYPE(*value) == TYPE_POINTER) {
        if (PTR_BASE_TYPE_NODE(*value) == STRING_CHAR_PTR_SENTINEL ||
            PTR_BASE_TYPE_NODE(*value) == SERIALIZED_CHAR_PTR_SENTINEL) return 1;
        const Value* resolved = resolveStringPointerBuiltin(value);
        if (!resolved) return 0;
        if (isPascalStringType(VALUE_TYPE(*resolved))) return 1;
        if (VALUE_TYPE(*resolved) == TYPE_POINTER &&
            (PTR_BASE_TYPE_NODE(*resolved) == STRING_CHAR_PTR_SENTINEL ||
             PTR_BASE_TYPE_NODE(*resolved) == SERIALIZED_CHAR_PTR_SENTINEL)) {
            return 1;
        }
    }
    return 0;
}

static const char* builtinValueToCString(const Value* value) {
    if (!value) return NULL;
    if (isPascalStringType(VALUE_TYPE(*value))) return AS_STRING(*value) ? AS_STRING(*value) : "";
    if (VALUE_TYPE(*value) == TYPE_POINTER) {
        if (PTR_BASE_TYPE_NODE(*value) == STRING_CHAR_PTR_SENTINEL ||
            PTR_BASE_TYPE_NODE(*value) == SERIALIZED_CHAR_PTR_SENTINEL) {
            return (const char*)AS_POINTER(*value);
        }
        const Value* resolved = resolveStringPointerBuiltin(value);
        if (!resolved) return NULL;
        if (isPascalStringType(VALUE_TYPE(*resolved))) {
            return AS_STRING(*resolved) ? AS_STRING(*resolved) : "";
        }
        if (VALUE_TYPE(*resolved) == TYPE_POINTER &&
            (PTR_BASE_TYPE_NODE(*resolved) == STRING_CHAR_PTR_SENTINEL ||
             PTR_BASE_TYPE_NODE(*resolved) == SERIALIZED_CHAR_PTR_SENTINEL)) {
            return (const char*)AS_POINTER(*resolved);
        }
    }
    return NULL;
}

static bool valueIsByteCompatible(const Value* value) {
    if (!value) {
        return false;
    }
    switch (VALUE_TYPE(*value)) {
        case TYPE_BYTE:
        case TYPE_UINT8:
        case TYPE_INT8:
        case TYPE_CHAR:
        case TYPE_BOOLEAN:
            return true;
        default:
            return false;
    }
}

static unsigned char valueToByte(const Value* value) {
    if (!value) {
        return 0;
    }
    switch (VALUE_TYPE(*value)) {
        case TYPE_CHAR:
            return (unsigned char)AS_CHAR(*value);
        case TYPE_BOOLEAN:
            return VAL_INT(*value) ? 1u : 0u;
        default:
            if (IS_INTLIKE(*value)) {
                return (unsigned char)AS_INTEGER(*value);
            }
            return 0u;
    }
}

/* A WideChar as the two bytes it has in Pascal; a character past U+FFFF, which PSCAL can hold in one, has none. */
static uint16_t wideCharUnit(const Value* value) {
    long long code = VALUE_TYPE(*value) == TYPE_WIDECHAR || VALUE_TYPE(*value) == TYPE_CHAR ? (long long)AS_CHAR(*value)
                     : IS_INTLIKE(*value) ? AS_INTEGER(*value) : 0;
    return code > 0xFFFF ? 0xFFFD : (uint16_t)code;
}

static bool writeBinaryElement(FILE* stream, const Value* rawValue, VarType elementType,
                               size_t elementSize, int* outErrno) {
    if (!stream || !rawValue) {
        return false;
    }

    const Value* value = rawValue;
    if (VALUE_TYPE(*value) == TYPE_POINTER && AS_POINTER(*value)) {
        value = (const Value*)AS_POINTER(*value);
    }
    // An enum's AS_INTEGER is 0; what goes in the file is its ordinal
    // (`file of Color` used to come out all zero bytes).
    Value ordinal_value;
    if (VALUE_TYPE(*value) == TYPE_ENUM) {
        ordinal_value = makeInt(AS_ENUM(*value).ordinal);
        value = &ordinal_value;
    }

    unsigned char buffer[sizeof(long double)] = {0};
    size_t bytes = 0;

    switch (elementType) {
        case TYPE_CHAR:
        case TYPE_BOOLEAN:
        case TYPE_BYTE:
        case TYPE_UINT8:
        case TYPE_INT8:
            buffer[0] = valueToByte(value);
            bytes = 1;
            break;
        case TYPE_INT16: {
            int16_t v = (int16_t)(IS_INTLIKE(*value) ? AS_INTEGER(*value)
                                 : (isRealType(VALUE_TYPE(*value)) ? (long long)AS_REAL(*value) : 0));
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_WIDECHAR: {
            uint16_t v = wideCharUnit(value);
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_UINT16:
        case TYPE_WORD: {
            uint16_t v = (uint16_t)(IS_INTLIKE(*value) ? AS_INTEGER(*value)
                                   : (isRealType(VALUE_TYPE(*value)) ? (long long)AS_REAL(*value) : 0));
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_INT32: {
            int32_t v = (int32_t)(IS_INTLIKE(*value) ? AS_INTEGER(*value)
                                 : (isRealType(VALUE_TYPE(*value)) ? (long long)AS_REAL(*value) : 0));
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_UINT32:
        case TYPE_ENUM: {
            uint32_t v = (uint32_t)(IS_INTLIKE(*value) ? AS_INTEGER(*value)
                                     : (isRealType(VALUE_TYPE(*value)) ? (long long)AS_REAL(*value) : 0));
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_INT64: {
            int64_t v = (int64_t)(IS_INTLIKE(*value) ? AS_INTEGER(*value)
                                 : (isRealType(VALUE_TYPE(*value)) ? (long long)AS_REAL(*value) : 0));
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_UINT64: {
            uint64_t v = (uint64_t)(IS_INTLIKE(*value) ? AS_INTEGER(*value)
                                     : (isRealType(VALUE_TYPE(*value)) ? (unsigned long long)AS_REAL(*value) : 0u));
            memcpy(buffer, &v, sizeof(v));
            bytes = sizeof(v);
            break;
        }
        case TYPE_FLOAT: {
            float f = IS_NUMERIC(*value) ? asFlt(*value) : 0.0f;
            memcpy(buffer, &f, sizeof(f));
            bytes = sizeof(f);
            break;
        }
        case TYPE_DOUBLE: {
            double d = IS_NUMERIC(*value) ? asDbl(*value) : 0.0;
            memcpy(buffer, &d, sizeof(d));
            bytes = sizeof(d);
            break;
        }
        case TYPE_LONG_DOUBLE: {
            long double ld = isRealType(VALUE_TYPE(*value)) ? AS_REAL(*value)
                                 : (IS_INTLIKE(*value) ? (long double)AS_INTEGER(*value) : 0.0L);
            memcpy(buffer, &ld, sizeof(ld));
            bytes = sizeof(ld);
            break;
        }
        default:
            return false;
    }

    if (elementSize > 0 && elementSize != bytes) {
        if (elementSize > sizeof(buffer)) {
            return false;
        }
        if (elementSize > bytes) {
            memset(buffer + bytes, 0, elementSize - bytes);
        }
        bytes = elementSize;
    }

    errno = 0;
    size_t written = fwrite(buffer, 1, bytes, stream);
    if (written != bytes) {
        if (outErrno) {
            *outErrno = errno ? errno : 1;
        }
        return false;
    }
    if (outErrno) {
        *outErrno = 0;
    }
    return true;
}

/* The reading half of writeBinaryElement: one element of a typed file
 * (`file of Integer`, `file of Color`, ...) in the same fixed-size native
 * layout. Read used to parse these files as text and came back with 0 for
 * every element. A short read (end of file) reports IOResult 100, as in
 * Turbo/Free Pascal. */
static bool builtinSetEnumOrdinal(Value* dst, long long ordinal);

static bool readBinaryElement(VM* vm, FILE* stream, Value* dst, VarType elementType,
                              size_t elementSize, int* outErrno) {
    if (outErrno) *outErrno = 0;
    if (!stream || !dst || elementSize == 0 || elementSize > sizeof(long double)) {
        if (outErrno) *outErrno = 1;
        return false;
    }
    unsigned char buffer[sizeof(long double)] = {0};
    errno = 0;
    size_t got = vmReadFile(vm, buffer, 1, elementSize, stream);
    if (got != elementSize) {
        if (outErrno) *outErrno = ferror(stream) ? (errno ? errno : 1) : 100;
        return false;
    }

    bool is_real = false;
    long long ival = 0;
    long double rval = 0.0L;
    switch (elementType) {
        case TYPE_INT8:   { int8_t v;   memcpy(&v, buffer, sizeof(v)); ival = v; break; }
        case TYPE_INT16:  { int16_t v;  memcpy(&v, buffer, sizeof(v)); ival = v; break; }
        case TYPE_INT32:  { int32_t v;  memcpy(&v, buffer, sizeof(v)); ival = v; break; }
        case TYPE_INT64:  { int64_t v;  memcpy(&v, buffer, sizeof(v)); ival = v; break; }
        case TYPE_CHAR:
        case TYPE_BOOLEAN:
        case TYPE_BYTE:
        case TYPE_UINT8:  ival = buffer[0]; break;
        case TYPE_WIDECHAR:
        case TYPE_UINT16:
        case TYPE_WORD:   { uint16_t v; memcpy(&v, buffer, sizeof(v)); ival = v; break; }
        case TYPE_UINT32:
        case TYPE_ENUM:   { uint32_t v; memcpy(&v, buffer, sizeof(v)); ival = v; break; }
        case TYPE_UINT64: { uint64_t v; memcpy(&v, buffer, sizeof(v)); ival = (long long)v; break; }
        case TYPE_FLOAT:  { float f;    memcpy(&f, buffer, sizeof(f)); rval = f; is_real = true; break; }
        case TYPE_DOUBLE: { double d;   memcpy(&d, buffer, sizeof(d)); rval = d; is_real = true; break; }
        case TYPE_LONG_DOUBLE: { long double ld; memcpy(&ld, buffer, sizeof(ld)); rval = ld; is_real = true; break; }
        default:
            if (outErrno) *outErrno = 1;
            return false;
    }

    VarType dst_type = VALUE_TYPE(*dst);
    if (dst_type == TYPE_ENUM) {
        if (is_real || !builtinSetEnumOrdinal(dst, ival)) {
            if (outErrno) *outErrno = 1;
            return false;
        }
        return true;
    }
    if (isRealType(dst_type)) {
        SET_REAL_VALUE(dst, is_real ? rval : (long double)ival);
        return true;
    }
    if (is_real) {
        if (outErrno) *outErrno = 1;
        return false;
    }
    if (dst_type == TYPE_WIDECHAR) {
        *dst = makeWideChar((int)ival);
        return true;
    }
    if (dst_type == TYPE_CHAR) {
        SET_CHAR_VALUE(dst, (unsigned char)ival);
        SET_INT_VALUE(dst, AS_CHAR(*dst));
        return true;
    }
    if (dst_type == TYPE_BOOLEAN) {
        SET_INT_VALUE(dst, ival != 0 ? 1 : 0);
        return true;
    }
    if (IS_INTLIKE(*dst)) {
        SET_INT_VALUE(dst, ival);
        return true;
    }
    if (outErrno) *outErrno = 1;
    return false;
}

static bool builtinRebindStringValue(Value* dst, const char* text, size_t len);
static bool builtinSizeForVarType(VarType type, long long *out_bytes);

/* ---- Typed files of records ----
 * A record element is its fields in order, each as a scalar element of its
 * own type is (writeBinaryElement), a nested record as its fields, and a
 * string as Free Pascal writes a ShortString: a length byte, then string[N]'s
 * N bytes (255 for a string with no length). */

static int typedStringCapacity(const Value* v) {
    int cap = isPascalStringType(VALUE_TYPE(*v)) ? STRING_MAX_LENGTH(*v) : -1;
    if (cap <= 0 || cap > 255) cap = 255;
    return cap;
}

static VarType typedFieldType(const FieldValue* f, const Value* v) {
    VarType t = f->declared_type;
    if (t == TYPE_VOID || t == TYPE_UNKNOWN) t = VALUE_TYPE(*v);
    if (VALUE_TYPE(*v) == TYPE_RECORD) t = TYPE_RECORD;
    if (isPascalStringType(VALUE_TYPE(*v))) t = TYPE_STRING;
    return t;
}

/* A record of fixed bytes (no AnsiString or dynamic array field, the only
 * kind Free Pascal allows in a typed file) takes Free Pascal's layout,
 * padding included, as SizeOf measures it; the walks below lay out any
 * other field for field. */
static bool pascalValueLayout(const Value *v, AST *type_def, int depth, long long *size, long long *align);

static bool overlayEncodableAt(const Value *v, AST *type_def, int depth, bool allowPointers);

static bool typedRecordFpcBytes(const Value* rec, long long* out) {
    long long align = 1;
    return overlayEncodableAt(rec, NULL, 0, true) && pascalValueLayout(rec, NULL, 0, out, &align) && *out > 0;
}

static bool typedRecordSize(const Value* rec, long long* out) {
    if (typedRecordFpcBytes(rec, out)) return true;
    long long total = 0;
    for (FieldValue* f = AS_RECORD(*rec); f; f = f->next) {
        const Value* v = fieldValueStorageConst(f);
        VarType t = typedFieldType(f, v);
        long long n = 0;
        if (t == TYPE_RECORD) {
            if (!typedRecordSize(v, &n)) return false;
        } else if (t == TYPE_STRING) {
            n = 1 + typedStringCapacity(v);
        } else if (t == TYPE_ENUM) {
            n = 4;
        } else if (!builtinSizeForVarType(t, &n) || n <= 0 || (size_t)n > sizeof(long double)) {
            return false;
        }
        total += n;
    }
    *out = total;
    return true;
}

static bool typedWriteRecord(FILE* stream, const Value* rec, int* outErrno) {
    long long fpcBytes = 0;
    if (typedRecordFpcBytes(rec, &fpcBytes)) {
        uint8_t* buf = (uint8_t*)calloc((size_t)fpcBytes, 1);
        if (!buf) { if (outErrno) *outErrno = 1; return false; }
        pscalOverlayEncode(rec, NULL, buf, fpcBytes);
        bool ok = fwrite(buf, 1, (size_t)fpcBytes, stream) == (size_t)fpcBytes;
        if (!ok && outErrno) *outErrno = errno ? errno : 1;
        free(buf);
        return ok;
    }
    /* Every variant field reads the part's bytes, so the arms written agree
     * and read back to the same bytes. */
    pscalRecordOverlaySync(PSCAL_VALUE_PTR(*rec, RecordObj));
    for (FieldValue* f = AS_RECORD(*rec); f; f = f->next) {
        const Value* v = fieldValueStorageConst(f);
        VarType t = typedFieldType(f, v);
        if (t == TYPE_RECORD) {
            if (!typedWriteRecord(stream, v, outErrno)) return false;
        } else if (t == TYPE_STRING) {
            int cap = typedStringCapacity(v);
            const char* text = AS_STRING(*v) ? AS_STRING(*v) : "";
            size_t len = strlen(text);
            if (len > (size_t)cap) len = (size_t)cap;
            unsigned char buf[256] = {0};
            buf[0] = (unsigned char)len;
            memcpy(buf + 1, text, len);
            if (fwrite(buf, 1, (size_t)cap + 1, stream) != (size_t)cap + 1) {
                if (outErrno) *outErrno = errno ? errno : 1;
                return false;
            }
        } else {
            long long n = 4;
            if (t != TYPE_ENUM && !builtinSizeForVarType(t, &n)) return false;
            if (!writeBinaryElement(stream, v, t == TYPE_ENUM ? TYPE_UINT32 : t, (size_t)n, outErrno)) {
                return false;
            }
        }
    }
    return true;
}

static bool typedReadRecord(VM* vm, FILE* stream, Value* rec, int* outErrno) {
    long long fpcBytes = 0;
    if (typedRecordFpcBytes(rec, &fpcBytes)) {
        uint8_t* buf = (uint8_t*)calloc((size_t)fpcBytes, 1);
        if (!buf) { if (outErrno) *outErrno = 1; return false; }
        bool ok = vmReadFile(vm, buf, 1, (size_t)fpcBytes, stream) == (size_t)fpcBytes;
        if (ok) {
            pscalOverlayDecode(rec, NULL, buf, fpcBytes);
        } else if (outErrno) {
            *outErrno = ferror(stream) ? (errno ? errno : 1) : 100; /* Disk read error */
        }
        free(buf);
        return ok;
    }
    for (FieldValue* f = AS_RECORD(*rec); f; f = f->next) {
        Value* v = fieldValueStorage(f);
        VarType t = typedFieldType(f, v);
        if (t == TYPE_RECORD) {
            if (!typedReadRecord(vm, stream, v, outErrno)) return false;
        } else if (t == TYPE_STRING) {
            int cap = typedStringCapacity(v);
            unsigned char buf[256];
            if (vmReadFile(vm, buf, 1, (size_t)cap + 1, stream) != (size_t)cap + 1) {
                if (outErrno) *outErrno = ferror(stream) ? (errno ? errno : 1) : 100; /* Disk read error */
                return false;
            }
            size_t len = buf[0];
            if (len > (size_t)cap) len = (size_t)cap;
            if (!builtinRebindStringValue(v, (const char*)buf + 1, len)) return false;
        } else {
            long long n = 4;
            if (t != TYPE_ENUM && !builtinSizeForVarType(t, &n)) return false;
            if (!readBinaryElement(vm, stream, v, t, (size_t)n, outErrno)) return false;
        }
    }
    return true;
}

/* The bytes one element of a typed file takes, or 0 when its element type
 * has no binary layout here; a file of records learns its size from a value
 * of the record type, then keeps it. */
/* An element of a typed file of an array (`file of array[1..4] of Byte`)
 * takes Free Pascal's layout, the bytes SizeOf counts. */
static bool typedWriteFixed(FILE* stream, const Value* v, Value* file, int* outErrno) {
    long long n = 0;
    if (!v || VALUE_TYPE(*v) != TYPE_ARRAY || !typedRecordFpcBytes(v, &n)) {
        if (outErrno) *outErrno = 1;
        return false;
    }
    uint8_t* buf = (uint8_t*)calloc((size_t)n, 1);
    if (!buf) { if (outErrno) *outErrno = 1; return false; }
    pscalOverlayEncode(v, NULL, buf, n);
    errno = 0;
    bool ok = fwrite(buf, 1, (size_t)n, stream) == (size_t)n;
    if (!ok && outErrno) *outErrno = errno ? errno : 101; /* Disk write error */
    free(buf);
    if (ok && file && !FILE_RECORD_SIZE_EXPLICIT(*file) && n <= INT_MAX) {
        FILE_RECORD_SIZE(*file) = (int)n;
        FILE_RECORD_SIZE_EXPLICIT(*file) = true;
    }
    return ok;
}

static bool typedReadFixed(VM* vm, FILE* stream, Value* dst, int* outErrno) {
    long long n = 0;
    if (!dst || VALUE_TYPE(*dst) != TYPE_ARRAY || !typedRecordFpcBytes(dst, &n)) {
        if (outErrno) *outErrno = 1;
        return false;
    }
    uint8_t* buf = (uint8_t*)calloc((size_t)n, 1);
    if (!buf) { if (outErrno) *outErrno = 1; return false; }
    errno = 0;
    bool ok = vmReadFile(vm, buf, 1, (size_t)n, stream) == (size_t)n;
    if (ok) {
        pscalOverlayDecode(dst, NULL, buf, n);
    } else if (outErrno) {
        *outErrno = ferror(stream) ? (errno ? errno : 1) : 100; /* Disk read error */
    }
    free(buf);
    return ok;
}

/* A typed file of strings (`file of string[N]`, `file of ShortString`)
 * holds each element as Free Pascal lays out a ShortString: a length byte
 * and N characters, zero padded. Returns N (255 for a plain string), or 0
 * for a file of anything else; records N + 1 as the file's record size. */
static int typedFileStringCap(Value* file) {
    if (!file || VALUE_TYPE(*file) != TYPE_FILE || !frontendIsPascal() ||
        FILE_ELEMENT_TYPE(*file) != TYPE_STRING) {
        return 0;
    }
    int cap = 255;
    AST* d = FILE_ELEMENT_TYPE_DEF(*file);
    for (int hops = 0; d && hops < 16; hops++) {
        if (d->type == AST_TYPE_DECL && d->left) d = d->left;
        else if (d->type == AST_TYPE_REFERENCE && d->right && d->right != d) d = d->right;
        else break;
    }
    if (d && d->right && d->right->type == AST_NUMBER && d->right->token && d->right->token->value) {
        int n = atoi(d->right->token->value);
        if (n >= 1 && n <= 255) cap = n;
    }
    FILE_RECORD_SIZE(*file) = cap + 1;
    FILE_RECORD_SIZE_EXPLICIT(*file) = true;
    return cap;
}

static bool typedWriteString(FILE* stream, const Value* v, int cap, int* outErrno) {
    unsigned char buf[256];
    memset(buf, 0, sizeof(buf));
    char letter[5];
    const char* text = v ? valueText(v, letter) : NULL;
    size_t len = text ? strlen(text) : 0;
    if (len > (size_t)cap) len = (size_t)cap;
    buf[0] = (unsigned char)len;
    memcpy(buf + 1, text, len);
    errno = 0;
    if (fwrite(buf, 1, (size_t)cap + 1, stream) != (size_t)cap + 1) {
        if (outErrno) *outErrno = errno ? errno : 101; /* Disk write error */
        return false;
    }
    return true;
}

static bool typedReadString(VM* vm, FILE* stream, Value* dst, int cap, int* outErrno) {
    unsigned char buf[256];
    errno = 0;
    if (vmReadFile(vm, buf, 1, (size_t)cap + 1, stream) != (size_t)cap + 1) {
        if (outErrno) *outErrno = ferror(stream) ? (errno ? errno : 1) : 100; /* Disk read error */
        return false;
    }
    size_t len = buf[0];
    if (len > (size_t)cap) len = (size_t)cap;
    if (VALUE_TYPE(*dst) == TYPE_NIL) {
        SET_VALUE_TYPE(dst, TYPE_STRING);
        pscalStringEnsureObj(dst);
        AS_STRING(*dst) = NULL;
    }
    return builtinRebindStringValue(dst, (const char*)buf + 1, len);
}

static long long typedFileElementBytes(Value* file) {
    if (!file || VALUE_TYPE(*file) != TYPE_FILE) return 0;
    VarType et = FILE_ELEMENT_TYPE(*file);
    int scap = typedFileStringCap(file);
    if (scap > 0) return scap + 1;
    if (et == TYPE_ARRAY && frontendIsPascal()) {
        if (FILE_RECORD_SIZE_EXPLICIT(*file) && FILE_RECORD_SIZE(*file) > 0) return FILE_RECORD_SIZE(*file);
        if (!FILE_ELEMENT_TYPE_DEF(*file)) return 0;
        Value probe = makeValueForType(TYPE_ARRAY, FILE_ELEMENT_TYPE_DEF(*file), NULL);
        long long n = 0;
        bool ok = VALUE_TYPE(probe) == TYPE_ARRAY && typedRecordFpcBytes(&probe, &n) && n > 0 && n <= INT_MAX;
        freeValue(&probe);
        if (!ok) return 0;
        FILE_RECORD_SIZE(*file) = (int)n;
        FILE_RECORD_SIZE_EXPLICIT(*file) = true;
        return n;
    }
    if (et == TYPE_RECORD && FILE_ELEMENT_TYPE_DEF(*file)) {
        if (FILE_RECORD_SIZE_EXPLICIT(*file) && FILE_RECORD_SIZE(*file) > 0) return FILE_RECORD_SIZE(*file);
        Value probe = makeValueForType(TYPE_RECORD, FILE_ELEMENT_TYPE_DEF(*file), NULL);
        long long n = 0;
        bool ok = VALUE_TYPE(probe) == TYPE_RECORD && typedRecordSize(&probe, &n) && n > 0 && n <= INT_MAX;
        freeValue(&probe);
        if (!ok) return 0;
        FILE_RECORD_SIZE(*file) = (int)n;
        FILE_RECORD_SIZE_EXPLICIT(*file) = true;
        return n;
    }
    return 0;
}

static bool readToken(VM* vm, FILE* stream, char* buffer, size_t bufferSize) {
    if (!stream || !buffer || bufferSize == 0 || !vmWaitBegin(vm)) {
        return false;
    }
    const bool got = fscanf(stream, "%1023s", buffer) == 1;
    vmWaitEnd(vm);
    if (!got) {
        vmReadBrokenOff(vm, stream);
    }
    return got;
}

/* Store freshly read text in a string variable by rebinding it to a new
 * StringObj, never by rewriting the buffer of the one it holds: string
 * Values share their StringObj (copy-on-write), so a rewrite in place
 * changed every other variable holding the same text. This Value's
 * reference to the previous object is released -- not leaked, and not
 * freed out from under any other holder. A string[N] target keeps its N:
 * the text is cut to N bytes and the buffer allocated at N + 1, the size
 * fixed-length assignment later copies into. Takes `len` bytes of `text`. */
static bool builtinRebindStringValue(Value* dst, const char* text, size_t len) {
    if (!dst) {
        return false;
    }
    VarType type = (VALUE_TYPE(*dst) == TYPE_UNICODE_STRING) ? TYPE_UNICODE_STRING : TYPE_STRING;
    StringObj* old = isPascalStringType(VALUE_TYPE(*dst)) ? PSCAL_VALUE_PTR(*dst, StringObj) : NULL;
    int max_length = old ? old->max_length : -1;
    if (max_length > 0 && len > (size_t)max_length) {
        len = (size_t)max_length;
    }
    size_t alloc_len = (max_length > 0) ? (size_t)max_length + 1 : len + 1;
    char* buffer = (char*)malloc(alloc_len);
    if (!buffer) {
        return false;
    }
    if (len > 0) {
        memcpy(buffer, text, len);
    }
    buffer[len] = '\0';
    StringObj* fresh = pscalStringObjCreate(max_length, type);
    fresh->buffer = buffer;
    pthread_mutex_lock(&value_cell_mutex);
    PSCAL_VALUE_FIELD(*dst, type) = type;
    pscalValueSetHeapPtrBits(dst, fresh);
    pthread_mutex_unlock(&value_cell_mutex);
    if (old) {
        pscalObjRelease(&old->header);
    }
    return true;
}

/* Set an enum variable's ordinal, range-checked against its type. The
 * variable gets a fresh EnumObj rather than having the shared one edited. */
static bool builtinSetEnumOrdinal(Value* dst, long long ordinal) {
    if (!dst || VALUE_TYPE(*dst) != TYPE_ENUM) {
        return false;
    }
    if (ordinal < 0 || ordinal > INT_MAX ||
        (ENUM_META(*dst) && ordinal >= ENUM_META(*dst)->member_count)) {
        return false;
    }
    if (AS_ENUM(*dst).ordinal == (int)ordinal) {
        return true;
    }
    Value fresh = makeEnum(AS_ENUM(*dst).enum_name, (int)ordinal);
    ENUM_META(fresh) = ENUM_META(*dst);
    ENUM_TYPE_DEF(fresh) = ENUM_TYPE_DEF(*dst);
    Value old = *dst;
    pthread_mutex_lock(&value_cell_mutex);
    *dst = fresh;
    pthread_mutex_unlock(&value_cell_mutex);
    freeValue(&old);
    return true;
}

/* Records and arrays written to (and read back from) a non-binary file go
 * through the two functions below as a sequence of space-separated tokens.
 *
 * Strings are written quoted, Pascal-literal style: 'Ada Lovelace', with an
 * embedded quote doubled ('it''s') and the empty string as ''. Written raw,
 * a string with a space came back as its first word and every later field
 * shifted (an empty string shifted them all). The quoted form reads back
 * whatever was written, including spaces and line breaks, and still reads
 * the old unquoted form, so files written before this change load as they
 * did.
 *
 * Pointer fields are refused: the old code followed them, so writing one
 * node of a cyclic list recursed until the stack overflowed, and a nil
 * pointer field failed anyway. Only the outermost value (a VAR argument)
 * is dereferenced. */
static bool writeStructuredValueInner(FILE* stream, const Value* value);
static bool readStructuredValueInner(VM* vm, FILE* stream, Value* value);

static bool writeQuotedString(FILE* stream, const char* text) {
    if (fputc('\'', stream) == EOF) return false;
    for (const char* c = text; *c; ++c) {
        if (*c == '\'' && fputc('\'', stream) == EOF) return false;
        if (fputc((unsigned char)*c, stream) == EOF) return false;
    }
    return fputs("' ", stream) != EOF;
}

static bool readStructuredString(VM* vm, FILE* stream, Value* value) {
    int ch;
    do {
        ch = vmReadChar(vm, stream);
    } while (ch != EOF && isspace(ch));
    if (ch == EOF) {
        return false;
    }
    size_t len = 0, cap = 64;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        return false;
    }
    bool quoted = (ch == '\'');
    if (quoted) {
        for (;;) {
            ch = vmReadChar(vm, stream);
            if (ch == EOF) {
                free(buf);
                return false; // unterminated
            }
            if (ch == '\'') {
                int next = vmReadChar(vm, stream);
                if (next != '\'') {
                    if (next != EOF) ungetc(next, stream);
                    break;
                }
            }
            if (len + 1 >= cap) {
                char* grown = (char*)realloc(buf, cap * 2);
                if (!grown) { free(buf); return false; }
                buf = grown;
                cap *= 2;
            }
            buf[len++] = (char)ch;
        }
    } else {
        // Legacy unquoted token: up to the next whitespace.
        while (ch != EOF && !isspace(ch)) {
            if (len + 1 >= cap) {
                char* grown = (char*)realloc(buf, cap * 2);
                if (!grown) { free(buf); return false; }
                buf = grown;
                cap *= 2;
            }
            buf[len++] = (char)ch;
            ch = vmReadChar(vm, stream);
        }
        if (ch != EOF) ungetc(ch, stream);
    }
    bool ok = builtinRebindStringValue(value, buf, len);
    free(buf);
    return ok;
}

static bool writeStructuredValue(FILE* stream, const Value* rawValue) {
    if (!stream || !rawValue) {
        return false;
    }

    const Value* value = rawValue;
    if (VALUE_TYPE(*value) == TYPE_POINTER && AS_POINTER(*value)) {
        value = (const Value*)AS_POINTER(*value);
    }
    return writeStructuredValueInner(stream, value);
}

static bool writeStructuredValueInner(FILE* stream, const Value* value) {
    switch (VALUE_TYPE(*value)) {
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_WORD:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
            return fprintf(stream, "%lld ", (long long)AS_INTEGER(*value)) > 0;
        case TYPE_ENUM:
            // AS_INTEGER is 0 for an enum; its value is the ordinal.
            return fprintf(stream, "%d ", AS_ENUM(*value).ordinal) > 0;
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE:
            return fprintf(stream, "%.17Lg ", (long double)AS_REAL(*value)) > 0;
        case TYPE_CHAR:
            return fprintf(stream, "%u ", (unsigned int)(unsigned char)AS_CHAR(*value)) > 0;
        case TYPE_STRING:
            return writeQuotedString(stream, AS_STRING(*value) ? AS_STRING(*value) : "");
        case TYPE_ARRAY: {
            int total = calculateArrayTotalSize(value);
            // arrayUsesPackedBytes must be checked before AS_ARRAY(*value):
            // raw/elements are a union inside ArrayObj (VM 2.0 Phase 4e/4f),
            // so AS_ARRAY(*value) is non-NULL for a packed array too (same
            // bits as .raw) -- a plain truthiness check can no longer tell
            // packed and non-packed storage apart.
            if (total < 0 || arrayUsesPackedBytes(value) || !AS_ARRAY(*value)) {
                return false;
            }
            for (int i = 0; i < total; ++i) {
                if (!writeStructuredValueInner(stream, &AS_ARRAY(*value)[i])) {
                    return false;
                }
            }
            return true;
        }
        case TYPE_RECORD: {
            const Value* seen_storage[128];
            int seen_count = 0;
            for (FieldValue* field = AS_RECORD(*value); field; field = field->next) {
                const Value* fieldValue = fieldValueStorageConst(field);
                bool already_seen = false;
                for (int i = 0; i < seen_count; ++i) {
                    if (seen_storage[i] == fieldValue) {
                        already_seen = true;
                        break;
                    }
                }
                if (already_seen) {
                    continue;
                }
                if (seen_count < (int)(sizeof(seen_storage) / sizeof(seen_storage[0]))) {
                    seen_storage[seen_count++] = fieldValue;
                }
                if (!writeStructuredValueInner(stream, fieldValue)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

static bool readStructuredValue(VM* vm, FILE* stream, Value* rawValue) {
    if (!stream || !rawValue) {
        return false;
    }

    Value* value = rawValue;
    if (VALUE_TYPE(*value) == TYPE_POINTER && AS_POINTER(*value)) {
        value = (Value*)AS_POINTER(*value);
    }
    return readStructuredValueInner(vm, stream, value);
}

static bool readStructuredValueInner(VM* vm, FILE* stream, Value* value) {
    char token[1024];
    // Strings, records and static arrays are filled in place (recursively,
    // field by field), so unshare each level before writing into it: copies
    // made by assignment or a by-value parameter share these payloads by
    // reference count and would otherwise change too.
    vmOwnCellForWrite(vm, value);
    switch (VALUE_TYPE(*value)) {
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_WORD:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_ENUM: {
            if (!readToken(vm, stream, token, sizeof(token))) return false;
            errno = 0;
            char* endp = NULL;
            long long parsed = strtoll(token, &endp, 10);
            if (endp == token || errno == ERANGE) return false;
            if (VALUE_TYPE(*value) == TYPE_ENUM) {
                // SET_INT_VALUE is a no-op on an enum.
                return builtinSetEnumOrdinal(value, parsed);
            }
            SET_INT_VALUE(value, parsed);
            return true;
        }
        case TYPE_FLOAT:
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE: {
            if (!readToken(vm, stream, token, sizeof(token))) return false;
            errno = 0;
            char* endp = NULL;
            long double parsed = strtold(token, &endp);
            if (endp == token || errno == ERANGE) return false;
            SET_REAL_VALUE(value, parsed);
            return true;
        }
        case TYPE_CHAR: {
            if (!readToken(vm, stream, token, sizeof(token))) return false;
            errno = 0;
            char* endp = NULL;
            long long parsed = strtoll(token, &endp, 10);
            if (endp != token && errno != ERANGE) {
                SET_CHAR_VALUE(value, (unsigned char)parsed);
                SET_INT_VALUE(value, AS_CHAR(*value));
                return true;
            }
            SET_CHAR_VALUE(value, (unsigned char)token[0]);
            SET_INT_VALUE(value, AS_CHAR(*value));
            return true;
        }
        case TYPE_STRING:
            return readStructuredString(vm, stream, value);
        case TYPE_ARRAY: {
            int total = calculateArrayTotalSize(value);
            // See writeStructuredValue's matching comment: arrayUsesPackedBytes
            // must be checked before AS_ARRAY(*value) now that raw/elements
            // are a union inside ArrayObj.
            if (total < 0 || arrayUsesPackedBytes(value) || !AS_ARRAY(*value)) {
                return false;
            }
            for (int i = 0; i < total; ++i) {
                if (!readStructuredValueInner(vm, stream, &AS_ARRAY(*value)[i])) {
                    return false;
                }
            }
            return true;
        }
        case TYPE_RECORD: {
            Value* seen_storage[128];
            int seen_count = 0;
            for (FieldValue* field = AS_RECORD(*value); field; field = field->next) {
                Value* fieldValue = fieldValueStorage(field);
                bool already_seen = false;
                for (int i = 0; i < seen_count; ++i) {
                    if (seen_storage[i] == fieldValue) {
                        already_seen = true;
                        break;
                    }
                }
                if (already_seen) {
                    continue;
                }
                if (seen_count < (int)(sizeof(seen_storage) / sizeof(seen_storage[0]))) {
                    seen_storage[seen_count++] = fieldValue;
                }
                if (!readStructuredValueInner(vm, stream, fieldValue)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

static void assignByteToValue(Value* target, unsigned char byte) {
    if (!target) {
        return;
    }
    switch (VALUE_TYPE(*target)) {
        case TYPE_CHAR:
            SET_CHAR_VALUE(target, (unsigned char)byte);
            SET_INT_VALUE(target, AS_CHAR(*target));
            break;
        case TYPE_BOOLEAN:
            SET_INT_VALUE(target, byte ? 1 : 0);
            break;
        default:
            SET_INT_VALUE(target, byte);
            break;
    }
}

static void assignCountToResult(Value* slot, long long count) {
    if (!slot) {
        return;
    }
    if (VALUE_TYPE(*slot) == TYPE_POINTER && AS_POINTER(*slot)) {
        assignCountToResult((Value*)AS_POINTER(*slot), count);
        return;
    }
    if (isRealType(VALUE_TYPE(*slot))) {
        SET_REAL_VALUE(slot, (long double)count);
        return;
    }
    if (VALUE_TYPE(*slot) == TYPE_CHAR) {
        SET_CHAR_VALUE(slot, (unsigned char)count);
        SET_INT_VALUE(slot, AS_CHAR(*slot));
        return;
    }
    if (VALUE_TYPE(*slot) == TYPE_BOOLEAN) {
        SET_INT_VALUE(slot, count != 0 ? 1 : 0);
        return;
    }
    SET_INT_VALUE(slot, count);
    if (VALUE_TYPE(*slot) == TYPE_VOID || VALUE_TYPE(*slot) == TYPE_UNKNOWN || VALUE_TYPE(*slot) == TYPE_NIL) {
        SET_VALUE_TYPE(slot, TYPE_INT32);
    }
}

static bool builtinSizeForVarType(VarType type, long long *out_bytes) {
    if (!out_bytes) return false;
    switch (type) {
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
            *out_bytes = 1;
            return true;
        case TYPE_WIDECHAR:
            if (!frontendIsPascal()) return false;
            *out_bytes = 2;
            return true;
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_WORD:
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
        case TYPE_POINTER:
        case TYPE_FILE:
        case TYPE_MEMORYSTREAM:
        case TYPE_INTERFACE:
        case TYPE_CLOSURE:
        case TYPE_THREAD:
        case TYPE_TASK:
        case TYPE_CHANNEL:
            *out_bytes = (long long)sizeof(void*);
            return true;
        case TYPE_ENUM:
            *out_bytes = (long long)sizeof(int);
            return true;
        case TYPE_SET:
        case TYPE_ARRAY:
        case TYPE_RECORD:
        case TYPE_STRING:
        case TYPE_UNKNOWN:
        case TYPE_VOID:
        case TYPE_NIL:
        default:
            return false;
    }
}

static bool computeValueSizeBytesInternal(const Value *value, long long *out_bytes, int depth);

static bool computeValueSizeBytes(const Value *value, long long *out_bytes) {
    if (!value || !out_bytes) {
        return false;
    }
    return computeValueSizeBytesInternal(value, out_bytes, 0);
}

/* Free Pascal's sizes for its standard type names (SizeOf(UInt32),
 * SizeOf(NativeUInt)), on a 64-bit target; 0 for any other name. */
long long pascalStandardTypeSize(const char *name) {
    static const struct { const char *name; int bytes; } kSizes[] = {
        {"shortint", 1}, {"int8", 1}, {"uint8", 1}, {"byte", 1}, {"char", 1}, {"ansichar", 1},
        {"boolean", 1}, {"bytebool", 1},
        {"smallint", 2}, {"int16", 2}, {"uint16", 2}, {"word", 2}, {"widechar", 2}, {"unicodechar", 2}, {"wordbool", 2},
        {"integer", 4}, {"longint", 4}, {"int32", 4}, {"uint32", 4}, {"longword", 4}, {"cardinal", 4},
        {"dword", 4}, {"single", 4}, {"longbool", 4}, {"thandle", 4},
        {"int64", 8}, {"uint64", 8}, {"qword", 8}, {"nativeint", 8}, {"nativeuint", 8},
        {"ptrint", 8}, {"ptruint", 8}, {"sizeint", 8}, {"sizeuint", 8}, {"double", 8}, {"real", 8},
        {"comp", 8}, {"currency", 8}, {"pointer", 8}, {"pchar", 8}, {"ansistring", 8},
        {"unicodestring", 8}, {"widestring", 8}, {"rawbytestring", 8}, {"utf8string", 8}, {"pansichar", 8},
        {"codepointer", 8}, {"valreal", 8}, {"tdatetime", 8}, {"tthreadid", 8},
#if defined(__x86_64__) || defined(__i386__)
        {"extended", 10},
#else
        {"extended", 8},
#endif
        {"shortstring", 256},
    };
    if (!name) return 0;
    for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
        if (strcasecmp(name, kSizes[i].name) == 0) return kSizes[i].bytes;
    }
    return 0;
}

/* An ordinal type's first and last ordinal values (a subrange of numbers
 * or characters, an enumeration, Char, Byte, Boolean...). */
bool pascalOrdinalTypeRange(AST *t, long long *lo, long long *hi, int depth) {
    if (!t || depth > 16) return false;
    if (t->type == AST_TYPE_DECL && t->left) return pascalOrdinalTypeRange(t->left, lo, hi, depth + 1);
    if (t->type == AST_SUBRANGE) {
        long long b[2];
        AST *ends[2] = { t->left, t->right };
        for (int i = 0; i < 2; i++) {
            AST *e = ends[i];
            if (!e) return false;
            if (e->type == AST_NUMBER && e->token && e->token->value) {
                b[i] = strtoll(e->token->value, NULL, e->token->type == TOKEN_HEX_CONST ? 16 : 10);
            } else if (e->type == AST_STRING && e->token && e->token->value && strlen(e->token->value) == 1) {
                b[i] = (unsigned char)e->token->value[0];
            } else {
                /* a constant expression: 0..(1 shl Bits) - 1, 'a'..LastCh */
                Value cv = evaluateCompileTimeValue(e);
                bool ok = true;
                if (IS_INTLIKE(cv) || VALUE_TYPE(cv) == TYPE_BOOLEAN) b[i] = AS_INTEGER(cv);
                else if (VALUE_TYPE(cv) == TYPE_CHAR) b[i] = (unsigned char)AS_CHAR(cv);
                else if (VALUE_TYPE(cv) == TYPE_ENUM) b[i] = AS_ENUM(cv).ordinal;
                else ok = false;
                freeValue(&cv);
                if (!ok) return false;
            }
        }
        *lo = b[0];
        *hi = b[1];
        return true;
    }
    if (t->type == AST_ENUM_TYPE) {
        *lo = 0;
        *hi = t->child_count - 1;
        return t->child_count > 0;
    }
    switch (t->var_type) {
        case TYPE_CHAR: case TYPE_BYTE: case TYPE_UINT8: *lo = 0; *hi = 255; return true;
        case TYPE_INT8: *lo = -128; *hi = 127; return true;
        case TYPE_BOOLEAN: *lo = 0; *hi = 1; return true;
        default: break;
    }
    if (t->token && t->token->value) {
        AST *looked = lookupType(t->token->value);
        if (looked && looked != t) return pascalOrdinalTypeRange(looked, lo, hi, depth + 1);
        VarType vt = lookupBuiltinPascalTypeName(t->token->value);
        if (vt == TYPE_CHAR || vt == TYPE_BYTE || vt == TYPE_UINT8) { *lo = 0; *hi = 255; return true; }
        if (vt == TYPE_BOOLEAN) { *lo = 0; *hi = 1; return true; }
    }
    return false;
}

/* Free Pascal's SizeOf for a set type: in Delphi mode (or {$packset 1}) the
 * bytes from its first element's to its last's (3 rounds to 4); otherwise 4
 * when no element is past 31, else 32. */
/* With *out_base, the ordinal of the first byte's bit 0. */
static bool pascalSetTypeShape(AST *set_type, long long *out_bytes, long long *out_base);

bool pascalSetTypeSize(AST *set_type, long long *out_bytes) {
    return pascalSetTypeShape(set_type, out_bytes, NULL);
}

static bool pascalSetTypeShape(AST *set_type, long long *out_bytes, long long *out_base) {
    for (int hops = 0; set_type && hops < 16; hops++) {
        if (set_type->type == AST_TYPE_DECL && set_type->left) { set_type = set_type->left; continue; }
        if (set_type->type == AST_TYPE_REFERENCE && set_type->token && set_type->token->value) {
            AST *looked = lookupType(set_type->token->value);
            if (!looked || looked == set_type) return false;
            set_type = looked;
            continue;
        }
        break;
    }
    if (!set_type || set_type->var_type != TYPE_SET || !set_type->right) return false;
    long long lo, hi;
    if (!pascalOrdinalTypeRange(set_type->right, &lo, &hi, 0) || lo < 0 || hi < lo) return false;
    if (hi > 255) {
        /* Past Free Pascal's 256 elements (a PSCAL extension): a bitmap from
         * element 0 to the last, rounded up to 4 bytes. */
        if (out_base) return false;
        *out_bytes = (hi / 8 + 1 + 3) / 4 * 4;
        return true;
    }
    if (pscalLexerPackedSets()) {
        long long n = hi / 8 - lo / 8 + 1;
        *out_bytes = (n == 3) ? 4 : n;
        if (out_base) *out_base = lo / 8 * 8;
    } else {
        *out_bytes = hi <= 31 ? 4 : 32;
        if (out_base) *out_base = 0;
    }
    return true;
}

/* Bytes Free Pascal gives a subrange type: the fewest of 1, 2, 4 and 8 that
 * hold its range (signed when it goes below zero); 0 when t is not one. */
static long long pascalSubrangeSize(AST *t) {
    AST *r = t;
    for (int i = 0; r && i < 16; i++) {
        if (r->type == AST_TYPE_DECL && r->left) { r = r->left; continue; }
        if ((r->type == AST_TYPE_REFERENCE || r->type == AST_VARIABLE) && r->token && r->token->value) {
            AST *looked = lookupType(r->token->value);
            if (!looked || looked == r) break;
            r = looked;
            continue;
        }
        break;
    }
    if (!r || r->type != AST_SUBRANGE) return 0;
    long long lo = 0, hi = 0;
    if (!pascalOrdinalTypeRange(r, &lo, &hi, 0)) return 0;
    if (lo >= 0) return hi <= 0xFF ? 1 : hi <= 0xFFFF ? 2 : hi <= 0xFFFFFFFFLL ? 4 : 8;
    return (lo >= -128 && hi <= 127) ? 1 : (lo >= -32768 && hi <= 32767) ? 2
         : (lo >= INT32_MIN && hi <= INT32_MAX) ? 4 : 8;
}

long long pscalPascalSubrangeSize(AST *t) {
    return pascalSubrangeSize(t);
}

static bool computeSizeFromTypeName(const char *type_name, long long *out_bytes) {
    if (!type_name || !*type_name || !out_bytes) {
        return false;
    }

    if (strcasecmp(type_name, "integer") == 0 || strcasecmp(type_name, "longint") == 0) {
        return builtinSizeForVarType(TYPE_INT32, out_bytes);
    }
    if (strcasecmp(type_name, "real") == 0) {
        return builtinSizeForVarType(TYPE_DOUBLE, out_bytes);
    }
    if (strcasecmp(type_name, "float") == 0) {
        return builtinSizeForVarType(TYPE_FLOAT, out_bytes);
    }
    if (strcasecmp(type_name, "char") == 0) {
        return builtinSizeForVarType(TYPE_CHAR, out_bytes);
    }
    if (strcasecmp(type_name, "boolean") == 0) {
        return builtinSizeForVarType(TYPE_BOOLEAN, out_bytes);
    }
    if (strcasecmp(type_name, "byte") == 0) {
        return builtinSizeForVarType(TYPE_BYTE, out_bytes);
    }
    if (strcasecmp(type_name, "word") == 0) {
        return builtinSizeForVarType(TYPE_WORD, out_bytes);
    }
    if (strcasecmp(type_name, "currency") == 0) {
        return builtinSizeForVarType(TYPE_CURRENCY, out_bytes);
    }

    AST *type_def = lookupType(type_name);
    if (type_def && pascalSetTypeSize(type_def, out_bytes)) {
        return true;
    }
    if (type_def && frontendIsPascal()) {
        long long sub = pascalSubrangeSize(type_def);
        if (sub > 0) { *out_bytes = sub; return true; }
    }
    if (!type_def) {
        long long fixed = pascalStandardTypeSize(type_name);
        if (fixed > 0) {
            *out_bytes = fixed;
            return true;
        }
    }
    if (!type_def) {
        return false;
    }

    AST *resolved = type_def;
    if (resolved->type == AST_TYPE_REFERENCE && resolved->right) {
        resolved = resolved->right;
    }

    VarType vt = resolved->var_type;
    if (vt == TYPE_VOID || vt == TYPE_UNKNOWN) {
        if (resolved->right) {
            vt = resolved->right->var_type;
        }
    }

    Value temp = makeValueForType(vt, resolved, NULL);
    bool ok = computeValueSizeBytes(&temp, out_bytes);
    freeValue(&temp);
    return ok;
}

/* SizeOf of a type named in the program, for the compiler to fold. */
bool pscalSizeOfTypeName(const char *type_name, long long *out_bytes) {
    return computeSizeFromTypeName(type_name, out_bytes);
}

/* ---- Free Pascal's record layout, for SizeOf ----
 * Each field sits at the next multiple of its alignment (its size up to 8
 * for a number, its widest field's for a record, its element's for an
 * array), capped by the record's {$packrecords} limit (1 for a packed
 * record); each variant part starts at the alignment of its widest field
 * and its arms overlay one another from there; the record's size is rounded
 * up to its own alignment. */
static bool pascalValueLayout(const Value *v, AST *type_def, int depth, long long *size, long long *align);

static long long layoutAlignUp(long long n, long long a) {
    return a > 1 ? (n + a - 1) / a * a : n;
}

/* Bytes an enumeration takes: {$packenum}'s least (1 in Delphi mode, else
 * 4), more when it has more values than that holds. */
static long long pascalEnumSize(const Value *v) {
    long long need = 1;
    AST *def = AS_ENUM(*v).enum_type_def;
    while (def && def->type == AST_TYPE_DECL && def->left) def = def->left;
    if (def && def->type == AST_TYPE_REFERENCE && def->token && def->token->value) {
        AST *looked = lookupType(def->token->value);
        if (looked) def = looked;
        while (def && def->type == AST_TYPE_DECL && def->left) def = def->left;
    }
    long long least = pscalLexerPackEnum();
    if (def && def->type == AST_ENUM_TYPE) {
        int count = def->child_count;
        need = count > 65536 ? 4 : count > 256 ? 2 : 1;
        /* The {$packenum} in force where the type was declared. */
        if (def->i_val == 1 || def->i_val == 2 || def->i_val == 4) least = def->i_val;
    }
    return need > least ? need : least;
}

/* ---- Bitpacked records and arrays ----
 * Free Pascal gives each field or element of an ordinal type (Boolean,
 * Char, an enumeration, a subrange, an integer type) only the bits its
 * values need, from any bit, low bit first: a subrange the bits of its high
 * bound (two's complement when it goes below zero), an enumeration those of
 * its last ordinal, an integer type its full width. Any other type takes its
 * bytes from the next byte boundary, and so does a variant part. A
 * bitpacked record or array is a whole number of bytes, aligned on 1; each
 * row of a multi-dimensional bitpacked array starts on a byte. Below, a
 * bitpacked record's offsets and sizes are in bits (pscalOverlayMeasure). */
static int pascalBitsForValue(unsigned long long hi) {
    int n = 1;
    while (n < 64 && (hi >> n) != 0) n++;
    return n;
}

/* The bits an ordinal value takes in a bitpacked record or array (with
 * *is_signed when they are two's complement); 0 for a type that is not
 * ordinal. */
static int pascalOrdinalBits(const Value *v, AST *type_def, bool *is_signed) {
    *is_signed = false;
    if (!v) return 0;
    VarType t = VALUE_TYPE(*v);
    if (t == TYPE_BOOLEAN) return 1;
    if (t == TYPE_WIDECHAR) return 16;
    if (t != TYPE_ENUM && t != TYPE_CHAR && (!isIntegerFamilyType(t))) return 0;
    long long lo = 0, hi = 0;
    if (type_def && pascalOrdinalTypeRange(type_def, &lo, &hi, 0) && lo <= hi) {
        if (lo >= 0) return pascalBitsForValue((unsigned long long)hi);
        *is_signed = true;
        int n = 1;
        while (n < 64 && !(lo >= -(1LL << (n - 1)) && hi <= (1LL << (n - 1)) - 1)) n++;
        return n;
    }
    switch (t) {
        case TYPE_CHAR: return 8;
        case TYPE_ENUM: {
            long long count = 0;
            AST *def = AS_ENUM(*v).enum_type_def;
            if (def && pascalOrdinalTypeRange(def, &lo, &hi, 0) && hi >= 0) return pascalBitsForValue((unsigned long long)hi);
            count = pascalEnumSize(v) * 8;   /* no definition: its bytes */
            return (int)count;
        }
        case TYPE_INT8: *is_signed = true; return 8;
        case TYPE_UINT8: case TYPE_BYTE: return 8;
        case TYPE_INT16: *is_signed = true; return 16;
        case TYPE_UINT16: case TYPE_WORD: return 16;
        case TYPE_INT32: *is_signed = true; return 32;
        case TYPE_UINT32: return 32;
        case TYPE_INT64: *is_signed = true; return 64;
        case TYPE_UINT64: return 64;
        default: return 0;
    }
}

int pscalPascalOrdinalBits(const Value *v, AST *type_def) {
    bool sgn = false;
    return pascalOrdinalBits(v, type_def, &sgn);
}

/* A field's or element's place in a bitpacked record or array, in bits: an
 * ordinal type its bits on any bit (align 1), another type its bytes on a
 * byte (align 8). */
static bool pascalBitpackedItem(const Value *v, AST *type_def, int depth, long long *bits, long long *align) {
    bool sgn = false;
    int ob = pascalOrdinalBits(v, type_def, &sgn);
    if (ob > 0) {
        *bits = ob;
        *align = 1;
        return true;
    }
    long long size = 0, a = 1;
    if (!pascalValueLayout(v, type_def, depth, &size, &a)) return false;
    *bits = size * 8;
    *align = 8;
    return true;
}

static bool pascalFieldBitLayout(const FieldValue *f, int depth, long long *bits, long long *align) {
    const Value *stored = fieldValueStorageConst(f);
    if (f->variant_section != 0 || f->variant_shared || !stored) {
        Value temp = makeValueForType(f->declared_type, f->type_def, NULL);
        bool ok = pascalBitpackedItem(&temp, f->type_def, depth + 1, bits, align);
        freeValue(&temp);
        return ok;
    }
    return pascalBitpackedItem(stored, f->type_def, depth + 1, bits, align);
}

/* A bitpacked array's element place (bits, align 1 or 8) and its rows: the
 * last dimension's length and the bytes each row takes. */
static bool pascalBitpackedArrayShape(const Value *v, int depth, long long *elem_bits, long long *elem_align,
                                      long long *row_len, long long *row_bytes) {
    const ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
    long long total = calculateArrayTotalSize(v);
    if (!a || a->is_dynamic || total <= 0) return false;
    if (a->is_packed) {
        *elem_bits = 8;
        *elem_align = 8;
    } else if (!pascalBitpackedItem(&a->elements[0], a->element_type_def, depth + 1, elem_bits, elem_align)) {
        return false;
    }
    long long len = total;
    if (a->dimensions > 1 && a->lower_bounds && a->upper_bounds) {
        len = (long long)a->upper_bounds[a->dimensions - 1] - a->lower_bounds[a->dimensions - 1] + 1;
        if (len <= 0 || total % len != 0) return false;
    }
    *row_len = len;
    *row_bytes = (len * *elem_bits + 7) / 8;
    return true;
}

static bool pascalFieldLayout(const FieldValue *f, int depth, long long *size, long long *align) {
    const Value *stored = fieldValueStorageConst(f);
    /* A variant field's storage may hold another arm's value: measure the
     * field's own declared type. */
    if (f->variant_section != 0 || f->variant_shared || !stored) {
        Value temp = makeValueForType(f->declared_type, f->type_def, NULL);
        bool ok = pascalValueLayout(&temp, f->type_def, depth + 1, size, align);
        freeValue(&temp);
        return ok;
    }
    return pascalValueLayout(stored, f->type_def, depth + 1, size, align);
}

/* With `offsets` and `sizes` (field_count entries each), each field's byte
 * offset in the record and its size are stored too. */
static bool pascalRecordLayoutAt(const RecordObj *r, int depth, long long *size, long long *align,
                                 int32_t *offsets, int32_t *sizes);

static bool pascalRecordLayout(const RecordObj *r, int depth, long long *size, long long *align) {
    return pascalRecordLayoutAt(r, depth, size, align, NULL, NULL);
}

/* Lays out the variant part whose first field is fields[i], from `offset`:
 * it runs on while fields belong to it, its own (section S) or those of a
 * part nested in one of its arms (a section not yet open). A nested part
 * starts where its arm has got to; a field of an enclosing part (`open`) or
 * of the fixed part ends it. Sets *end to the first field after it and
 * returns its end offset (or -1). */
static long long pascalVariantPartLayout(const FieldValue *fields, uint32_t n, uint32_t i, long long offset,
                                         const long long *fsz, const long long *fal,
                                         uint16_t *open, int depth, uint32_t *end, long long *part_align,
                                         int32_t *offsets, int32_t *sizes, long long min_align) {
    if (depth >= 32) return -1;
    uint16_t section = fields[i].variant_section;
    open[depth] = section;
    uint32_t j = i;
    long long palign = min_align;
    while (j < n) {
        uint16_t sec = fields[j].variant_section;
        bool enclosing = sec == 0;
        for (int d = 0; d < depth && !enclosing; d++) enclosing = open[d] == sec;
        if (enclosing) break;
        if (fal[j] > palign) palign = fal[j];
        j++;
    }
    long long start = layoutAlignUp(offset, palign);
    long long part_end = start, arm_off = start;
    int arm = -1;
    for (uint32_t k = i; k < j; ) {
        if (fields[k].variant_section == section) {
            if ((int)fields[k].variant_arm != arm) {
                arm = fields[k].variant_arm;
                arm_off = start;
            }
            arm_off = layoutAlignUp(arm_off, fal[k]);
            if (offsets) { offsets[k] = (int32_t)arm_off; sizes[k] = (int32_t)fsz[k]; }
            arm_off += fsz[k];
            k++;
        } else {
            uint32_t nested_end = k;
            long long nested_align = 1;
            long long e = pascalVariantPartLayout(fields, j, k, arm_off, fsz, fal, open, depth + 1,
                                                  &nested_end, &nested_align, offsets, sizes, min_align);
            if (e < 0 || nested_end <= k) return -1;
            arm_off = e;
            k = nested_end;
        }
        if (arm_off > part_end) part_end = arm_off;
    }
    *end = j;
    *part_align = palign;
    return part_end;
}

static bool pascalRecordLayoutAt(const RecordObj *r, int depth, long long *size, long long *align,
                                 int32_t *offsets, int32_t *sizes) {
    /* A bitpacked record is measured in bits (see above). */
    bool bits = r->pack_align == PSCAL_PACK_BITS;
    long long cap = (r->pack_align > 0 && !bits) ? r->pack_align : 1 << 30;
    long long offset = 0, ralign = 1;
    uint32_t n = r->field_count;
    const FieldValue *fields = r->field_block;
    long long local[2 * 64];
    long long *fsz = local, *fal = local + 64;
    long long *heap = NULL;
    if (n > 64) {
        heap = malloc(sizeof(long long) * 2 * (size_t)n);
        if (!heap) return false;
        fsz = heap;
        fal = heap + n;
    }
    for (uint32_t i = 0; i < n; i++) {
        long long fs = 0, fa = 1;
        if (bits ? !pascalFieldBitLayout(&fields[i], depth, &fs, &fa)
                 : !pascalFieldLayout(&fields[i], depth, &fs, &fa)) { free(heap); return false; }
        if (fa > cap) fa = cap;
        fsz[i] = fs;
        fal[i] = fa;
    }
    bool ok = true;
    for (uint32_t i = 0; i < n; ) {
        const FieldValue *f = &fields[i];
        if (f->variant_section == 0) {
            offset = layoutAlignUp(offset, fal[i]);
            if (offsets) { offsets[i] = (int32_t)offset; sizes[i] = (int32_t)fsz[i]; }
            offset += fsz[i];
            if (fal[i] > ralign) ralign = fal[i];
            i++;
            continue;
        }
        uint16_t open[32];
        uint32_t end = i;
        long long part_align = 1;
        long long e = pascalVariantPartLayout(fields, n, i, offset, fsz, fal, open, 0, &end, &part_align,
                                              offsets, sizes, bits ? 8 : 1);
        if (e < 0 || end <= i) { ok = false; break; }
        offset = e;
        if (part_align > ralign) ralign = part_align;
        i = end;
    }
    free(heap);
    if (!ok) return false;
    if (bits) {
        *size = (offset + 7) / 8;
        *align = 1;
        return true;
    }
    *size = layoutAlignUp(offset, ralign);
    *align = ralign;
    return true;
}

static bool pascalValueLayout(const Value *v, AST *type_def, int depth, long long *size, long long *align) {
    if (!v || depth > 32) return false;
    switch (VALUE_TYPE(*v)) {
        case TYPE_RECORD:
            if (!AS_RECORD(*v)) { *size = 0; *align = 1; return true; }
            return pascalRecordLayout(PSCAL_VALUE_PTR(*v, RecordObj), depth, size, align);
        case TYPE_ENUM:
            *size = pascalEnumSize(v);
            *align = *size;
            return true;
        case TYPE_SET:
            if (!pascalSetTypeSize(type_def, size)) return false;
            *align = (*size == 1 || *size == 2 || *size == 4 || *size == 8) ? *size : 8;
            return true;
        case TYPE_STRING:
            if (STRING_MAX_LENGTH(*v) > 0) {
                *size = (long long)STRING_MAX_LENGTH(*v) + 1;   /* a ShortString: bytes */
                /* Free Pascal aligns a ShortString field on 2 bytes: a Byte
                 * before string[5] puts it at offset 2, and a record of
                 * string[5] and a Byte is 8 bytes. */
                *align = 2;
                return true;
            }
            *size = *align = (long long)sizeof(void *);
            return true;
        case TYPE_LONG_DOUBLE:
#if defined(__x86_64__) || defined(__i386__)
            *size = 10;
            *align = 16;
#else
            *size = *align = 8;
#endif
            return true;
        case TYPE_ARRAY: {
            ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
            if (!a || a->is_dynamic) {
                *size = *align = (long long)sizeof(void *);   /* a dynamic array is a pointer */
                return true;
            }
            long long total = calculateArrayTotalSize(v);
            if (total < 0) total = 0;
            if (a->is_bitpacked && total > 0) {
                long long eb = 0, eal = 1, row_len = 0, row_bytes = 0;
                if (!pascalBitpackedArrayShape(v, depth, &eb, &eal, &row_len, &row_bytes)) return false;
                *size = (total / row_len) * row_bytes;
                *align = 1;
                return true;
            }
            long long es = 0, ea = 1;
            if (a->is_packed) {
                es = ea = 1;
            } else if (a->element_type == TYPE_SET) {
                if (!pascalSetTypeSize(a->element_type_def, &es)) return false;
                ea = (es == 1 || es == 2 || es == 4 || es == 8) ? es : 8;
            } else if (total > 0) {
                if (!pascalValueLayout(&a->elements[0], a->element_type_def, depth + 1, &es, &ea)) return false;
            } else {
                Value temp = makeValueForType(a->element_type, a->element_type_def, NULL);
                bool ok = pascalValueLayout(&temp, a->element_type_def, depth + 1, &es, &ea);
                freeValue(&temp);
                if (!ok) return false;
            }
            *size = es * total;
            *align = ea;
            return true;
        }
        default: {
            long long bytes = 0;
            long long sub = (frontendIsPascal() && type_def && IS_INTLIKE(*v)) ? pascalSubrangeSize(type_def) : 0;
            if (sub > 0) {
                *size = *align = sub;
                return true;
            }
            if (!computeValueSizeBytesInternal(v, &bytes, depth + 1)) return false;
            *size = bytes;
            *align = bytes >= 8 ? 8 : (bytes == 4 || bytes == 2 || bytes == 1) ? bytes : 1;
            return true;
        }
    }
}

/* ---- Variant parts as bytes ----
 * Free Pascal overlays a variant part's arms on the same bytes. A record
 * with a variant part keeps a RecordOverlay (utils.h): the part's bytes,
 * laid out as above, and which field's Value is newer than them. Using
 * another field writes that one's Value into the bytes and reads this one's
 * from them (pscalVariantArmClaim). The functions below turn a value of a
 * fixed-size type into its Free Pascal bytes (little-endian, as every
 * target is) and back. */

bool pscalOverlayMeasure(const RecordObj *r, int32_t *offsets, int32_t *sizes, long long *total) {
    long long align = 1;
    if (!r) return false;
    for (uint32_t i = 0; i < r->field_count; i++) {
        offsets[i] = -1;
        sizes[i] = 0;
    }
    return pascalRecordLayoutAt(r, 0, total, &align, offsets, sizes);
}

/* allowPointers: a typed file holds a pointer as Free Pascal's 8 bytes,
 * zero for nil (see typedValueHasLivePointer); a variant overlay never
 * turns one into bytes. */
static bool overlayEncodableAt(const Value *v, AST *type_def, int depth, bool allowPointers) {
    if (!v || depth > 16) return false;
    VarType t = VALUE_TYPE(*v);
    if (isIntlikeType(t) && t != TYPE_THREAD) return true;
    if (allowPointers && (t == TYPE_POINTER || t == TYPE_NIL)) return true;
    if (isRealType(t) || t == TYPE_ENUM || t == TYPE_WIDECHAR) return true;
    switch (t) {
        case TYPE_STRING:
            return STRING_MAX_LENGTH(*v) > 0 && STRING_MAX_LENGTH(*v) <= 255;
        case TYPE_SET: {
            long long bytes = 0, base = 0;
            return pascalSetTypeShape(type_def, &bytes, &base);
        }
        case TYPE_ARRAY: {
            const ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
            if (!a || a->is_dynamic || a->view_of) return false;
            if (a->is_packed) return true;
            long long total = calculateArrayTotalSize(v);
            if (total <= 0) return false;
            return overlayEncodableAt(&a->elements[0], a->element_type_def, depth + 1, allowPointers);
        }
        case TYPE_RECORD: {
            const RecordObj *r = PSCAL_VALUE_PTR(*v, RecordObj);
            if (!r) return false;
            /* A record's own variant arms of other types are left out of
             * its bytes; its fixed fields must all have bytes. */
            for (uint32_t i = 0; i < r->field_count; i++) {
                const FieldValue *f = &r->field_block[i];
                if (f->variant_section != 0) continue;
                if (!overlayEncodableAt(fieldValueStorageConst(f), f->type_def, depth + 1, allowPointers)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

bool pscalOverlayEncodable(const Value *v, AST *type_def, int depth) {
    return overlayEncodableAt(v, type_def, depth, false);
}

/* True when a record or array to be written to a typed file holds a
 * pointer other than nil: an address means nothing in a file. */
static bool typedValueHasLivePointer(const Value *v, int depth) {
    if (!v || depth > 16) return false;
    switch (VALUE_TYPE(*v)) {
        case TYPE_POINTER:
            return PSCAL_VALUE_PTR(*v, PointerObj) && AS_POINTER(*v) != NULL;
        case TYPE_ARRAY: {
            const ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
            if (!a || a->is_dynamic || a->is_packed || !a->elements) return false;
            long long total = calculateArrayTotalSize(v);
            for (long long k = 0; k < total; k++) {
                if (typedValueHasLivePointer(&a->elements[k], depth + 1)) return true;
            }
            return false;
        }
        case TYPE_RECORD:
            for (FieldValue *f = AS_RECORD(*v); f; f = f->next) {
                if (typedValueHasLivePointer(fieldValueStorageConst(f), depth + 1)) return true;
            }
            return false;
        default:
            return false;
    }
}

static void overlayPutUInt(uint8_t *dst, long long size, uint64_t bits) {
    for (long long k = 0; k < size; k++) {
        dst[k] = k < 8 ? (uint8_t)(bits >> (8 * k)) : 0;
    }
}

static uint64_t overlayGetUInt(const uint8_t *src, long long size) {
    uint64_t bits = 0;
    for (long long k = 0; k < size && k < 8; k++) {
        bits |= (uint64_t)src[k] << (8 * k);
    }
    return bits;
}

static bool overlaySignedType(VarType t) {
    return t == TYPE_INT8 || t == TYPE_INT16 || t == TYPE_INT32 || t == TYPE_INT64;
}

static void overlayEncodeAt(const Value *v, AST *type_def, uint8_t *dst, long long size, int depth);
static void overlayDecodeAt(Value *cell, AST *type_def, const uint8_t *src, long long size, int depth);

/* n bits from src (from bit soff) to dst (from bit doff), low bit first. */
static void overlayBitCopy(uint8_t *dst, long long doff, const uint8_t *src, long long soff, long long n) {
    for (long long k = 0; k < n; k++) {
        long long sb = soff + k, db = doff + k;
        uint8_t mask = (uint8_t)(1u << (db & 7));
        if (src[sb >> 3] & (1u << (sb & 7))) dst[db >> 3] |= mask;
        else dst[db >> 3] &= (uint8_t)~mask;
    }
}

/* A value into `bits` bits of dst from bit `bitoff` (a bitpacked record's
 * field or array's element): an ordinal value's low bits, any other value's
 * bytes (on a byte boundary there). */
static void overlayEncodeBitsAt(const Value *v, AST *type_def, uint8_t *dst, long long bitoff, long long bits,
                                int depth) {
    if (!v || bits <= 0) return;
    bool sgn = false;
    if (pascalOrdinalBits(v, type_def, &sgn) > 0 && bits <= 64) {
        uint8_t tmp[8] = {0};
        overlayEncodeAt(v, type_def, tmp, 8, depth);
        overlayBitCopy(dst, bitoff, tmp, 0, bits);
        return;
    }
    if ((bitoff & 7) == 0 && (bits & 7) == 0) overlayEncodeAt(v, type_def, dst + bitoff / 8, bits / 8, depth);
}

static void overlayDecodeBitsAt(Value *cell, AST *type_def, const uint8_t *src, long long bitoff, long long bits,
                                int depth) {
    if (!cell || bits <= 0) return;
    bool sgn = false;
    if (pascalOrdinalBits(cell, type_def, &sgn) > 0 && bits <= 64) {
        uint8_t tmp[8] = {0};
        overlayBitCopy(tmp, 0, src, bitoff, bits);
        uint64_t raw = overlayGetUInt(tmp, 8);
        if (sgn && bits < 64 && (raw >> (bits - 1)) & 1u) raw |= ~0ULL << bits;
        if (VALUE_TYPE(*cell) == TYPE_ENUM) {
            uint8_t ord[4];
            overlayPutUInt(ord, 4, raw);
            overlayDecodeAt(cell, type_def, ord, 4, depth);
        } else {
            SET_INT_VALUE(cell, (long long)raw);
        }
        return;
    }
    if ((bitoff & 7) == 0 && (bits & 7) == 0) overlayDecodeAt(cell, type_def, src + bitoff / 8, bits / 8, depth);
}

static void overlayEncodeRecord(RecordObj *r, uint8_t *dst, long long size, int depth) {
    uint32_t n = r->field_count;
    if (n == 0) return;
    RecordOverlay *ov = pscalRecordOverlayFlush(r);
    int32_t local_off[32], local_size[32];
    int32_t *offsets = local_off, *sizes = local_size;
    int32_t *heap = NULL;
    long long total = 0;
    if (ov) {
        offsets = recordOverlayOffsets(ov);
        sizes = recordOverlaySizes(ov);
    } else {
        if (n > 32) {
            heap = malloc(sizeof(int32_t) * 2 * (size_t)n);
            if (!heap) return;
            offsets = heap;
            sizes = heap + n;
        }
        if (!pscalOverlayMeasure(r, offsets, sizes, &total)) { free(heap); return; }
    }
    bool bits = r->pack_align == PSCAL_PACK_BITS;   /* offsets and sizes in bits */
    for (uint32_t i = 0; i < n; i++) {
        const FieldValue *f = &r->field_block[i];
        long long off = offsets[i], fs = sizes[i];
        if (off < 0 || fs <= 0 || off + fs > (bits ? size * 8 : size)) continue;
        if (f->overlay_index && ov) {
            if (bits) overlayBitCopy(dst, off, recordOverlayBytes(ov), off, fs);
            else memcpy(dst + off, recordOverlayBytes(ov) + off, (size_t)fs);
        } else if (f->variant_section == 0) {
            if (bits) overlayEncodeBitsAt(fieldValueStorageConst(f), f->type_def, dst, off, fs, depth + 1);
            else overlayEncodeAt(fieldValueStorageConst(f), f->type_def, dst + off, fs, depth + 1);
        }
    }
    free(heap);
}

static void overlayEncodeAt(const Value *v, AST *type_def, uint8_t *dst, long long size, int depth) {
    if (!v || size <= 0 || depth > 16) return;
    VarType t = VALUE_TYPE(*v);
    switch (t) {
        case TYPE_CURRENCY:
            overlayPutUInt(dst, size, v->bits);
            return;
        case TYPE_FLOAT: {
            float x = (float)AS_REAL(*v);
            if (size >= 4) memcpy(dst, &x, 4);
            return;
        }
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE: {
#if defined(__x86_64__) || defined(__i386__)
            if (t == TYPE_LONG_DOUBLE && size >= 10) {
                long double x = AS_REAL(*v);
                memcpy(dst, &x, 10);
                return;
            }
#endif
            double x = (double)AS_REAL(*v);
            if (size >= 8) memcpy(dst, &x, 8);
            return;
        }
        case TYPE_ENUM:
            overlayPutUInt(dst, size, (uint64_t)(int64_t)AS_ENUM(*v).ordinal);
            return;
        case TYPE_WIDECHAR:
            overlayPutUInt(dst, size, wideCharUnit(v));
            return;
        case TYPE_STRING: {
            int cap = STRING_MAX_LENGTH(*v);
            const char *text = AS_STRING(*v) ? AS_STRING(*v) : "";
            size_t len = strlen(text);
            if (cap <= 0 || cap > 255) return;
            if (len > (size_t)cap) len = (size_t)cap;
            if ((long long)len + 1 > size) len = (size_t)(size - 1);
            dst[0] = (uint8_t)len;
            memcpy(dst + 1, text, len);
            return;
        }
        case TYPE_SET: {
            long long bytes = 0, base = 0;
            const SetObj *so = PSCAL_VALUE_PTR(*v, SetObj);
            if (!pascalSetTypeShape(type_def, &bytes, &base)) return;
            if (bytes > size) bytes = size;
            memset(dst, 0, (size_t)bytes);
            pscalSetList((SetObj *)so);
            for (int k = 0; so && k < so->set_size; k++) {
                long long bit = so->set_values[k] - base;
                if (bit >= 0 && bit < bytes * 8) dst[bit / 8] |= (uint8_t)(1u << (bit % 8));
            }
            return;
        }
        case TYPE_ARRAY: {
            const ArrayObj *a = PSCAL_VALUE_PTR(*v, ArrayObj);
            long long total = calculateArrayTotalSize(v);
            if (!a || a->is_dynamic || total <= 0) return;
            if (a->is_packed) {
                memcpy(dst, a->raw, (size_t)(total < size ? total : size));
                return;
            }
            long long eb = 0, eal = 1, row_len = 0, row_bytes = 0;
            if (a->is_bitpacked && pascalBitpackedArrayShape(v, depth, &eb, &eal, &row_len, &row_bytes) &&
                eal == 1) {
                if ((total / row_len) * row_bytes > size) return;
                for (long long k = 0; k < total; k++) {
                    long long at = (k / row_len) * row_bytes * 8 + (k % row_len) * eb;
                    overlayEncodeBitsAt(&a->elements[k], a->element_type_def, dst, at, eb, depth + 1);
                }
                return;
            }
            long long es = size / total;
            for (long long k = 0; k < total && es > 0; k++) {
                overlayEncodeAt(&a->elements[k], a->element_type_def, dst + k * es, es, depth + 1);
            }
            return;
        }
        case TYPE_RECORD: {
            RecordObj *r = PSCAL_VALUE_PTR(*v, RecordObj);
            if (r) overlayEncodeRecord(r, dst, size, depth);
            return;
        }
        case TYPE_POINTER:
        case TYPE_NIL:
            /* Only a typed file encodes one, and only nil (all zero). */
            memset(dst, 0, (size_t)size);
            return;
        default:
            if (isIntlikeType(t) && t != TYPE_THREAD) {
                overlayPutUInt(dst, size, (uint64_t)AS_INTEGER(*v));
            }
            return;
    }
}

void pscalOverlayEncode(const Value *v, AST *type_def, uint8_t *dst, long long size) {
    overlayEncodeAt(v, type_def, dst, size, 0);
}

/* Puts `fresh` in the cell and frees what was there. */
static void overlayReplace(Value *cell, Value fresh) {
    Value old = *cell;
    pthread_mutex_lock(&value_cell_mutex);
    *cell = fresh;
    pthread_mutex_unlock(&value_cell_mutex);
    freeValue(&old);
}

static void overlayDecodeAt(Value *cell, AST *type_def, const uint8_t *src, long long size, int depth);

/* Decodes into a record of this cell's own (unshared) making. */
static void overlayDecodeRecord(RecordObj *r, const uint8_t *src, long long size, int depth) {
    uint32_t n = r->field_count;
    if (n == 0) return;
    RecordOverlay *ov = pscalRecordOverlayFlush(r);
    int32_t local_off[32], local_size[32];
    int32_t *offsets = local_off, *sizes = local_size;
    int32_t *heap = NULL;
    long long total = 0;
    if (ov) {
        offsets = recordOverlayOffsets(ov);
        sizes = recordOverlaySizes(ov);
    } else {
        if (n > 32) {
            heap = malloc(sizeof(int32_t) * 2 * (size_t)n);
            if (!heap) return;
            offsets = heap;
            sizes = heap + n;
        }
        if (!pscalOverlayMeasure(r, offsets, sizes, &total)) { free(heap); return; }
    }
    bool bits = r->pack_align == PSCAL_PACK_BITS;   /* offsets and sizes in bits */
    for (uint32_t i = 0; i < n; i++) {
        FieldValue *f = &r->field_block[i];
        long long off = offsets[i], fs = sizes[i];
        if (off < 0 || fs <= 0 || off + fs > (bits ? size * 8 : size)) continue;
        if (f->overlay_index && ov) {
            if (bits) overlayBitCopy(recordOverlayBytes(ov), off, src, off, fs);
            else memcpy(recordOverlayBytes(ov) + off, src + off, (size_t)fs);
        } else if (f->variant_section == 0) {
            Value *cell = f->storage ? f->storage : &f->value;
            if (bits) overlayDecodeBitsAt(cell, f->type_def, src, off, fs, depth + 1);
            else overlayDecodeAt(cell, f->type_def, src + off, fs, depth + 1);
        }
    }
    if (ov) ov->active = -1; /* every arm reads the new bytes */
    free(heap);
}

static void overlayDecodeAt(Value *cell, AST *type_def, const uint8_t *src, long long size, int depth) {
    if (!cell || size <= 0 || depth > 16) return;
    VarType t = VALUE_TYPE(*cell);
    switch (t) {
        case TYPE_CURRENCY:
            cell->bits = overlayGetUInt(src, size);
            return;
        case TYPE_FLOAT: {
            float x = 0;
            if (size >= 4) memcpy(&x, src, 4);
            SET_REAL_VALUE(cell, x);
            return;
        }
        case TYPE_DOUBLE:
        case TYPE_LONG_DOUBLE: {
#if defined(__x86_64__) || defined(__i386__)
            if (t == TYPE_LONG_DOUBLE && size >= 10) {
                long double x = 0;
                memcpy(&x, src, 10);
                SET_REAL_VALUE(cell, x);
                return;
            }
#endif
            double x = 0;
            if (size >= 8) memcpy(&x, src, 8);
            SET_REAL_VALUE(cell, x);
            return;
        }
        case TYPE_WIDECHAR:
            *cell = makeWideChar((int)overlayGetUInt(src, size));
            return;
        case TYPE_ENUM: {
            int32_t ord = (int32_t)overlayGetUInt(src, size < 4 ? size : 4);
            if (AS_ENUM(*cell).ordinal == ord) return;
            Value fresh = makeEnum(AS_ENUM(*cell).enum_name, ord);
            ENUM_META(fresh) = ENUM_META(*cell);
            ENUM_TYPE_DEF(fresh) = ENUM_TYPE_DEF(*cell);
            overlayReplace(cell, fresh);
            return;
        }
        case TYPE_STRING: {
            int cap = STRING_MAX_LENGTH(*cell);
            if (cap <= 0 || cap > 255) return;
            size_t len = src[0];
            if (len > (size_t)cap) len = (size_t)cap;
            if ((long long)len + 1 > size) len = (size_t)(size - 1);
            /* A NUL ends a string here, as nowhere in Free Pascal. */
            size_t shown = strnlen((const char *)src + 1, len);
            builtinRebindStringValue(cell, (const char *)src + 1, shown);
            return;
        }
        case TYPE_SET: {
            long long bytes = 0, base = 0;
            if (!pascalSetTypeShape(type_def, &bytes, &base)) return;
            if (bytes > size) bytes = size;
            SetObj *so = pscalSetObjCreate();
            for (long long bit = 0; bit < bytes * 8; bit++) {
                if (!(src[bit / 8] & (1u << (bit % 8)))) continue;
                if (so->set_size >= so->capacity) {
                    int cap = so->capacity ? so->capacity * 2 : 8;
                    long long *grown = realloc(so->set_values, sizeof(long long) * (size_t)cap);
                    if (!grown) break;
                    so->set_values = grown;
                    so->capacity = cap;
                }
                so->set_values[so->set_size++] = base + bit;
            }
            Value fresh;
            memset(&fresh, 0, sizeof(fresh));
            fresh.type = TYPE_SET;
            pscalValueSetHeapPtrBits(&fresh, so);
            overlayReplace(cell, fresh);
            return;
        }
        case TYPE_ARRAY: {
            const ArrayObj *a = PSCAL_VALUE_PTR(*cell, ArrayObj);
            long long total = calculateArrayTotalSize(cell);
            if (!a || a->is_dynamic || total <= 0) return;
            /* Unshared (pointers to its elements only pin it): in place, so
             * those pointers see the bytes; otherwise into a copy. */
            bool in_place = pscalStorageShares(&((ArrayObj *)a)->header) == 0;
            Value fresh = in_place ? *cell : makeCopyOfValue(cell);
            ArrayObj *b = PSCAL_VALUE_PTR(fresh, ArrayObj);
            if (!b || (!in_place && b == a)) { if (!in_place) freeValue(&fresh); return; }
            long long eb = 0, eal = 1, row_len = 0, row_bytes = 0;
            if (b->is_packed) {
                memcpy(b->raw, src, (size_t)(total < size ? total : size));
            } else if (b->is_bitpacked && pascalBitpackedArrayShape(&fresh, depth, &eb, &eal, &row_len, &row_bytes) &&
                       eal == 1) {
                if ((total / row_len) * row_bytes <= size) {
                    for (long long k = 0; k < total; k++) {
                        long long at = (k / row_len) * row_bytes * 8 + (k % row_len) * eb;
                        overlayDecodeBitsAt(&b->elements[k], b->element_type_def, src, at, eb, depth + 1);
                    }
                }
            } else {
                long long es = size / total;
                for (long long k = 0; k < total && es > 0; k++) {
                    overlayDecodeAt(&b->elements[k], b->element_type_def, src + k * es, es, depth + 1);
                }
            }
            if (!in_place) overlayReplace(cell, fresh);
            return;
        }
        case TYPE_RECORD: {
            RecordObj *cur = PSCAL_VALUE_PTR(*cell, RecordObj);
            if (!cur) return;
            if (pscalStorageShares(&cur->header) == 0) {
                overlayDecodeRecord(cur, src, size, depth);
                return;
            }
            Value fresh = makeCopyOfValue(cell);
            RecordObj *r = PSCAL_VALUE_PTR(fresh, RecordObj);
            if (!r || r == cur) { freeValue(&fresh); return; }
            overlayDecodeRecord(r, src, size, depth);
            overlayReplace(cell, fresh);
            return;
        }
        case TYPE_POINTER:
            /* A pointer read from a typed file: a file holds no address
             * this program can use, so it reads as nil. */
            if (PSCAL_VALUE_PTR(*cell, PointerObj)) AS_POINTER(*cell) = NULL;
            return;
        default:
            if (isIntlikeType(t) && t != TYPE_THREAD) {
                uint64_t bits = overlayGetUInt(src, size);
                long long val = (long long)bits;
                if (overlaySignedType(t) && size < 8) {
                    int shift = (int)(64 - 8 * size);
                    val = (long long)((int64_t)(bits << shift) >> shift);
                }
                SET_INT_VALUE(cell, val);
            }
            return;
    }
}

void pscalOverlayDecode(Value *cell, AST *type_def, const uint8_t *src, long long size) {
    overlayDecodeAt(cell, type_def, src, size, 0);
}

/* A field of record r into (or from) its place in r's overlay bytes
 * (nbytes long): off and size as pscalOverlayMeasure gives them, bits for
 * a bitpacked record and bytes otherwise. */
void pscalOverlayEncodeField(const RecordObj *r, const Value *v, AST *type_def, uint8_t *bytes, long long nbytes,
                             long long off, long long size) {
    if (!r || off < 0 || size <= 0) return;
    if (r->pack_align == PSCAL_PACK_BITS) {
        if (off + size <= nbytes * 8) overlayEncodeBitsAt(v, type_def, bytes, off, size, 0);
    } else if (off + size <= nbytes) {
        overlayEncodeAt(v, type_def, bytes + off, size, 0);
    }
}

void pscalOverlayDecodeField(const RecordObj *r, Value *cell, AST *type_def, const uint8_t *bytes, long long nbytes,
                             long long off, long long size) {
    if (!r || off < 0 || size <= 0) return;
    if (r->pack_align == PSCAL_PACK_BITS) {
        if (off + size <= nbytes * 8) overlayDecodeBitsAt(cell, type_def, bytes, off, size, 0);
    } else if (off + size <= nbytes) {
        overlayDecodeAt(cell, type_def, bytes + off, size, 0);
    }
}

static bool computeValueSizeBytesInternal(const Value *value, long long *out_bytes, int depth) {
    if (!value || !out_bytes || depth > 16) {
        return false;
    }
    if (frontendIsPascal()) {
        VarType vt = VALUE_TYPE(*value);
        if (vt == TYPE_RECORD || vt == TYPE_ENUM ||
            (vt == TYPE_ARRAY && PSCAL_VALUE_PTR(*value, ArrayObj) && PSCAL_VALUE_PTR(*value, ArrayObj)->is_dynamic) ||
            (vt == TYPE_ARRAY && PSCAL_VALUE_PTR(*value, ArrayObj) &&
             (PSCAL_VALUE_PTR(*value, ArrayObj)->element_type == TYPE_RECORD ||
              PSCAL_VALUE_PTR(*value, ArrayObj)->is_bitpacked ||
              /* elements of a subrange type take its size (1..5: 1 byte) */
              (isIntlikeType(PSCAL_VALUE_PTR(*value, ArrayObj)->element_type) &&
               !PSCAL_VALUE_PTR(*value, ArrayObj)->is_packed &&
               pascalSubrangeSize(PSCAL_VALUE_PTR(*value, ArrayObj)->element_type_def) > 0)))) {
            long long a = 1;
            return pascalValueLayout(value, NULL, depth, out_bytes, &a);
        }
    }

    switch (VALUE_TYPE(*value)) {
        case TYPE_POINTER:
            /* Pascal SizeOf should treat any pointer value as pointer-sized. */
            *out_bytes = (long long)sizeof(void*);
            return true;
        case TYPE_STRING:
            if (STRING_MAX_LENGTH(*value) > 0) {
                *out_bytes = (long long)STRING_MAX_LENGTH(*value) + 1;
            } else {
                *out_bytes = (long long)sizeof(char*);
            }
            return true;
        case TYPE_ARRAY: {
            int total = calculateArrayTotalSize(value);
            if (total < 0) {
                total = 0;
            }
            long long elem_size = 0;
            bool have_elem = false;
            // arrayUsesPackedBytes must be checked before AS_ARRAY(*value):
            // raw/elements are a union inside ArrayObj (VM 2.0 Phase 4e/4f).
            if (ARRAY_ELEMENT_TYPE(*value) == TYPE_SET &&
                pascalSetTypeSize(ARRAY_ELEMENT_TYPE_DEF(*value), &elem_size)) {
                have_elem = true;   /* a set's size is its type's, not its contents' */
            }
            if (!have_elem && !arrayUsesPackedBytes(value) && AS_ARRAY(*value) && total > 0) {
                for (int i = 0; i < total; ++i) {
                    if (computeValueSizeBytesInternal(&AS_ARRAY(*value)[i], &elem_size, depth + 1)) {
                        have_elem = true;
                        break;
                    }
                }
            }
            if (!have_elem && ARRAY_ELEMENT_TYPE(*value) != TYPE_VOID) {
                have_elem = builtinSizeForVarType(ARRAY_ELEMENT_TYPE(*value), &elem_size);
                if (!have_elem) {
                    Value temp = makeValueForType(ARRAY_ELEMENT_TYPE(*value), ARRAY_ELEMENT_TYPE_DEF(*value), NULL);
                    have_elem = computeValueSizeBytesInternal(&temp, &elem_size, depth + 1);
                    freeValue(&temp);
                }
            }
            if (!have_elem) {
                return false;
            }
            long long count = (long long)total;
            if (elem_size > 0 && count > 0 && elem_size > LLONG_MAX / count) {
                return false;
            }
            *out_bytes = elem_size * count;
            return true;
        }
        case TYPE_RECORD: {
            long long total = 0;
            const Value* seen_storage[128];
            int seen_count = 0;
            for (FieldValue *field = AS_RECORD(*value); field; field = field->next) {
                const Value *fieldValue = fieldValueStorageConst(field);
                bool already_counted = false;
                for (int i = 0; i < seen_count; i++) {
                    if (seen_storage[i] == fieldValue) {
                        already_counted = true;
                        break;
                    }
                }
                if (already_counted) {
                    continue;
                }
                long long field_size = 0;
                if (VALUE_TYPE(*fieldValue) == TYPE_SET && field->type_def &&
                    pascalSetTypeSize(field->type_def, &field_size)) {
                    /* a set field: its type's size */
                } else if (!computeValueSizeBytesInternal(fieldValue, &field_size, depth + 1)) {
                    return false;
                }
                if (seen_count < (int)(sizeof(seen_storage) / sizeof(seen_storage[0]))) {
                    seen_storage[seen_count++] = fieldValue;
                }
                total += field_size;
            }
            *out_bytes = total;
            return true;
        }
        case TYPE_SET:
            /* A set's size is its type's (pascalSetTypeSize); a set value
             * alone does not say which type that is, and the count of what
             * it holds is not a size. */
            return false;
        case TYPE_NIL:
            *out_bytes = (long long)sizeof(void*);
            return true;
        default:
            if (builtinSizeForVarType(VALUE_TYPE(*value), out_bytes)) {
                return true;
            }
            return false;
    }
}

#ifdef SDL
static bool sdlReadKeyBufferHasData(void) {
    return gSdlReadKeyBufferCount > 0;
}

static int sdlReadKeyBufferPop(void) {
    if (!sdlReadKeyBufferHasData()) {
        return 0;
    }

    int value = gSdlReadKeyBuffer[gSdlReadKeyBufferStart];
    gSdlReadKeyBufferStart = (gSdlReadKeyBufferStart + 1) % SDL_READKEY_BUFFER_CAPACITY;
    gSdlReadKeyBufferCount--;
    return value & 0xFF;
}

static void sdlReadKeyBufferPushBytes(const int* bytes, int length) {
    if (!bytes || length <= 0) {
        return;
    }

    for (int i = 0; i < length; ++i) {
        if (gSdlReadKeyBufferCount >= SDL_READKEY_BUFFER_CAPACITY) {
            break;
        }
        int tail = (gSdlReadKeyBufferStart + gSdlReadKeyBufferCount) % SDL_READKEY_BUFFER_CAPACITY;
        gSdlReadKeyBuffer[tail] = bytes[i] & 0xFF;
        gSdlReadKeyBufferCount++;
    }
}

static int sdlTranslateKeycode(SDL_Keycode code, int* extraBytes, int* extraCount) {
    if (extraBytes) {
        extraBytes[0] = 0;
        extraBytes[1] = 0;
        extraBytes[2] = 0;
        extraBytes[3] = 0;
    }
    if (extraCount) {
        *extraCount = 0;
    }

    switch (code) {
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            return '\r';
        case SDLK_BACKSPACE:
            return '\b';
        case SDLK_TAB:
            return '\t';
        case SDLK_ESCAPE:
            return 27;
        case SDLK_DELETE:
            return 127;
        case SDLK_LEFT:
            if (extraBytes && extraCount) {
                extraBytes[0] = '[';
                extraBytes[1] = 'D';
                *extraCount = 2;
            }
            return 27;
        case SDLK_RIGHT:
            if (extraBytes && extraCount) {
                extraBytes[0] = '[';
                extraBytes[1] = 'C';
                *extraCount = 2;
            }
            return 27;
        case SDLK_UP:
            if (extraBytes && extraCount) {
                extraBytes[0] = '[';
                extraBytes[1] = 'A';
                *extraCount = 2;
            }
            return 27;
        case SDLK_DOWN:
            if (extraBytes && extraCount) {
                extraBytes[0] = '[';
                extraBytes[1] = 'B';
                *extraCount = 2;
            }
            return 27;
        case SDLK_HOME:
            if (extraBytes && extraCount) {
                extraBytes[0] = '[';
                extraBytes[1] = 'H';
                *extraCount = 2;
            }
            return 27;
        case SDLK_END:
            if (extraBytes && extraCount) {
                extraBytes[0] = '[';
                extraBytes[1] = 'F';
                *extraCount = 2;
            }
            return 27;
        case SDLK_KP_0:
            return '0';
        case SDLK_KP_1:
            return '1';
        case SDLK_KP_2:
            return '2';
        case SDLK_KP_3:
            return '3';
        case SDLK_KP_4:
            return '4';
        case SDLK_KP_5:
            return '5';
        case SDLK_KP_6:
            return '6';
        case SDLK_KP_7:
            return '7';
        case SDLK_KP_8:
            return '8';
        case SDLK_KP_9:
            return '9';
        case SDLK_KP_PERIOD:
            return '.';
        case SDLK_KP_DIVIDE:
            return '/';
        case SDLK_KP_MULTIPLY:
            return '*';
        case SDLK_KP_MINUS:
            return '-';
        case SDLK_KP_PLUS:
            return '+';
        case SDLK_KP_EQUALS:
            return '=';
        default:
            break;
    }

    if (code >= 32 && code <= 126) {
        return (int)code;
    }

    if (code >= 0 && code <= 255) {
        return (int)(code & 0xFF);
    }

    return 0;
}

static int sdlFetchReadKeyChar(VM *vm) {
    if (!sdlIsGraphicsActive()) {
        return -1;
    }

    if (sdlReadKeyBufferHasData()) {
        return sdlReadKeyBufferPop();
    }

    int extraBytes[4];
    SDL_Keycode keycode;

    for (;;) {
        keycode = sdlWaitNextKeycode(vm);
        if (keycode == SDLK_UNKNOWN) {
            return 0;
        }

        int extraCount = 0;
        int translated = sdlTranslateKeycode(keycode, extraBytes, &extraCount);
        if (extraCount > 0) {
            sdlReadKeyBufferPushBytes(extraBytes, extraCount);
        }

        if (translated != 0) {
            return translated & 0xFF;
        }

        if (sdlReadKeyBufferHasData()) {
            return sdlReadKeyBufferPop();
        }
    }
}
#endif

#ifndef SDL
#if defined(__GNUC__) || defined(__clang__)
#define SDL_UNUSED_FUNC __attribute__((unused))
#else
#define SDL_UNUSED_FUNC
#endif
static Value SDL_UNUSED_FUNC vmBuiltinSDLUnavailable(VM* vm, int arg_count, Value* args) {
    (void)arg_count;
    (void)args;
    const char* name = (vm && vm->current_builtin_name) ? vm->current_builtin_name : "This built-in";
    runtimeError(vm, "Built-in '%s' requires SDL support. Rebuild with -DSDL=ON to enable it.", name);
    if (vm) {
        vm->abort_requested = true;
    }
    return makeNil();
}
#define SDL_HANDLER(fn) vmBuiltinSDLUnavailable
#undef SDL_UNUSED_FUNC
#else
#define SDL_HANDLER(fn) fn
#endif

// Per-thread state to keep core builtins thread-safe
static _Thread_local DIR* dos_dir = NULL; // Used by dosFindfirst/findnext

/* Random number seeding.
 *
 * rand_seed is per-thread, which is what keeps the draws thread-safe -- but a
 * worker thread that never seeds itself starts from the same constant as every
 * other worker and draws an IDENTICAL stream. That made every `par` branch
 * produce the same "random" numbers, so a parallel sampler silently computed
 * the same draws in each branch and reported a confidently wrong aggregate.
 * Randomize() only ever touched the calling thread, so it could not fix this,
 * and calling it inside each branch did not help either: it seeded from
 * time(NULL), whose whole-second resolution handed both branches the same value.
 *
 * Each thread now derives its own seed on first use from a shared base mixed
 * with a unique per-thread index. That gives all three properties at once:
 *   - branches diverge, because their indices differ;
 *   - with no Randomize() the base stays at its default, so a run is still
 *     bit-for-bit reproducible (each thread deterministically from its index);
 *   - Randomize() moves the base using sub-second entropy, so back-to-back runs
 *     differ -- time(NULL) alone repeats for anything launched twice in a second.
 *
 * Thread indices are handed out in the order threads first draw a number, so
 * *which* branch gets which stream is not deterministic across runs. The
 * streams themselves are independent, which is the property that matters here;
 * pinning a stream to a particular branch would need a branch id the VM does
 * not expose to builtins.
 */
static _Thread_local unsigned int rand_seed = 1;
static _Thread_local int rand_seed_ready = 0;
static _Thread_local unsigned int rand_thread_index = 0;
static _Thread_local int rand_thread_index_ready = 0;
static atomic_uint gRandBaseSeed = 1u;
static atomic_uint gRandThreadCounter = 0u;

/* splitmix32-style avalanche: adjacent indices must not yield adjacent seeds,
 * or the generator's early outputs stay visibly correlated between branches. */
static unsigned int randMixSeed(unsigned int base, unsigned int index) {
    unsigned int x = base + index * 0x9E3779B9u;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static unsigned int randThreadIndex(void) {
    if (!rand_thread_index_ready) {
        rand_thread_index = atomic_fetch_add(&gRandThreadCounter, 1u);
        rand_thread_index_ready = 1;
    }
    return rand_thread_index;
}

static void randEnsureSeeded(void) {
    if (!rand_seed_ready) {
        rand_seed = randMixSeed(atomic_load(&gRandBaseSeed), randThreadIndex());
        rand_seed_ready = 1;
    }
}

/* time(NULL) has whole-second resolution; fold in nanoseconds so two runs
 * started inside the same second do not replay the same sequence. */
static unsigned int randEntropy(void) {
    unsigned int entropy = (unsigned int)time(NULL);
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0) {
        entropy ^= (unsigned int)tv.tv_usec * 0x9E3779B9u;
    }
    return entropy;
}

// Terminal cursor helper
static int getCursorPosition(int *row, int *col);

// Small buffer to requeue bytes we peek during ReadKey (e.g., when skipping
// DSR responses). Keeps console input lossless when we consume more than one
// byte while deciding what to return.
static _Thread_local unsigned char gReadKeyBuf[64];
static _Thread_local int gReadKeyBufStart = 0;
static _Thread_local int gReadKeyBufCount = 0;
#if defined(PSCAL_TARGET_IOS)
static _Thread_local bool gReadKeyPendingCaretControl = false;
#endif

static bool readKeyBufHasData(void) {
    return gReadKeyBufCount > 0;
}

static int readKeyBufPop(void) {
    if (!readKeyBufHasData()) {
        return -1;
    }
    int value = gReadKeyBuf[gReadKeyBufStart];
    gReadKeyBufStart = (gReadKeyBufStart + 1) % (int)sizeof(gReadKeyBuf);
    gReadKeyBufCount--;
    return value;
}

static void readKeyBufPush(unsigned char byte) {
    if (gReadKeyBufCount >= (int)sizeof(gReadKeyBuf)) {
        return;
    }
    int tail = (gReadKeyBufStart + gReadKeyBufCount) % (int)sizeof(gReadKeyBuf);
    gReadKeyBuf[tail] = byte;
    gReadKeyBufCount++;
}

/* Is the escape sequence captured so far complete? CSI (ESC [ ... final
 * byte 0x40-0x7E, with the Linux console's ESC [ [ x function keys), SS3
 * (ESC O x) and Alt+key (ESC x) all end at a known byte, so ReadKey can stop
 * there instead of waiting out its timeout after every arrow key. */
static bool readKeySeqComplete(const unsigned char *seq, size_t len) {
    if (len < 2) {
        return false;
    }
    if (seq[1] == '[') {
        if (len < 3) {
            return false;
        }
        if (len == 3 && seq[2] == '[') {
            return false;
        }
        unsigned char last = seq[len - 1];
        return last >= 0x40 && last <= 0x7E;
    }
    if (seq[1] == 'O') {
        return len >= 3;
    }
    return true;
}

/* fcntl on the command's stdin. On iOS fd 0 is a slot in its vproc's table, and the
 * host's fd 0 has nothing to do with it. The other fcntl calls in this file are on
 * host descriptors (the SIGINT pipe, a stream's translated fd) and stay raw. */
static int vmStdinFcntl(int cmd, int arg) {
#if defined(PSCAL_TARGET_IOS)
    return vprocFcntlShim(STDIN_FILENO, cmd, arg);
#else
    return fcntl(STDIN_FILENO, cmd, arg);
#endif
}

// Fetch a console byte, skipping any stray DSR responses (ESC [ row ; col R)
// that may have been sent by the terminal for cursor queries. Ensures those
// sequences do not satisfy ReadKey.
// NO_MORE: no key will ever come, the input is at its end or gone.
static int readKeyFetchConsoleByte(VM *vm, bool *no_more) {
    for (;;) {
        if (readKeyBufHasData()) {
            return readKeyBufPop();
        }
        unsigned char ch = 0;
        if (!vmWaitBegin(vm)) {
            return 0;
        }
#if defined(PSCAL_TARGET_IOS)
        ssize_t n = vprocReadShim(STDIN_FILENO, &ch, 1);
#else
        ssize_t n = read(STDIN_FILENO, &ch, 1);
#endif
        vmWaitEnd(vm);
        if (n != 1) {
            *no_more = n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK);
            return 0;
        }
        if (ch != 0x1B) {
            return (int)ch;
        }

        /* Capture the full sequence after ESC to decide if it's a DSR reply. */
        unsigned char seq[64];
        size_t seq_len = 0;
        seq[seq_len++] = 0x1B;

        int orig_flags = vmStdinFcntl(F_GETFL, 0);
        bool toggled_nonblock = false;
        if (orig_flags != -1 && (orig_flags & O_NONBLOCK) == 0) {
            if (vmStdinFcntl(F_SETFL, orig_flags | O_NONBLOCK) == 0) {
                toggled_nonblock = true;
            }
        }

        /* Wait at most this long for the rest of a sequence; a lone ESC
         * key press costs this much. A complete sequence ends the wait at
         * once (it used to wait 200 ms after every arrow key too). */
        const int max_wait_ms = 100;
        int waited_ms = 0;
        while (seq_len < sizeof(seq) && !readKeySeqComplete(seq, seq_len)) {
            unsigned char b = 0;
#if defined(PSCAL_TARGET_IOS)
            ssize_t m = vprocReadShim(STDIN_FILENO, &b, 1);
#else
            ssize_t m = read(STDIN_FILENO, &b, 1);
#endif
            if (m == 1) {
                seq[seq_len++] = b;
                continue;
            }
            if (m < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && waited_ms < max_wait_ms) {
                struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
                (void)poll(&pfd, 1, 10);
                waited_ms += 10;
                continue;
            }
            break;
        }

        if (toggled_nonblock && orig_flags != -1) {
            vmStdinFcntl(F_SETFL, orig_flags);
        }

        /* Check if the captured sequence is ESC [ digits ; digits R */
        bool is_dsr = false;
        size_t r_pos = 0;
        for (size_t i = 0; i < seq_len; ++i) {
            if (seq[i] == 'R') {
                r_pos = i;
                break;
            }
        }
        if (seq_len >= 4 && seq[0] == 0x1B && seq[1] == '[' && r_pos > 2) {
            bool ok = true;
            bool saw_digit = false;
            bool saw_sep = false;
            for (size_t i = 2; i < r_pos; ++i) {
                unsigned char b = seq[i];
                if (b >= '0' && b <= '9') {
                    saw_digit = true;
                    continue;
                }
                if (b == ';') {
                    if (!saw_digit) { ok = false; break; }
                    saw_sep = true;
                    saw_digit = false;
                    continue;
                }
                ok = false;
                break;
            }
            if (ok && saw_digit && saw_sep) {
                is_dsr = true;
            }
        }

        /* The FIFO is empty here (this function only reads the console once
         * it is), so the bytes go back in in their arrival order. They used to
         * be pushed last-first, which made Up-arrow (ESC [ A) read back as
         * 'A', '[', ESC. */
        if (is_dsr) {
            /* Discard the DSR sequence and continue. Preserve any trailing bytes after R. */
            for (size_t i = r_pos + 1; i < seq_len; ++i) {
                readKeyBufPush(seq[i]);
            }
            continue;
        }

        /* Not a DSR: hand back the first byte, queue the rest. */
        for (size_t i = 1; i < seq_len; ++i) {
            readKeyBufPush(seq[i]);
        }
        return seq[0];
    }
}

// Real -> integer for int/trunc/round/floor/ceil. `x` is already integral (the
// caller applied truncl/roundl/floorl/ceill). The result is as wide as it needs
// to be: makeInt() alone tags TYPE_INT32, which turned int(5000000000.0) into
// 705032704 and round(-3000000000.0) into 1294967296. A Real with no 64-bit
// integer value (NaN, an infinity, |x| >= 2^63) is a runtime error, because
// casting it is undefined behaviour in C (int(1e20) came back as -1).
static Value vmRealToIntResult(VM* vm, const char* who, long double x) {
    if (x >= -9223372036854775808.0L && x < 9223372036854775808.0L) {
        return pscalIntResultNarrow((long long)x);
    }
    runtimeError(vm, "Runtime Error: %s(%.16Lg) has no 64-bit integer value.", who, x);
    return makeInt(0);
}

// ---- CLike-style conversion helpers (Phase 1) ----
static Value vmBuiltinToInt(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "int(x) expects 1 argument.");
        return makeInt(0);
    }
    Value v = args[0];
    long long i = 0;
    if (isRealType(VALUE_TYPE(v)) && frontendIsPascal()) {
        /* Pascal's Int(x) is the integer part as a real: Int(-7.5) = -7.0. */
        return makeReal(truncl(AS_REAL(v)));
    }
    if (isRealType(VALUE_TYPE(v))) {
        return vmRealToIntResult(vm, "int", truncl(AS_REAL(v))); // toward zero, like a C cast
    } else if (IS_INTLIKE(v)) {
        return pscalIntResultLike1(v, AS_INTEGER(v));
    } else if (VALUE_TYPE(v) == TYPE_BOOLEAN) {
        i = VAL_INT(v) ? 1 : 0;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        i = AS_CHAR(v);
    } else {
        i = 0;
    }
    return makeInt(i);
}

static Value vmBuiltinToDouble(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "double(x) expects 1 argument.");
        return makeReal(0.0);
    }
    Value v = args[0];
    long double d = 0.0L;
    if (isRealType(VALUE_TYPE(v))) {
        d = AS_REAL(v);
    } else if (IS_INTLIKE(v)) {
        d = asLd(v); // An unsigned 64-bit value past 2^63 is not negative
    } else if (VALUE_TYPE(v) == TYPE_BOOLEAN) {
        d = VAL_INT(v) ? 1.0L : 0.0L;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        d = (long double)AS_CHAR(v);
    } else {
        d = 0.0L;
    }
    return makeReal(d);
}

static Value vmBuiltinToFloat(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "float(x) expects 1 argument.");
        return makeFloat(0.0f);
    }
    Value v = args[0];
    float f = 0.0f;
    if (IS_NUMERIC(v)) {
        f = asFlt(v);
    } else if (VALUE_TYPE(v) == TYPE_BOOLEAN) {
        f = VAL_INT(v) ? 1.0f : 0.0f;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        f = (float)AS_CHAR(v);
    } else {
        f = 0.0f;
    }
    return makeFloat(f);
}

static Value vmBuiltinToChar(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "char(x) expects 1 argument.");
        return makeChar('\0');
    }
    Value v = args[0];
    unsigned char c = 0;
    if (isRealType(VALUE_TYPE(v))) {
        long double d = AS_REAL(v);
        // Casting a NaN, an infinity or |x| >= 2^63 to an integer is
        // undefined behaviour in C; like int(x), that is an error.
        if (!(d > -9223372036854775809.0L && d < 9223372036854775808.0L)) {
            runtimeError(vm, "Runtime Error: char(%.16Lg) has no integer value.", d);
            return makeChar('\0');
        }
        c = (unsigned char)((long long)d); // truncate then narrow
    } else if (IS_INTLIKE(v)) {
        c = (unsigned char)AS_INTEGER(v);
    } else if (VALUE_TYPE(v) == TYPE_BOOLEAN) {
        c = VAL_INT(v) ? 1 : 0;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        c = (unsigned char)AS_CHAR(v);
    } else {
        c = 0;
    }
    return makeChar((int)c);
}

static Value vmBuiltinToByte(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "byte(x) expects 1 argument.");
        return makeByte(0);
    }
    Value v = args[0];
    unsigned char b = 0;
    if (isRealType(VALUE_TYPE(v))) {
        long double d = AS_REAL(v);
        // See char(x): an out-of-range cast is undefined behaviour.
        if (!(d > -9223372036854775809.0L && d < 9223372036854775808.0L)) {
            runtimeError(vm, "Runtime Error: byte(%.16Lg) has no integer value.", d);
            return makeByte(0);
        }
        b = (unsigned char)((long long)d);
    } else if (IS_INTLIKE(v)) {
        b = (unsigned char)AS_INTEGER(v);
    } else if (VALUE_TYPE(v) == TYPE_BOOLEAN) {
        b = VAL_INT(v) ? 1 : 0;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        b = (unsigned char)AS_CHAR(v);
    } else if (isPascalStringType(VALUE_TYPE(v)) && AS_STRING(v) && AS_STRING(v)[0] != '\0') {
        /* byte(Text) had no case at all, so any Text argument silently fell
         * through to the `else { b = 0; }` default below -- no error, just
         * wrong data (byte("a") returned 0, not 97). A Byte is inherently an
         * 8-bit value, so this takes the raw first byte rather than
         * decoding a full UTF-8 codepoint (unlike ord(), which returns the
         * full codepoint) -- correct for the common single-char-Text case
         * this builtin exists for, and a defined (if lossy) truncation for
         * a non-ASCII leading byte, consistent with Byte's 0-255 range. */
        b = (unsigned char)AS_STRING(v)[0];
    } else {
        b = 0;
    }
    return makeByte(b);
}

static Value vmBuiltinToBool(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "bool(x) expects 1 argument.");
        return makeBoolean(0);
    }
    Value v = args[0];
    int truth = 0;
    if (isRealType(VALUE_TYPE(v))) {
        truth = (AS_REAL(v) != 0.0L);
    } else if (IS_INTLIKE(v)) {
        truth = (AS_INTEGER(v) != 0);
    } else if (VALUE_TYPE(v) == TYPE_BOOLEAN) {
        truth = VAL_INT(v) ? 1 : 0;
    } else if (VALUE_TYPE(v) == TYPE_CHAR) {
        truth = (AS_CHAR(v) != 0);
    } else {
        truth = 0;
    }
    return makeBoolean(truth);
}

// The new dispatch table for the VM - MUST be defined before the function that uses it
// Legacy entries remain sorted alphabetically by name (lowercase). Append new builtins at the
// end of the array to avoid shifting established builtin IDs.
// SDL/graphics builtins use NULL placeholders; registerGraphicsBuiltins() overrides them when
// SDL support is enabled so legacy builtin IDs remain stable.
static VmBuiltinMapping vmBuiltinDispatchTable[] = {
    {"abs", vmBuiltinAbs},
    {"apiReceive", vmBuiltinApiReceive},
    {"apiSend", vmBuiltinApiSend},
    {"httpsession", vmBuiltinHttpSession},
    {"httpclose", vmBuiltinHttpClose},
    {"httperrorcode", vmBuiltinHttpErrorCode},
    {"httpgetlastheaders", vmBuiltinHttpGetLastHeaders},
    {"httpgetheader", vmBuiltinHttpGetHeader},
    {"httpsetheader", vmBuiltinHttpSetHeader},
    {"httpclearheaders", vmBuiltinHttpClearHeaders},
    {"httpsetoption", vmBuiltinHttpSetOption},
    {"httprequest", vmBuiltinHttpRequest},
    {"httprequesttofile", vmBuiltinHttpRequestToFile},
    {"httprequestasync", vmBuiltinHttpRequestAsync},
    {"httprequestasynctofile", vmBuiltinHttpRequestAsyncToFile},
    {"httpisdone", vmBuiltinHttpIsDone},
    {"httptryawait", vmBuiltinHttpTryAwait},
    {"httpcancel", vmBuiltinHttpCancel},
    {"httpgetasyncprogress", vmBuiltinHttpGetAsyncProgress},
    {"httpgetasynctotal", vmBuiltinHttpGetAsyncTotal},
    {"httpawait", vmBuiltinHttpAwait},
    {"httplasterror", vmBuiltinHttpLastError},
    {"jsonget", vmBuiltinJsonGet},
    {"append", vmBuiltinAppend},
    {"arccos", vmBuiltinArccos},
    {"arcsin", vmBuiltinArcsin},
    {"arctan", vmBuiltinArctan},
    {"assign", vmBuiltinAssign},
    {"assignfile", vmBuiltinAssign},
    {"beep", vmBuiltinBeep},
    {"biblinktext", vmBuiltinBlinktext},
    {"biboldtext", vmBuiltinBoldtext},
    {"biclrscr", vmBuiltinClrscr},
    {"bilowvideo", vmBuiltinLowvideo},
    {"binormvideo", vmBuiltinNormvideo},
    {"biunderlinetext", vmBuiltinUnderlinetext},
    {"biwherex", vmBuiltinWherex},
    {"biwherey", vmBuiltinWherey},
    {"blinktext", vmBuiltinBlinktext},
    {"boldtext", vmBuiltinBoldtext},
    {"bool", vmBuiltinToBool},
    {"byte", vmBuiltinToByte},
    {"bytecodeversion", vmBuiltinBytecodeVersion},
    {"ceil", vmBuiltinCeil},
    {"char", vmBuiltinToChar},
    {"chr", vmBuiltinChr},
    {"cleardevice", NULL},
    {"clreol", vmBuiltinClreol},
    {"clrscr", vmBuiltinClrscr},
    {"close", vmBuiltinClose},
    {"closefile", vmBuiltinClose},
    {"closegraph", NULL},
    {"closegraph3d", NULL},
    {"copy", vmBuiltinCopy},
    {"cos", vmBuiltinCos},
    {"cosh", vmBuiltinCosh},
    {"cotan", vmBuiltinCotan},
    {"cursoroff", vmBuiltinCursoroff},
    {"cursoron", vmBuiltinCursoron},
    {"createtargettexture", NULL}, // Moved
    {"createtexture", NULL}, // Moved
    {"dec", vmBuiltinDec},
    {"delay", vmBuiltinDelay},
    {"deline", vmBuiltinDeline},
    {"destroytexture", NULL},
    {"dispose", vmBuiltinDispose},
    {"dnslookup", vmBuiltinDnsLookup},
    {"dosExec", vmBuiltinDosExec},
    {"dosFindfirst", vmBuiltinDosFindfirst},
    {"dosFindnext", vmBuiltinDosFindnext},
    {"dosGetdate", vmBuiltinDosGetdate},
    {"dosGetenv", vmBuiltinDosGetenv},
    {"dosGetfattr", vmBuiltinDosGetfattr},
    {"dosGettime", vmBuiltinDosGettime},
    {"dosMkdir", vmBuiltinDosMkdir},
    {"dosRmdir", vmBuiltinDosRmdir},
    {"double", vmBuiltinToDouble},
    {"drawcircle", NULL}, // Moved
    {"drawline", NULL}, // Moved
    {"drawpolygon", NULL}, // Moved
    {"drawrect", NULL}, // Moved
    {"eof", vmBuiltinEof},
    {"erase", vmBuiltinErase},
    {"exec", vmBuiltinDosExec},
    {"exit", vmBuiltinExit},
    {"exp", vmBuiltinExp},
    {"fillcircle", NULL},
    {"fillrect", NULL},
    {"findfirst", vmBuiltinDosFindfirst},
    {"findnext", vmBuiltinDosFindnext},
    {"float", vmBuiltinToFloat},
    {"floor", vmBuiltinFloor},
    {"format", vmBuiltinFormat},
    {"formatfloat", vmBuiltinFormatfloat},
    {"freesound", NULL},
    {"getdate", vmBuiltinDosGetdate},
    {"getenv", vmBuiltinGetenv},
    {"getenvint", vmBuiltinGetenvint},
    {"getfattr", vmBuiltinDosGetfattr},
    {"getmaxx", NULL},
    {"getmaxy", NULL},
    {"getmousestate", NULL},
    {"getpixelcolor", NULL}, // Moved
    {"gettextsize", NULL},
    {"getticks", NULL},
    {"glbegin", NULL},
    {"glclear", NULL},
    {"glclearcolor", NULL},
    {"glcleardepth", NULL},
    {"glcolor3f", NULL},
    {"gldepthtest", NULL},
    {"glend", NULL},
    {"glfrustum", NULL},
    {"glloadidentity", NULL},
    {"glmatrixmode", NULL},
    {"glpopmatrix", NULL},
    {"glpushmatrix", NULL},
    {"glrotatef", NULL},
    {"glscalef", NULL},
    {"glperspective", NULL},
    {"glsetswapinterval", NULL},
    {"glswapwindow", NULL},
    {"gltranslatef", NULL},
    {"glvertex3f", NULL},
    {"glviewport", NULL},
    {"gettime", vmBuiltinDosGettime},
    {"graphloop", NULL},
    {"gotoxy", vmBuiltinGotoxy},
    {"halt", vmBuiltinHalt},
    {"hidecursor", vmBuiltinHidecursor},
    {"high", vmBuiltinHigh},
    {"highvideo", vmBuiltinHighvideo},
    {"inc", vmBuiltinInc},
    {"initgraph", NULL},
    {"initgraph3d", NULL},
    {"initsoundsystem", NULL},
    {"inittextsystem", NULL},
    {"insline", vmBuiltinInsline},
    {"int", vmBuiltinToInt},
    {"inttostr", vmBuiltinInttostr},
    {"invertcolors", vmBuiltinInvertcolors},
    {"ioresult", vmBuiltinIoresult},
    {"issoundplaying", NULL}, // Moved
    {"keypressed", vmBuiltinKeypressed},
    {"length", vmBuiltinLength},
    {"ln", vmBuiltinLn},
    {"log10", vmBuiltinLog10},
    {"loadimagetotexture", NULL}, // Moved
    {"loadsound", NULL},
    {"low", vmBuiltinLow},
    {"lowvideo", vmBuiltinLowvideo},
    {"max", vmBuiltinMax},
    {"min", vmBuiltinMin},
    {"clamp", vmBuiltinClamp},
    {"mkdir", vmBuiltinDosMkdir},
    {"mstreamcreate", vmBuiltinMstreamcreate},
    {"mstreamfree", vmBuiltinMstreamfree},
    {"mstreamloadfromfile", vmBuiltinMstreamloadfromfile},
    {"mstreamsavetofile", vmBuiltinMstreamsavetofile},
    {"mstreambuffer", vmBuiltinMstreambuffer},
    {"mstreamappendbyte", vmBuiltinMstreamAppendByte},
    {"newobj", vmBuiltinNewObj},
    {"new", vmBuiltinNew},
    {"normalcolors", vmBuiltinNormalcolors},
    {"normvideo", vmBuiltinNormvideo},
    {"ord", vmBuiltinOrd},
    {"outtextxy", NULL}, // Moved
    {"paramcount", vmBuiltinParamcount},
    {"paramstr", vmBuiltinParamstr},
    {"playsound", NULL},
    {"stopallsounds", NULL},
    {"pollkey", NULL},
    {"iskeydown", NULL},
    {"popscreen", vmBuiltinPopscreen},
    {"pos", vmBuiltinPos},
    {"power", vmBuiltinPower},
    {"printf", vmBuiltinPrintf},
    {"fopen", vmBuiltinFopen},
    {"fclose", vmBuiltinFclose},
    {"pushscreen", vmBuiltinPushscreen},
    {"putpixel", NULL},
    {"write", vmBuiltinWrite}, // Preserve legacy builtin id for write
    {"fprintf", vmBuiltinFprintf}, // Registered after write to avoid shifting legacy id 176
    {"quitsoundsystem", NULL},
    {"quittextsystem", NULL},
    {"random", vmBuiltinRandom},
    {"randomize", vmBuiltinRandomize},
    {"read", vmBuiltinRead},
    {"readkey", vmBuiltinReadkey},
    {"readln", vmBuiltinReadln},
    {"real", vmBuiltinReal},
    {"realtostr", vmBuiltinRealtostr},
    {"rename", vmBuiltinRename},
    {"rendercopy", NULL}, // Moved
    {"rendercopyex", NULL}, // Moved
    {"rendercopyrect", NULL},
    {"rendertexttotexture", NULL},
    {"reset", vmBuiltinReset},
    {"restorecursor", vmBuiltinRestorecursor},
    {"rewrite", vmBuiltinRewrite},
    {"rmdir", vmBuiltinDosRmdir},
    {"round", vmBuiltinRound},
    {"savecursor", vmBuiltinSavecursor},
    {"screencols", vmBuiltinScreencols},
    {"screenrows", vmBuiltinScreenrows},
    {"setlength", vmBuiltinSetlength},
    {"setalphablend", NULL},
    {"setcolor", NULL}, // Moved
    {"setrendertarget", NULL}, // Moved
    {"setrgbcolor", NULL},
    {"showcursor", vmBuiltinShowcursor},
    {"sin", vmBuiltinSin},
    {"sinh", vmBuiltinSinh},
    {"socketaccept", vmBuiltinSocketAccept},
    {"socketbind", vmBuiltinSocketBind},
    {"socketbindaddr", vmBuiltinSocketBindAddr},
    {"socketclose", vmBuiltinSocketClose},
    {"socketconnect", vmBuiltinSocketConnect},
    {"socketcreate", vmBuiltinSocketCreate},
    {"socketlasterror", vmBuiltinSocketLastError},
    {"socketlisten", vmBuiltinSocketListen},
    {"socketpoll", vmBuiltinSocketPoll},
    {"socketreceive", vmBuiltinSocketReceive},
    {"socketsend", vmBuiltinSocketSend},
    {"socketsetblocking", vmBuiltinSocketSetBlocking},
    {"sqr", vmBuiltinSqr},
    {"sqrt", vmBuiltinSqrt},
    {"str", vmBuiltinStr},
    {"stringofchar", vmBuiltinStringOfChar},
    {"succ", vmBuiltinSucc},
    {"tan", vmBuiltinTan},
    {"tanh", vmBuiltinTanh},
    {"textbackground", vmBuiltinTextbackground},
    {"textbackgrounde", vmBuiltinTextbackgrounde},
    {"textcolor", vmBuiltinTextcolor},
    {"textcolore", vmBuiltinTextcolore},
    {"trim", vmBuiltinTrim},
    {"trunc", vmBuiltinTrunc},
    {"underlinetext", vmBuiltinUnderlinetext},
    {"upcase", vmBuiltinUpcase},
    {"toupper", vmBuiltinUpcase},
    {"updatescreen", NULL},
    {"updatetexture", NULL},
    {"val", vmBuiltinVal},
    {"valreal", vmBuiltinValreal},
    {"vmversion", vmBuiltinVMVersion},
    {"waitkeyevent", NULL}, // Moved
    {"wherex", vmBuiltinWherex},
    {"wherey", vmBuiltinWherey},
    {"window", vmBuiltinWindow},
    {"quitrequested", vmBuiltinQuitrequested},
    {"getscreensize", NULL},
    {"pollkeyany", vmBuiltinPollkeyany},
    {"threadgetresult", vmBuiltinThreadGetResult},
    {"threadgetstatus", vmBuiltinThreadGetStatus},
    {"threadspawnbuiltin", vmBuiltinThreadSpawnBuiltin},
    {"waitforthread", vmBuiltinWaitForThread},
    {"threadcancel", vmBuiltinThreadCancel},
    {"threadlookup", vmBuiltinThreadLookup},
    {"threadpause", vmBuiltinThreadPause},
    {"threadpoolsubmit", vmBuiltinThreadPoolSubmit},
    {"threadresume", vmBuiltinThreadResume},
    {"threadsetname", vmBuiltinThreadSetName},
    {"threadstats", vmBuiltinThreadStats},
    {"threadstatsjson", vmBuiltinThreadStatsJson},
    {"atan2", vmBuiltinAtan2},
    {"blockread", vmBuiltinBlockread},
    {"blockwrite", vmBuiltinBlockwrite},
    {"sizeof", vmBuiltinSizeof},
    {"filesize", vmBuiltinFilesize},
    {"glcullface", NULL}, // Append new builtins at the end of the array to avoid shifting legacy IDs.
    {"gllinewidth", NULL},
    {"gldepthmask", NULL},
    {"gldepthfunc", NULL},
    {"fflush", vmBuiltinFflush},
    {"socketpeeraddr", vmBuiltinSocketPeerAddr},
    {"odd", vmBuiltinOdd},
    /* pow was briefly inserted next to power (mid-table), which shifted every
     * id after it and broke bytecode compatibility; appended here instead. */
    {"pow", vmBuiltinPower},   /* C-style alias of power(base, exp) */
    /* VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1):
     * appended here per this table's own append-only convention above. */
    {"taskspawn", vmBuiltinTaskSpawn},
    {"taskawait", vmBuiltinTaskAwait},
    {"taskdone", vmBuiltinTaskDone},
    {"taskcancel", vmBuiltinTaskCancel},
    /* VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2):
     * appended here per this table's own append-only convention above. */
    {"channelcreate", vmBuiltinChannelCreate},
    {"channelsend", vmBuiltinChannelSend},
    {"channelreceive", vmBuiltinChannelReceive},
    {"channeltrysend", vmBuiltinChannelTrySend},
    {"channeltryreceive", vmBuiltinChannelTryReceive},
    {"channelclose", vmBuiltinChannelClose},
    {"channelisclosed", vmBuiltinChannelIsClosed},
    /* Pascal's standard Delete, Insert, Assigned, GetTickCount and Move;
     * Pascal-only, see languageOnlyBuiltins. */
    {"delete", vmBuiltinPascalDelete},
    {"insert", vmBuiltinPascalInsert},
    {"assigned", vmBuiltinPascalAssigned},
    {"gettickcount", vmBuiltinPascalGetTickCount},
    {"move", vmBuiltinPascalMove},
    {"__pascal_to_ordinal", vmBuiltinPascalToOrdinal},
    /* CLike's and Rea's string insert/delete; see languageOnlyBuiltins. */
    {"strinsert", vmBuiltinStrInsert},
    {"strdelete", vmBuiltinStrDelete},
    /* Pascal's Pred; Pascal-only, see languageOnlyBuiltins. */
    {"pred", vmBuiltinPascalPred},
    /* Pascal's count of open try blocks; Pascal-only, see languageOnlyBuiltins. */
    {"__pas_try_enter", vmBuiltinPascalTryEnter},
    {"__pas_try_leave", vmBuiltinPascalTryLeave},
    {"__pas_raise_check", vmBuiltinPascalRaiseCheck},
    {"__pas_raise_unwind", vmBuiltinPascalRaiseUnwind},
    /* Free Pascal System routines and typed-file positioning; Pascal-only,
     * see languageOnlyBuiltins. */
    {"frac", vmBuiltinPascalFrac},
    {"concat", vmBuiltinPascalConcat},
    {"lo", vmBuiltinPascalLo},
    {"hi", vmBuiltinPascalHi},
    {"hexstr", vmBuiltinPascalHexStr},
    {"binstr", vmBuiltinPascalBinStr},
    {"runerror", vmBuiltinPascalRunError},
    {"assert", vmBuiltinPascalAssert},
    {"seek", vmBuiltinSeek},
    {"filepos", vmBuiltinFilePos},
    {"__pas_format_field", vmBuiltinPascalFormatField},
    {"eoln", vmBuiltinPascalEoln},
    {"seekeof", vmBuiltinPascalSeekEof},
    {"seekeoln", vmBuiltinPascalSeekEoln},
    {"getmem", vmBuiltinPascalGetMem},
    {"allocmem", vmBuiltinPascalGetMem},
    {"freemem", vmBuiltinPascalFreeMem},
    {"settextbuf", vmBuiltinPascalSetTextBuf},
    {"fileread", vmBuiltinPascalFileRead},
    {"__pas_md5_into", vmBuiltinPascalMd5Into},
    {"fillchar", vmBuiltinPascalFillChar},
    {"gettickcount64", vmBuiltinPascalGetTickCount},
    {"bsfbyte", vmBuiltinPascalBsfByte},
    {"bsfword", vmBuiltinPascalBsfWord},
    {"bsfdword", vmBuiltinPascalBsfDWord},
    {"bsfqword", vmBuiltinPascalBsfQWord},
    {"bsrbyte", vmBuiltinPascalBsrByte},
    {"bsrword", vmBuiltinPascalBsrWord},
    {"bsrdword", vmBuiltinPascalBsrDWord},
    {"bsrqword", vmBuiltinPascalBsrQWord},
    {"rolbyte", vmBuiltinPascalRolByte},
    {"rolword", vmBuiltinPascalRolWord},
    {"roldword", vmBuiltinPascalRolDWord},
    {"rolqword", vmBuiltinPascalRolQWord},
    {"rorbyte", vmBuiltinPascalRorByte},
    {"rorword", vmBuiltinPascalRorWord},
    {"rordword", vmBuiltinPascalRorDWord},
    {"rorqword", vmBuiltinPascalRorQWord},
    {"sarshortint", vmBuiltinPascalSarShortInt},
    {"sarsmallint", vmBuiltinPascalSarSmallInt},
    {"sarlongint", vmBuiltinPascalSarLongInt},
    {"sarint64", vmBuiltinPascalSarInt64},
    {"popcnt", vmBuiltinPascalPopCnt},
    {"swapendian", vmBuiltinPascalSwapEndian},
    {"__pas_element_pointer", vmBuiltinPascalElementPointer},
    {"__pas_value_array", vmBuiltinPascalValueArray},
    {"__pas_to_pointer", vmBuiltinPascalToPointer},
    {"__pas_pointer_value", vmBuiltinPascalPointerValue},
    {"__pas_interior_refs", vmBuiltinPascalInteriorRefs},
    {"getcurrentthreadid", vmBuiltinPascalGetCurrentThreadId},
    {"waitforthreadterminate", vmBuiltinPascalWaitForThreadTerminate},
    {"closethread", vmBuiltinPascalCloseThread},
    {"threadswitch", vmBuiltinPascalThreadSwitch},
    {"interlockedincrement", vmBuiltinPascalInterlockedIncrement},
    {"interlockeddecrement", vmBuiltinPascalInterlockedDecrement},
    {"interlockedexchange", vmBuiltinPascalInterlockedExchange},
    {"interlockedexchangeadd", vmBuiltinPascalInterlockedExchangeAdd},
    {"interlockedcompareexchange", vmBuiltinPascalInterlockedCompareExchange},
    {"interlockedincrement64", vmBuiltinPascalInterlockedIncrement},
    {"interlockeddecrement64", vmBuiltinPascalInterlockedDecrement},
    {"interlockedexchange64", vmBuiltinPascalInterlockedExchange},
    {"interlockedexchangeadd64", vmBuiltinPascalInterlockedExchangeAdd},
    {"interlockedcompareexchange64", vmBuiltinPascalInterlockedCompareExchange},
    {"__pas_overflow_checks", vmBuiltinPascalOverflowChecks},
    {"__pas_addr_one_past", vmBuiltinPascalAddrOnePast},
    {"comparetext", vmBuiltinPascalCompareText},
    {"comparestr", vmBuiltinPascalCompareStr},
    {"ansicomparetext", vmBuiltinPascalAnsiCompareText},
    {"ansicomparestr", vmBuiltinPascalAnsiCompareStr},
    {"syserrormessage", vmBuiltinPascalSysErrorMessage},
    {"__pas_view_pointer", vmBuiltinPascalViewPointer},
    {"__pas_to_pchar", vmBuiltinPascalToPChar},
    {"__pas_pchar_to_string", vmBuiltinPascalPCharToString},
    {"strpas", vmBuiltinPascalPCharToString},
    {"strlen", vmBuiltinPascalStrLen},
    {"strcopy", vmBuiltinPascalStrCopy},
    {"strpcopy", vmBuiltinPascalStrPCopy},
    {"strlcopy", vmBuiltinPascalStrLCopy},
    {"strplcopy", vmBuiltinPascalStrLCopy},
    {"strcat", vmBuiltinPascalStrCat},
    {"strcomp", vmBuiltinPascalStrComp},
    {"stricomp", vmBuiltinPascalStrIComp},
    {"strlcomp", vmBuiltinPascalStrLComp},
    {"strlicomp", vmBuiltinPascalStrLIComp},
    {"strend", vmBuiltinPascalStrEnd},
    {"strscan", vmBuiltinPascalStrScan},
    {"strpos", vmBuiltinPascalStrPos},
    {"strupper", vmBuiltinPascalStrUpper},
    {"strlower", vmBuiltinPascalStrLower},
    {"strnew", vmBuiltinPascalStrNew},
    {"stralloc", vmBuiltinPascalStrAlloc},
    {"strdispose", vmBuiltinPascalStrDispose},
    {"__pas_float_to_str_f", vmBuiltinPascalFloatToStrF},
    {"__pas_shift", vmBuiltinPascalShift},
    {"ifthen", vmBuiltinPascalIfThen},
    {"__pas_fmt_settings", vmBuiltinPascalFmtSettings},
    {"__pas_qarith", vmBuiltinPascalQArith},
    {"__pas_range", vmBuiltinPascalRange},
    {"__pas_randseed", vmBuiltinPascalRandSeed},
    {"__pas_mt_random", vmBuiltinPascalMtRandom},
    {"__pas_mt_random_real", vmBuiltinPascalMtRandomReal},
    {"__pas_open_array_value", vmBuiltinPascalOpenArrayValue},
    {"chdir", vmBuiltinDosChdir},
    {"__pas_iocheck", vmBuiltinPascalIoCheck},
    {"__pas_sysutils_on", vmBuiltinPascalSysUtilsOn},
    {"__pas_ansi_index", vmBuiltinPascalAnsiIndex},
    {"__pas_exc_errorcode", vmBuiltinPascalExcErrorCode},
    {"__scanf", vmBuiltinScanf},
    {"__remove", vmBuiltinRemovePath},
    {"__rename", vmBuiltinRenamePath},
    {"__pas_chars_of_text", vmBuiltinPascalCharsOfText},
    {"fillbyte", vmBuiltinPascalFillChar},
    {"fillword", vmBuiltinPascalFillWord},
    {"filldword", vmBuiltinPascalFillDWord},
    {"fillqword", vmBuiltinPascalFillQWord},
    {"indexbyte", vmBuiltinPascalIndexByte},
    {"indexchar", vmBuiltinPascalIndexChar},
    {"indexchar0", vmBuiltinPascalIndexChar0},
    {"indexword", vmBuiltinPascalIndexWord},
    {"indexdword", vmBuiltinPascalIndexDWord},
    {"indexqword", vmBuiltinPascalIndexQWord},
    {"comparebyte", vmBuiltinPascalCompareByte},
    {"comparechar", vmBuiltinPascalCompareChar},
    {"comparechar0", vmBuiltinPascalCompareChar0},
    {"compareword", vmBuiltinPascalCompareWord},
    {"comparedword", vmBuiltinPascalCompareDWord},
    {"reallocmem", vmBuiltinPascalReallocMem},
    {"readstr", vmBuiltinPascalReadStr},
    {"__cl_alloc", vmBuiltinCAlloc},
    {"__cl_typed", vmBuiltinCTyped},
    {"__cl_free", vmBuiltinCFree},
    {"__cl_realloc", vmBuiltinCRealloc},
    {"__cl_memcpy", vmBuiltinCMemcpy},
    {"__cl_memset", vmBuiltinCMemset},
    {"__cl_memcmp", vmBuiltinCMemcmp},
    {"__cl_element", vmBuiltinCElement},
    {"__cl_permute", vmBuiltinCPermute},
    {"__cl_text", vmBuiltinCText},
    {"__cl_sprintf", vmBuiltinCSprintf},
    {"__cl_fopen", vmBuiltinCFopen},
    {"__cl_file", vmBuiltinCFile},
    {"__cl_fgets", vmBuiltinCFgets},
    {"__cl_fread", vmBuiltinCFread},
    {"__cl_fwrite", vmBuiltinCFwrite},
    {"__cl_number", vmBuiltinCNumber},
    {"__cl_real", vmBuiltinCReal},
    {"__cl_math", vmBuiltinCMath},
    {"__cl_clock", vmBuiltinCClock},
    {"__cl_errno", vmBuiltinCErrno},
    {"__cl_scan", vmBuiltinCScan},
    {"__pas_at_exit", vmBuiltinPascalAtExit},
    {"__pas_array", vmBuiltinPascalArray},
    {"__pas_row_pointer", vmBuiltinPascalRowPointer},
    {"__pas_exit_done", vmBuiltinPascalExitDone},
    {"__pas_find_names", vmBuiltinPascalFindNames},
    {"__pas_file_info", vmBuiltinPascalFileInfo},
    {"__pas_local_seconds", vmBuiltinPascalLocalSeconds},
    {"delline", vmBuiltinDeline},   /* Free Pascal's name for deline */
    {"__rea_throw", vmBuiltinReaThrow},
    {"__rea_caught", vmBuiltinReaCaught},
    {"__rea_thrown", vmBuiltinReaThrown},
    {"__rea_rethrow", vmBuiltinReaRethrow},
    {"__rea_index_first", vmBuiltinReaIndexFirst},
    {"__rea_index_last", vmBuiltinReaIndexLast},
};

static const size_t num_vm_builtins = sizeof(vmBuiltinDispatchTable) / sizeof(vmBuiltinDispatchTable[0]);

static bool threadBuiltinIsAllowlisted(int id);

/* Dynamic registry for user-supplied VM built-ins. Written under
 * builtin_registry_mutex.
 *
 * CALL_BUILTIN looks a handler up by id on every call, and it used to take
 * builtin_registry_mutex twice per call (handler and name) -- a recursive
 * mutex every worker thread contended on. The by-id readers are lock-free
 * instead: the core table's names never change and its handlers are written
 * with atomic stores, and the extra table is published as an atomic
 * pointer plus count. The table is only ever replaced by a larger copy, and
 * a replaced table is never freed, because a reader may still be using it
 * (they only double, so the retired tables together are smaller than the
 * live one). The count is stored after the entry it covers is complete. */
static VmBuiltinMapping *extra_vm_builtins = NULL;
static size_t num_extra_vm_builtins = 0;
static size_t extra_vm_builtins_capacity = 0;
static _Atomic(VmBuiltinMapping *) g_extra_builtins_published = NULL;
static atomic_size_t g_extra_builtins_published_count = 0;
static pthread_mutex_t builtin_registry_mutex;
static pthread_once_t builtin_registry_once = PTHREAD_ONCE_INIT;

/* A language's view of what the shell registered (registerShellVmBuiltin).
 * In the iOS app the shell's builtins and smallclue's tools go into this one
 * table for every front end of the process, so Pascal, CLike, Rea and Aether
 * found `cat`, `basename`, `[` and `__shell_exec` as builtins, a program's
 * own `sum` collided with smallclue's `sum` tool, and `exit`, `exec` and
 * `printf` ran the shell's. On a Mac or Linux the shell is a separate
 * program and none of this is in their table. Per id:
 * SHELL_VIEW_ONLY for a name only the shell registered, SHELL_VIEW_REPLACED
 * for a builtin it replaced, whose own handler and effect g_shell_replaced
 * keeps. Ids past SHELL_VIEW_MAX_IDS are seen as registered. Nothing is set
 * outside the app, where g_shell_view_used stays false and the lookups below
 * cost one load. */
enum { SHELL_VIEW_NONE = 0, SHELL_VIEW_ONLY = 1, SHELL_VIEW_REPLACED = 2 };
#define SHELL_VIEW_MAX_IDS 4096
#define SHELL_REPLACED_MAX 32
static _Atomic bool g_shell_view_used = false;
static _Atomic unsigned char g_shell_view[SHELL_VIEW_MAX_IDS];
static struct {
    int id;
    VmBuiltinFn handler;
    EffectMask mask;
} g_shell_replaced[SHELL_REPLACED_MAX];
static _Atomic size_t g_shell_replaced_count = 0;

/* The languages see only their own builtins; the shell (and code with no
 * front end, an applet's thread) sees the table as registered. */
bool vmFrontendHidesShellBuiltins(void) {
    switch (frontendGetKind()) {
        case FRONTEND_KIND_PASCAL:
        case FRONTEND_KIND_REA:
        case FRONTEND_KIND_AETHER:
        case FRONTEND_KIND_CLIKE:
            return true;
        default:
            return false;
    }
}

bool extBuiltinCategoryHiddenFromFrontend(const char *category) {
    return category && strcasecmp(category, "shell") == 0 &&
           vmFrontendHidesShellBuiltins();
}

/* Builtins that belong to some languages only: Pascal's standard Delete,
 * Insert, Assigned, GetTickCount and Move (and the compiler's
 * __pascal_to_ordinal), Free Pascal's System, SysUtils and Strings routines
 * (some of which CLike and Rea share: Pred, Frac, HexStr, BinStr, the bit
 * routines, Assert, the Interlocked atomics, GetCurrentThreadId, ThreadSwitch,
 * CompareStr and CompareText; CLike also SysErrorMessage, as strerror), and
 * CLike's and Rea's strinsert and strdelete. Another language (and the shell) keeps those names for its
 * own functions. A thread with no front end of its own (a program's worker)
 * sees them all. */
#define LANG_BIT(kind) (1u << (unsigned)(kind))
static const struct {
    const char *name;
    unsigned kinds;
} languageOnlyBuiltins[] = {
    {"delete", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"insert", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"assigned", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"gettickcount", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"gettickcount64", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"delline", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"frac", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"seek", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"filepos", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"concat", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"lo", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"hi", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"hexstr", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"binstr", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"runerror", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"assert", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"move", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"fillbyte", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"fillword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"filldword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"fillqword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"indexbyte", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"indexchar", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"indexchar0", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"indexword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"indexdword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"indexqword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"comparebyte", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"comparechar", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"comparechar0", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"compareword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"comparedword", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"reallocmem", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"readstr", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_at_exit", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_array", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_row_pointer", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_exit_done", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_find_names", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_file_info", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_local_seconds", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pascal_to_ordinal", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"pred", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"__pas_try_enter", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_REA)},
    {"__pas_iocheck", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_sysutils_on", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_ansi_index", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_exc_errorcode", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_try_leave", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_REA)},
    {"__pas_raise_check", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_raise_unwind", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_format_field", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"eoln", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"seekeof", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"seekeoln", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"getmem", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"allocmem", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"freemem", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"settextbuf", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"fileread", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"fillchar", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"bsfbyte", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsfword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsfdword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsfqword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsrbyte", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsrword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsrdword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"bsrqword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rolbyte", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rolword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"roldword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rolqword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rorbyte", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rorword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rordword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"rorqword", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"sarshortint", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"sarsmallint", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"sarlongint", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"sarint64", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"popcnt", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"swapendian", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"__pas_element_pointer", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__pas_value_array", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__pas_to_pointer", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_pointer_value", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_interior_refs", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"getcurrentthreadid", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"waitforthreadterminate", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"closethread", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"threadswitch", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedincrement", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockeddecrement", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedexchange", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedexchangeadd", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedcompareexchange", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedincrement64", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockeddecrement64", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedexchange64", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedexchangeadd64", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"interlockedcompareexchange64", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"beginthread", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"initcriticalsection", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"entercriticalsection", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"leavecriticalsection", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"donecriticalsection", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_md5_into", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_overflow_checks", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_addr_one_past", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"comparetext", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"comparestr", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"ansicomparetext", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"ansicomparestr", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"syserrormessage", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__pas_view_pointer", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_float_to_str_f", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_shift", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"ifthen", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_fmt_settings", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_to_pchar", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__pas_pchar_to_string", LANG_BIT(FRONTEND_KIND_PASCAL) | LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"strpas", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strlen", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strcopy", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strpcopy", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strlcopy", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strplcopy", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strcat", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strcomp", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"stricomp", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strlcomp", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strlicomp", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strend", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strscan", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strpos", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strupper", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strlower", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strnew", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"stralloc", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strdispose", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"strinsert", LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"strdelete", LANG_BIT(FRONTEND_KIND_CLIKE) | LANG_BIT(FRONTEND_KIND_REA)},
    {"__pas_qarith", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_range", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_randseed", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_mt_random", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_mt_random_real", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_open_array_value", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__pas_chars_of_text", LANG_BIT(FRONTEND_KIND_PASCAL)},
    {"__scanf", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__remove", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__rename", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_alloc", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_typed", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_free", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_realloc", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_memcpy", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_memset", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_memcmp", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_element", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_permute", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_text", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_sprintf", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_fopen", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_file", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_fgets", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_fread", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_fwrite", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_number", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_real", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_math", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_clock", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_errno", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__cl_scan", LANG_BIT(FRONTEND_KIND_CLIKE)},
    {"__rea_throw", LANG_BIT(FRONTEND_KIND_REA)},
    {"__rea_caught", LANG_BIT(FRONTEND_KIND_REA)},
    {"__rea_thrown", LANG_BIT(FRONTEND_KIND_REA)},
    {"__rea_rethrow", LANG_BIT(FRONTEND_KIND_REA)},
    {"__rea_index_first", LANG_BIT(FRONTEND_KIND_REA)},
    {"__rea_index_last", LANG_BIT(FRONTEND_KIND_REA)},
};
#define LANGUAGE_ONLY_BUILTIN_COUNT (sizeof(languageOnlyBuiltins) / sizeof(languageOnlyBuiltins[0]))
static int g_language_only_ids[LANGUAGE_ONLY_BUILTIN_COUNT];
static pthread_once_t g_language_only_once = PTHREAD_ONCE_INIT;
// For each dispatch-table id, 1 + its languageOnlyBuiltins index, or 0:
// vmBuiltinHiddenFromFrontend's answer in one load instead of a scan of that
// list on every builtin call. Built once with g_language_only_ids.
static unsigned char g_language_only_slot[sizeof(vmBuiltinDispatchTable) / sizeof(vmBuiltinDispatchTable[0])];
_Static_assert(LANGUAGE_ONLY_BUILTIN_COUNT < 255, "g_language_only_slot holds an index in a byte");

/* They are static dispatch-table entries, whose id is their index there. */
static void initLanguageOnlyIds(void) {
    size_t table_count = sizeof(vmBuiltinDispatchTable) / sizeof(vmBuiltinDispatchTable[0]);
    for (size_t k = 0; k < LANGUAGE_ONLY_BUILTIN_COUNT; ++k) {
        g_language_only_ids[k] = -1;
        for (size_t i = 0; i < table_count; ++i) {
            if (strcasecmp(vmBuiltinDispatchTable[i].name, languageOnlyBuiltins[k].name) == 0) {
                g_language_only_ids[k] = (int)i;
                if (!g_language_only_slot[i]) {
                    g_language_only_slot[i] = (unsigned char)(k + 1);
                }
                break;
            }
        }
    }
}

bool vmBuiltinHiddenFromFrontend(int id) {
    if (id < 0) return false;
    FrontendKind kind = frontendGetKind();
    switch (kind) {
        case FRONTEND_KIND_PASCAL:
        case FRONTEND_KIND_REA:
        case FRONTEND_KIND_AETHER:
        case FRONTEND_KIND_CLIKE:
        case FRONTEND_KIND_SHELL:
            break;
        default:
            return false;
    }
    pthread_once(&g_language_only_once, initLanguageOnlyIds);
    if (!gPscalOptDisabled) {
        // Only dispatch-table ids can be language-only (see initLanguageOnlyIds).
        if ((size_t)id >= sizeof(g_language_only_slot)) {
            return false;
        }
        unsigned char slot = g_language_only_slot[id];
        return slot && (languageOnlyBuiltins[slot - 1].kinds & LANG_BIT(kind)) == 0;
    }
    for (size_t k = 0; k < LANGUAGE_ONLY_BUILTIN_COUNT; ++k) {
        if (g_language_only_ids[k] == id) {
            return (languageOnlyBuiltins[k].kinds & LANG_BIT(kind)) == 0;
        }
    }
    return false;
}

/* A language-only name with no dispatch-table entry (Pascal's BeginThread and
 * critical-section routines, which its compiler lowers to opcodes) has no id
 * to hide, so it is hidden by name. */
static bool languageOnlyNameHiddenImpl(const char *name, bool without_id_only) {
    if (!name) return false;
    FrontendKind kind = frontendGetKind();
    switch (kind) {
        case FRONTEND_KIND_PASCAL:
        case FRONTEND_KIND_REA:
        case FRONTEND_KIND_AETHER:
        case FRONTEND_KIND_CLIKE:
        case FRONTEND_KIND_SHELL:
            break;
        default:
            return false;
    }
    pthread_once(&g_language_only_once, initLanguageOnlyIds);
    for (size_t k = 0; k < LANGUAGE_ONLY_BUILTIN_COUNT; ++k) {
        if ((!without_id_only || g_language_only_ids[k] < 0) &&
            strcasecmp(languageOnlyBuiltins[k].name, name) == 0) {
            return (languageOnlyBuiltins[k].kinds & LANG_BIT(kind)) == 0;
        }
    }
    return false;
}

static bool languageOnlyNameHiddenFromFrontend(const char *name) {
    return languageOnlyNameHiddenImpl(name, true);
}

static unsigned char shellViewOfId(int id) {
    if (!atomic_load_explicit(&g_shell_view_used, memory_order_acquire) ||
        id < 0 || id >= SHELL_VIEW_MAX_IDS || !vmFrontendHidesShellBuiltins()) {
        return SHELL_VIEW_NONE;
    }
    return atomic_load_explicit(&g_shell_view[id], memory_order_acquire);
}

static size_t shellReplacedIndex(int id) {
    size_t count = atomic_load_explicit(&g_shell_replaced_count, memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (g_shell_replaced[i].id == id) {
            return i;
        }
    }
    return SIZE_MAX;
}

/* VM 2.0 Phase 6 (Docs/pscal_vm2_plan.md §6.3): per-id effect-mask overrides.
 * Sparse, indexed by builtin id (core ids included, since registerVmBuiltin
 * can replace a core dispatch-table placeholder, e.g. SDL graphics). Grown
 * lazily; g_effect_override_set[id] tells whether g_effect_overrides[id] is
 * meaningful, since FX_PURE (0) is itself a valid mask. Ids without an
 * override fall back to name-based classification (core builtins) or FX_IO
 * (extra builtins registered without ever calling the new registerVmBuiltin
 * mask parameter -- shouldn't happen, but conservative if it does). */
static EffectMask *g_effect_overrides = NULL;
static bool *g_effect_override_set = NULL;
static size_t g_effect_overrides_cap = 0;

static bool ensureEffectOverrideCapacityUnlocked(size_t id) {
    if (id < g_effect_overrides_cap) {
        return true;
    }
    size_t new_cap = g_effect_overrides_cap ? g_effect_overrides_cap * 2 : 64;
    while (new_cap <= id) {
        new_cap *= 2;
    }
    EffectMask *new_masks = realloc(g_effect_overrides, sizeof(EffectMask) * new_cap);
    if (!new_masks) return false;
    g_effect_overrides = new_masks;
    bool *new_set = realloc(g_effect_override_set, sizeof(bool) * new_cap);
    if (!new_set) return false;
    g_effect_override_set = new_set;
    for (size_t i = g_effect_overrides_cap; i < new_cap; ++i) {
        g_effect_overrides[i] = FX_PURE;
        g_effect_override_set[i] = false;
    }
    g_effect_overrides_cap = new_cap;
    return true;
}

static void setEffectOverrideUnlocked(size_t id, EffectMask mask) {
    if (!ensureEffectOverrideCapacityUnlocked(id)) return;
    g_effect_overrides[id] = mask;
    g_effect_override_set[id] = true;
}

/* Lazily-computed per-core-builtin masks, classified by name (see
 * pscalBuiltinNameEffectMask below). Populated once so getVmBuiltinEffectMaskById
 * is O(1) even under an active --deny policy. */
static EffectMask *g_core_builtin_masks = NULL;

typedef struct {
    Symbol symbol;
    size_t id;
} BuiltinRegistryEntry;

static HashTable *builtinRegistryHash = NULL;

static VmBuiltinMapping *builtinMappingFromId(size_t id) {
    if (id < num_vm_builtins) {
        return &vmBuiltinDispatchTable[id];
    }
    size_t extra_index = id - num_vm_builtins;
    if (extra_index < num_extra_vm_builtins) {
        return &extra_vm_builtins[extra_index];
    }
    return NULL;
}

static bool canonicalizeBuiltinName(const char *name, char *out, size_t out_size) {
    if (!name || !out || out_size == 0) {
        return false;
    }

    size_t i = 0;
    for (; i + 1 < out_size && name[i]; ++i) {
        out[i] = (char)tolower((unsigned char)name[i]);
    }
    out[i] = '\0';
    return i > 0;
}

static BuiltinRegistryEntry *lookupBuiltinEntryUnlocked(const char *canonical_name) {
    if (!canonical_name || !builtinRegistryHash) {
        return NULL;
    }
    Symbol *sym = hashTableLookup(builtinRegistryHash, canonical_name);
    if (!sym) {
        return NULL;
    }
    return (BuiltinRegistryEntry *)sym;
}

static void builtinRegistryInsertUnlocked(const char *canonical_name, size_t id) {
    if (!builtinRegistryHash || !canonical_name || !*canonical_name) {
        return;
    }

    BuiltinRegistryEntry *existing = lookupBuiltinEntryUnlocked(canonical_name);
    if (existing) {
        existing->id = id;
        if (existing->symbol.name && strcmp(existing->symbol.name, canonical_name) != 0) {
            char *dup = strdup(canonical_name);
            if (dup) {
                free(existing->symbol.name);
                existing->symbol.name = dup;
            }
        }
        return;
    }

    BuiltinRegistryEntry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        return;
    }
    entry->symbol.name = strdup(canonical_name);
    if (!entry->symbol.name) {
        free(entry);
        return;
    }
    entry->symbol.is_alias = true;
    entry->id = id;
    hashTableInsert(builtinRegistryHash, &entry->symbol);
}

static VmBuiltinMapping *builtinRegistryLookupMappingUnlocked(const char *canonical_name, size_t *out_id) {
    if (out_id) {
        *out_id = SIZE_MAX;
    }
    if (!canonical_name || !*canonical_name) {
        return NULL;
    }

    if (builtinRegistryHash) {
        BuiltinRegistryEntry *entry = lookupBuiltinEntryUnlocked(canonical_name);
        if (!entry) {
            return NULL;
        }
        if (out_id) {
            *out_id = entry->id;
        }
        return builtinMappingFromId(entry->id);
    }

    for (size_t i = 0; i < num_vm_builtins; ++i) {
        if (strcasecmp(canonical_name, vmBuiltinDispatchTable[i].name) == 0) {
            if (out_id) {
                *out_id = i;
            }
            return &vmBuiltinDispatchTable[i];
        }
    }
    for (size_t i = 0; i < num_extra_vm_builtins; ++i) {
        if (strcasecmp(canonical_name, extra_vm_builtins[i].name) == 0) {
            if (out_id) {
                *out_id = num_vm_builtins + i;
            }
            return &extra_vm_builtins[i];
        }
    }
    return NULL;
}

/* Builtin ids ARE the dispatch-table indices, and CALL_BUILTIN_PROC bakes
 * them into compiled bytecode, so the table layout is an ABI: never insert,
 * remove, or reorder entries mid-table. Append new builtins at the end and
 * keep {"name", NULL} placeholders for retired ones. These sentinels pin a
 * spread of well-known ids and fail fast at startup when the invariant is
 * broken (a mid-table insertion shifts everything after it and makes stale
 * bytecode dispatch to the WRONG builtin). Extend the list when appending. */
static const struct { size_t id; const char *name; } kBuiltinIdSentinels[] = {
    {0,   "abs"},
    {175, "power"},
    {181, "write"},
    {182, "fprintf"},
    {276, "odd"},
    {277, "pow"},
    {278, "taskspawn"},
    {281, "taskcancel"},
    {293, "move"},
    {301, "__pas_raise_unwind"},
    {302, "frac"},
};

static void verifyBuiltinIdSentinels(void) {
    bool ok = true;
    for (size_t i = 0; i < sizeof(kBuiltinIdSentinels) / sizeof(kBuiltinIdSentinels[0]); ++i) {
        size_t id = kBuiltinIdSentinels[i].id;
        const char *want = kBuiltinIdSentinels[i].name;
        const char *have = (id < num_vm_builtins) ? vmBuiltinDispatchTable[id].name : NULL;
        if (!have || strcasecmp(have, want) != 0) {
            fprintf(stderr,
                    "FATAL: builtin id %zu is '%s' but must be '%s'. Builtin ids are baked "
                    "into compiled bytecode; vmBuiltinDispatchTable is append-only (use a "
                    "{\"name\", NULL} placeholder to retire an entry, never remove/reorder).\n",
                    id, have ? have : "<out of range>", want);
            ok = false;
        }
    }
    if (!ok) {
        EXIT_FAILURE_HANDLER();
    }
}

static void initBuiltinRegistryMutex(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&builtin_registry_mutex, &attr);
    pthread_mutexattr_destroy(&attr);

    verifyBuiltinIdSentinels();

    builtinRegistryHash = createHashTable();
    if (!builtinRegistryHash) {
        return;
    }

    for (size_t i = 0; i < num_vm_builtins; ++i) {
        char canonical[MAX_SYMBOL_LENGTH];
        if (canonicalizeBuiltinName(vmBuiltinDispatchTable[i].name, canonical, sizeof(canonical))) {
            builtinRegistryInsertUnlocked(canonical, i);
        }
    }
}

/* Single source of truth for builtin effectfulness/effect-class, shared by
 * the Aether FX-001 gate, the builtin-introspection metadata (builtins_json /
 * builtin_info), and the VM 2.0 Phase 6 --deny sandbox + record/replay
 * machinery (Docs/pscal_vm2_plan.md §6.3). Anything that touches the outside
 * world, is nondeterministic, or observes concurrent state gets a nonzero
 * mask; pure builtins (math, string, conversion, in-memory streams, TOON
 * reads, type predicates) are deliberately absent (FX_PURE), and each of those
 * is listed with its reason in the umbrella's
 * Tests/vm_fx_policy/builtins_without_effects.txt: a new dispatch-table name
 * must go in there or in here, or the suite fails. Includes both
 * raw VM names and the Aether-spelling aliases (ai_chat, sleep, task_*) so a
 * single check serves every front end. This is the seed classification for
 * core dispatch-table builtins (see getVmBuiltinEffectMaskById); ext_builtins
 * categories additionally pass an explicit mask to registerVmBuiltin(). */
typedef struct {
    const char *name;
    EffectMask mask;
} EffectClassification;

/* Deliberately absent (FX_PURE), from the Free Pascal parity work: GetMem,
 * AllocMem, FreeMem, StrNew, StrAlloc, StrDispose and FillChar work on the
 * VM's own heap as New and Dispose do; the bit routines, HexStr, BinStr, Lo,
 * Hi, Frac, Concat, Pred, the PChar Str* routines, CompareStr/CompareText and
 * SysErrorMessage (a fixed table from number to text) are computations. */
static const EffectClassification kEffectClassifiedNames[] = {
    /* output / stdio */
    {"print", FX_IO}, {"printf", FX_IO}, {"println", FX_IO}, {"fprintf", FX_IO},
    {"write", FX_IO}, {"writeln", FX_IO}, {"read", FX_IO}, {"readln", FX_IO}, {"__scanf", FX_IO},
    {"flush", FX_IO},
    /* process control */
    {"exit", FX_PROC}, {"halt", FX_PROC}, {"store", FX_PROC}, {"swap", FX_PROC},
    {"fetch", FX_PROC},
    /* Pascal's RunError ends the program as Halt does; Assert ends it when its
     * condition is false. */
    {"runerror", FX_PROC}, {"assert", FX_PROC},
    /* timing (raw + Aether alias) */
    {"delay", FX_CLOCK}, {"sleep", FX_CLOCK}, {"gettickcount", FX_CLOCK}, {"gettickcount64", FX_CLOCK},
    {"monotonic_ms", FX_CLOCK},
    /* AI (raw + Aether alias) -- goes over the network */
    {"openaichatcompletions", FX_NET}, {"ai_chat", FX_NET},
    /* tasks / threads (Aether aliases + raw) */
    {"task_spawn", FX_PROC}, {"task_queue", FX_PROC}, {"task_wait", FX_PROC},
    {"task_lookup", FX_PROC}, {"task_status", FX_PROC}, {"task_result", FX_PROC},
    {"task_stats", FX_PROC}, {"task_cancel", FX_PROC}, {"task_pause", FX_PROC},
    {"task_resume", FX_PROC}, {"task_set_name", FX_PROC},
    {"thread_spawn_named", FX_PROC}, {"thread_pool_submit", FX_PROC},
    {"thread_set_name", FX_PROC}, {"thread_cancel", FX_PROC},
    {"thread_pause", FX_PROC}, {"thread_resume", FX_PROC},
    {"thread_get_result", FX_PROC}, {"thread_get_status", FX_PROC},
    {"thread_lookup", FX_PROC}, {"thread_stats", FX_PROC},
    {"threadspawnbuiltin", FX_PROC}, {"waitforthread", FX_PROC},
    {"waitforthreadterminate", FX_PROC},
    /* Free Pascal's thread routines and atomics: they act on or observe other
     * threads (an Interlocked step reads a value another thread may change). */
    {"getcurrentthreadid", FX_PROC}, {"closethread", FX_PROC}, {"threadswitch", FX_PROC},
    {"interlockedincrement", FX_PROC}, {"interlockeddecrement", FX_PROC},
    {"interlockedexchange", FX_PROC}, {"interlockedexchangeadd", FX_PROC},
    {"interlockedcompareexchange", FX_PROC},
    {"interlockedincrement64", FX_PROC}, {"interlockeddecrement64", FX_PROC},
    {"interlockedexchange64", FX_PROC}, {"interlockedexchangeadd64", FX_PROC},
    {"interlockedcompareexchange64", FX_PROC},
    /* the raw spellings of the thread_* rows above; only the aliases were
     * classified, so threadpoolsubmit passed --deny proc as FX_PURE */
    {"threadpoolsubmit", FX_PROC}, {"threadgetresult", FX_PROC},
    {"threadgetstatus", FX_PROC}, {"threadcancel", FX_PROC},
    {"threadlookup", FX_PROC}, {"threadpause", FX_PROC},
    {"threadresume", FX_PROC}, {"threadsetname", FX_PROC},
    {"threadstats", FX_PROC}, {"threadstatsjson", FX_PROC},
    /* VM 2.0 Phase 5a checkpoint 5a-i: the new TYPE_TASK builtins -- distinct
     * from the task_* Aether-alias names above, which are Aether's existing
     * frontend sugar over ThreadSpawnBuiltin/ThreadPoolSubmit, not this. */
    {"taskspawn", FX_PROC}, {"taskawait", FX_PROC}, {"taskdone", FX_PROC},
    {"taskcancel", FX_PROC},
    /* filesystem + file-handle I/O */
    {"fileexists", FX_IO}, {"getcurrentdir", FX_IO}, {"mkdir", FX_IO},
    {"rmdir", FX_IO}, {"chdir", FX_IO}, {"rename", FX_IO}, {"erase", FX_IO}, {"__rename", FX_IO}, {"__remove", FX_IO}, {"findfirst", FX_IO},
    {"findnext", FX_IO}, {"getfattr", FX_IO}, {"fopen", FX_IO}, {"fclose", FX_IO},
    {"fflush", FX_IO}, {"__cl_fopen", FX_IO}, {"__cl_file", FX_IO}, {"__cl_fgets", FX_IO}, {"__cl_fread", FX_IO},
    {"__cl_fwrite", FX_IO}, {"__cl_scan", FX_IO}, {"__cl_clock", FX_CLOCK}, {"filesize", FX_IO}, {"blockread", FX_IO},
    {"blockwrite", FX_IO}, {"ioresult", FX_IO}, {"eof", FX_IO}, {"eoln", FX_IO},
    {"seekeof", FX_IO}, {"seekeoln", FX_IO}, {"fileread", FX_IO}, {"__pas_md5_into", FX_IO},
    {"seek", FX_IO}, {"filepos", FX_IO}, {"settextbuf", FX_IO},
    {"assignfile", FX_IO}, {"closefile", FX_IO}, {"mstreamloadfromfile", FX_IO},
    /* Missing, these five were FX_PURE: under --deny io, `rewrite` emptied the
     * file and only the write that followed was refused. */
    {"assign", FX_IO}, {"reset", FX_IO}, {"rewrite", FX_IO}, {"append", FX_IO},
    {"close", FX_IO},
    {"mstreamsavetofile", FX_IO}, {"toon_parse_file", FX_IO},
    {"yyjsonreadfile", FX_IO}, /* canonical lowering of toon_parse_file */
    /* environment / process / CLI */
    {"getenv", FX_IO}, {"getenvint", FX_IO}, {"paramstr", FX_IO},
    {"paramcount", FX_IO}, {"getpid", FX_PROC}, {"systeminfo", FX_SYS}, {"exec", FX_PROC}, {"beep", FX_IO},
    {"dosexec", FX_PROC}, {"dosgetenv", FX_IO}, {"dosfindfirst", FX_IO},
    {"__pas_find_names", FX_IO}, {"__pas_file_info", FX_IO}, {"__pas_local_seconds", FX_CLOCK},
    {"dosfindnext", FX_IO}, {"dosgetdate", FX_CLOCK}, {"dosgettime", FX_CLOCK},
    {"dosgetfattr", FX_IO}, {"dosmkdir", FX_IO}, {"dosrmdir", FX_IO},
    /* nondeterminism */
    {"random", FX_RANDOM}, {"randomize", FX_RANDOM},
    /* The same three things in a Pascal program that names RandSeed. */
    {"__pas_randseed", FX_RANDOM}, {"__pas_mt_random", FX_RANDOM},
    {"__pas_mt_random_real", FX_RANDOM},
    /* external clock */
    {"gettime", FX_CLOCK}, {"getdate", FX_CLOCK}, {"realtimeclock", FX_CLOCK},
    /* console input */
    {"readkey", FX_IO}, {"keypressed", FX_IO},
    {"pollkeyany", FX_IO}, /* reads the keyboard too; it was left pure, so --deny io let it through */
    /* The window, its keys and mouse, pictures and fonts from files, and sound.
     * The names are in every build; ext_builtins/graphics fills them in. */
    {"cleardevice", FX_IO}, {"closegraph", FX_IO}, {"closegraph3d", FX_IO},
    {"createtargettexture", FX_IO}, {"createtexture", FX_IO}, {"destroytexture", FX_IO},
    {"drawcircle", FX_IO}, {"drawline", FX_IO}, {"drawpolygon", FX_IO}, {"drawrect", FX_IO},
    {"fillcircle", FX_IO}, {"fillrect", FX_IO}, {"freesound", FX_IO}, {"getmaxx", FX_IO},
    {"getmaxy", FX_IO}, {"getmousestate", FX_IO}, {"getpixelcolor", FX_IO},
    {"getscreensize", FX_IO}, {"gettextsize", FX_IO}, {"getticks", FX_CLOCK},
    {"graphloop", FX_IO}, {"initgraph", FX_IO}, {"initgraph3d", FX_IO},
    {"initsoundsystem", FX_IO}, {"inittextsystem", FX_IO}, {"iskeydown", FX_IO},
    {"issoundplaying", FX_IO}, {"loadimagetotexture", FX_IO}, {"loadsound", FX_IO},
    {"outtextxy", FX_IO}, {"playsound", FX_IO}, {"pollkey", FX_IO}, {"putpixel", FX_IO},
    {"quitsoundsystem", FX_IO}, {"quittextsystem", FX_IO}, {"rendercopy", FX_IO},
    {"rendercopyex", FX_IO}, {"rendercopyrect", FX_IO}, {"rendertexttotexture", FX_IO},
    {"setalphablend", FX_IO}, {"setcolor", FX_IO}, {"setrendertarget", FX_IO},
    {"setrgbcolor", FX_IO}, {"stopallsounds", FX_IO}, {"updatescreen", FX_IO},
    {"updatetexture", FX_IO}, {"waitkeyevent", FX_IO},
    {"glbegin", FX_IO}, {"glclear", FX_IO}, {"glclearcolor", FX_IO}, {"glcleardepth", FX_IO},
    {"glcolor3f", FX_IO}, {"glcullface", FX_IO}, {"gldepthfunc", FX_IO},
    {"gldepthmask", FX_IO}, {"gldepthtest", FX_IO}, {"glend", FX_IO}, {"glfrustum", FX_IO},
    {"gllinewidth", FX_IO}, {"glloadidentity", FX_IO}, {"glmatrixmode", FX_IO},
    {"glperspective", FX_IO}, {"glpopmatrix", FX_IO}, {"glpushmatrix", FX_IO},
    {"glrotatef", FX_IO}, {"glscalef", FX_IO}, {"glsetswapinterval", FX_IO},
    {"glswapwindow", FX_IO}, {"gltranslatef", FX_IO}, {"glvertex3f", FX_IO},
    {"glviewport", FX_IO},
    /* network */
    {"dnslookup", FX_NET}, {"apisend", FX_NET}, {"apireceive", FX_NET},
    {"httpsession", FX_NET}, {"httpclose", FX_NET}, {"httperrorcode", FX_NET},
    {"httpgetlastheaders", FX_NET}, {"httpgetheader", FX_NET},
    {"httpsetheader", FX_NET}, {"httpclearheaders", FX_NET},
    {"httpsetoption", FX_NET}, {"httprequest", FX_NET},
    {"httprequesttofile", FX_NET}, {"httprequestasync", FX_NET},
    {"httprequestasynctofile", FX_NET}, {"httpisdone", FX_NET},
    {"httptryawait", FX_NET}, {"httpcancel", FX_NET},
    {"httpgetasyncprogress", FX_NET}, {"httpgetasynctotal", FX_NET},
    {"httpawait", FX_NET}, {"httplasterror", FX_NET},
    /* raw sockets: core dispatch-table builtins, so this row is their only
     * classification. Missing, they were FX_PURE: callable from Aether
     * @pure and outside fx, and not stopped by --deny net. */
    {"socketcreate", FX_NET}, {"socketbind", FX_NET},
    {"socketbindaddr", FX_NET}, {"socketlisten", FX_NET},
    {"socketaccept", FX_NET}, {"socketconnect", FX_NET},
    {"socketsend", FX_NET}, {"socketreceive", FX_NET},
    {"socketpoll", FX_NET}, {"socketclose", FX_NET},
    {"socketsetblocking", FX_NET}, {"socketpeeraddr", FX_NET},
    {"socketlasterror", FX_NET},
    /* database (sqlite) */
    {"sqliteopen", FX_IO}, {"sqliteclose", FX_IO}, {"sqliteexec", FX_IO},
    {"sqliteprepare", FX_IO}, {"sqlitefinalize", FX_IO}, {"sqlitestep", FX_IO},
    {"sqlitereset", FX_IO}, {"sqlitecolumncount", FX_IO},
    {"sqlitecolumntype", FX_IO}, {"sqlitecolumnname", FX_IO},
    {"sqlitecolumnint", FX_IO}, {"sqlitecolumndouble", FX_IO},
    {"sqlitecolumntext", FX_IO}, {"sqlitebindtext", FX_IO},
    {"sqlitebindint", FX_IO}, {"sqlitebinddouble", FX_IO},
    {"sqlitebindnull", FX_IO}, {"sqliteclearbindings", FX_IO},
    {"sqliteerrmsg", FX_IO}, {"sqlitelastinsertrowid", FX_IO},
    {"sqlitechanges", FX_IO},
};

EffectMask pscalBuiltinNameEffectMask(const char *name) {
    if (!name) return FX_PURE;
    for (size_t i = 0; i < sizeof(kEffectClassifiedNames) / sizeof(kEffectClassifiedNames[0]); ++i) {
        if (strcasecmp(kEffectClassifiedNames[i].name, name) == 0) {
            return kEffectClassifiedNames[i].mask;
        }
    }
    return FX_PURE;
}

bool pscalBuiltinNameIsEffectful(const char *name) {
    return pscalBuiltinNameEffectMask(name) != FX_PURE;
}

EffectMask pscalBuiltinNameEffectMaskLive(const char *name) {
    /* A language-only routine this front end cannot see (Pascal's Assert in
     * Aether) is no builtin here, so it has no effect to report. */
    if (languageOnlyNameHiddenImpl(name, false)) {
        return FX_PURE;
    }
    int id = getVmBuiltinID(name);
    if (id >= 0) {
        return getVmBuiltinEffectMaskById(id);
    }
    return pscalBuiltinNameEffectMask(name);
}

static EffectMask effectMaskByIdAsRegistered(int id) {
    if (id < 0) return FX_PURE;
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);
    EffectMask result = FX_PURE;
    size_t uid = (size_t)id;
    if (uid < g_effect_overrides_cap && g_effect_override_set[uid]) {
        result = g_effect_overrides[uid];
    } else if (uid < num_vm_builtins) {
        if (!g_core_builtin_masks) {
            g_core_builtin_masks = calloc(num_vm_builtins, sizeof(EffectMask));
            if (g_core_builtin_masks) {
                for (size_t i = 0; i < num_vm_builtins; ++i) {
                    g_core_builtin_masks[i] = pscalBuiltinNameEffectMask(vmBuiltinDispatchTable[i].name);
                }
            }
        }
        result = g_core_builtin_masks ? g_core_builtin_masks[uid] : pscalBuiltinNameEffectMask(vmBuiltinDispatchTable[uid].name);
    } else {
        /* Extra builtin id with no recorded mask: registerVmBuiltin always
         * records one now, so this is defensive only. Conservative default
         * per Docs/pscal_vm2_plan.md §6.3. */
        result = FX_IO;
    }
    pthread_mutex_unlock(&builtin_registry_mutex);
    return result;
}

EffectMask getVmBuiltinEffectMaskById(int id) {
    if (shellViewOfId(id) == SHELL_VIEW_REPLACED) {
        size_t index = shellReplacedIndex(id);
        if (index != SIZE_MAX) {
            return g_shell_replaced[index].mask;
        }
    }
    return effectMaskByIdAsRegistered(id);
}

static void registerVmBuiltinFrom(const char *name, VmBuiltinFn handler,
        BuiltinRoutineType type, const char *display_name, EffectMask effect_mask,
        bool from_shell) {
    if (!name || !handler) return;
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);

    if (type == BUILTIN_TYPE_FUNCTION || type == BUILTIN_TYPE_PROCEDURE) {
        const char *reg_name = display_name ? display_name : name;
        ASTNodeType declType = (type == BUILTIN_TYPE_FUNCTION)
                                   ? AST_FUNCTION_DECL
                                   : AST_PROCEDURE_DECL;
        registerBuiltinFunction(reg_name, declType, NULL);
    }

    char canonical[MAX_SYMBOL_LENGTH];
    if (!canonicalizeBuiltinName(name, canonical, sizeof(canonical))) {
        return;
    }

    pthread_mutex_lock(&builtin_registry_mutex);
    size_t existing_id = SIZE_MAX;
    VmBuiltinMapping *mapping = builtinRegistryLookupMappingUnlocked(canonical, &existing_id);
    if (mapping) {
        __atomic_store_n(&mapping->handler, handler, __ATOMIC_RELEASE);
        if (existing_id != SIZE_MAX) {
            setEffectOverrideUnlocked(existing_id, effect_mask);
            if (!from_shell && existing_id < SHELL_VIEW_MAX_IDS) {
                /* A front end's own registration: its name, whatever the
                 * shell made of it. */
                atomic_store_explicit(&g_shell_view[existing_id], SHELL_VIEW_NONE, memory_order_release);
            }
        }
        pthread_mutex_unlock(&builtin_registry_mutex);
        return;
    }

    if (num_extra_vm_builtins == extra_vm_builtins_capacity) {
        // Grow by copying into a new table, never realloc in place: see the
        // comment on extra_vm_builtins for why the old one stays allocated.
        size_t new_capacity = extra_vm_builtins_capacity ? extra_vm_builtins_capacity * 2 : 32;
        VmBuiltinMapping *new_table = malloc(sizeof(VmBuiltinMapping) * new_capacity);
        if (!new_table) {
            pthread_mutex_unlock(&builtin_registry_mutex);
            return;
        }
        if (num_extra_vm_builtins > 0) {
            memcpy(new_table, extra_vm_builtins, sizeof(VmBuiltinMapping) * num_extra_vm_builtins);
        }
        extra_vm_builtins = new_table;
        extra_vm_builtins_capacity = new_capacity;
        atomic_store_explicit(&g_extra_builtins_published, new_table, memory_order_release);
    }
    extra_vm_builtins[num_extra_vm_builtins].name = strdup(canonical);
    extra_vm_builtins[num_extra_vm_builtins].handler = handler;
    size_t new_index = num_extra_vm_builtins;
    num_extra_vm_builtins++;
    atomic_store_explicit(&g_extra_builtins_published_count, num_extra_vm_builtins, memory_order_release);
    size_t new_id = num_vm_builtins + new_index;
    builtinRegistryInsertUnlocked(canonical, new_id);
    setEffectOverrideUnlocked(new_id, effect_mask);
    pthread_mutex_unlock(&builtin_registry_mutex);
}

void registerVmBuiltin(const char *name, VmBuiltinFn handler,
        BuiltinRoutineType type, const char *display_name, EffectMask effect_mask) {
    registerVmBuiltinFrom(name, handler, type, display_name, effect_mask, false);
}

// This function now comes AFTER the table and comparison function it uses.
VmBuiltinFn getVmBuiltinHandler(const char *name) {
    if (!name) return NULL;
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    char canonical[MAX_SYMBOL_LENGTH];
    if (!canonicalizeBuiltinName(name, canonical, sizeof(canonical))) {
        return NULL;
    }

    pthread_mutex_lock(&builtin_registry_mutex);
    VmBuiltinFn handler = NULL;
    VmBuiltinMapping *mapping = builtinRegistryLookupMappingUnlocked(canonical, NULL);
    if (mapping) {
        handler = mapping->handler;
    }
    pthread_mutex_unlock(&builtin_registry_mutex);
    return handler;
}

/* The extra-table entry for `extra_index`, or NULL; lock-free (see the
 * comment on extra_vm_builtins). */
static const VmBuiltinMapping *publishedExtraBuiltin(size_t extra_index) {
    size_t count = atomic_load_explicit(&g_extra_builtins_published_count, memory_order_acquire);
    if (extra_index >= count) {
        return NULL;
    }
    VmBuiltinMapping *table = atomic_load_explicit(&g_extra_builtins_published, memory_order_acquire);
    return table ? &table[extra_index] : NULL;
}

static VmBuiltinFn handlerByIdAsRegistered(int id) {
    if (id < 0) return NULL;
    if ((size_t)id < num_vm_builtins) {
        return __atomic_load_n(&vmBuiltinDispatchTable[id].handler, __ATOMIC_ACQUIRE);
    }
    const VmBuiltinMapping *extra = publishedExtraBuiltin((size_t)id - num_vm_builtins);
    return extra ? __atomic_load_n(&extra->handler, __ATOMIC_ACQUIRE) : NULL;
}

VmBuiltinFn getVmBuiltinHandlerById(int id) {
    if (id < 0) return NULL;
    unsigned char view = shellViewOfId(id);
    if (view == SHELL_VIEW_ONLY || vmBuiltinHiddenFromFrontend(id)) {
        return NULL;
    }
    if (view == SHELL_VIEW_REPLACED) {
        size_t index = shellReplacedIndex(id);
        if (index != SIZE_MAX) {
            return g_shell_replaced[index].handler;
        }
    }
    return handlerByIdAsRegistered(id);
}

const char* getVmBuiltinNameById(int id) {
    if (id < 0) return NULL;
    if ((size_t)id < num_vm_builtins) {
        return vmBuiltinDispatchTable[id].name;
    }
    const VmBuiltinMapping *extra = publishedExtraBuiltin((size_t)id - num_vm_builtins);
    return extra ? extra->name : NULL;
}

size_t getVmBuiltinCount(void) {
    return num_vm_builtins + atomic_load_explicit(&g_extra_builtins_published_count, memory_order_acquire);
}

BuiltinRoutineType getVmBuiltinTypeById(int id) {
    if (id < 0) {
        return BUILTIN_TYPE_NONE;
    }
    const char *name = getVmBuiltinNameById(id);
    if (!name) {
        return BUILTIN_TYPE_NONE;
    }
    return getBuiltinType(name);
}

bool getVmBuiltinMapping(const char *name, VmBuiltinMapping *out_mapping, int *out_id) {
    if (out_id) {
        *out_id = -1;
    }
    if (!name) {
        return false;
    }
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    char canonical[MAX_SYMBOL_LENGTH];
    if (!canonicalizeBuiltinName(name, canonical, sizeof(canonical))) {
        return false;
    }

    pthread_mutex_lock(&builtin_registry_mutex);
    size_t id = SIZE_MAX;
    VmBuiltinMapping *mapping = builtinRegistryLookupMappingUnlocked(canonical, &id);
    bool found = mapping != NULL;
    if (found) {
        if (out_mapping) {
            *out_mapping = *mapping;
        }
        if (out_id && id <= (size_t)INT_MAX) {
            *out_id = (int)id;
        }
    }
    pthread_mutex_unlock(&builtin_registry_mutex);
    return found;
}

bool getVmBuiltinMappingCanonical(const char *canonical_name, VmBuiltinMapping *out_mapping, int *out_id) {
    if (out_id) {
        *out_id = -1;
    }
    if (!canonical_name || !*canonical_name) {
        return false;
    }

    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);
    size_t id = SIZE_MAX;
    VmBuiltinMapping *mapping = builtinRegistryLookupMappingUnlocked(canonical_name, &id);
    bool found = mapping != NULL;
    if (found) {
        if (out_mapping) {
            *out_mapping = *mapping;
        }
        if (out_id && id <= (size_t)INT_MAX) {
            *out_id = (int)id;
        }
    }
    pthread_mutex_unlock(&builtin_registry_mutex);
    return found;
}

#define MAX_BUILTIN_NAME_ALIASES 4
static struct {
    int frontendKind;
    BuiltinNameAliasFn resolver;
} gBuiltinNameAliases[MAX_BUILTIN_NAME_ALIASES];
// Every Aether run registers, and on iOS runs share the process: written under
// builtin_registry_mutex, and a reader sees only entries already filled in.
static _Atomic size_t gBuiltinNameAliasCount = 0;

void registerBuiltinNameAlias(int frontendKind, BuiltinNameAliasFn resolver) {
    if (!resolver) {
        return;
    }
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);
    size_t count = atomic_load_explicit(&gBuiltinNameAliasCount, memory_order_relaxed);
    for (size_t i = 0; i < count; ++i) {
        if (gBuiltinNameAliases[i].frontendKind == frontendKind &&
            gBuiltinNameAliases[i].resolver == resolver) {
            pthread_mutex_unlock(&builtin_registry_mutex);
            return;
        }
    }
    if (count < MAX_BUILTIN_NAME_ALIASES) {
        gBuiltinNameAliases[count].frontendKind = frontendKind;
        gBuiltinNameAliases[count].resolver = resolver;
        atomic_store_explicit(&gBuiltinNameAliasCount, count + 1, memory_order_release);
    }
    pthread_mutex_unlock(&builtin_registry_mutex);
}

const char* resolveBuiltinNameAlias(const char* name) {
    if (!name) {
        return NULL;
    }
    int kind = (int)frontendGetKind();
    size_t count = atomic_load_explicit(&gBuiltinNameAliasCount, memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (gBuiltinNameAliases[i].frontendKind != kind) {
            continue;
        }
        const char* engine = gBuiltinNameAliases[i].resolver(name);
        if (engine && *engine) {
            return engine;
        }
    }
    return NULL;
}

#define MAX_BUILTIN_NAME_REJECTERS 4
static struct {
    int frontendKind;
    BuiltinNameRejectedFn rejected;
} gBuiltinNameRejecters[MAX_BUILTIN_NAME_REJECTERS];
static _Atomic size_t gBuiltinNameRejecterCount = 0;  // as gBuiltinNameAliasCount

void registerBuiltinNameRejected(int frontendKind, BuiltinNameRejectedFn rejected) {
    if (!rejected) {
        return;
    }
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);
    size_t count = atomic_load_explicit(&gBuiltinNameRejecterCount, memory_order_relaxed);
    for (size_t i = 0; i < count; ++i) {
        if (gBuiltinNameRejecters[i].frontendKind == frontendKind &&
            gBuiltinNameRejecters[i].rejected == rejected) {
            pthread_mutex_unlock(&builtin_registry_mutex);
            return;
        }
    }
    if (count < MAX_BUILTIN_NAME_REJECTERS) {
        gBuiltinNameRejecters[count].frontendKind = frontendKind;
        gBuiltinNameRejecters[count].rejected = rejected;
        atomic_store_explicit(&gBuiltinNameRejecterCount, count + 1, memory_order_release);
    }
    pthread_mutex_unlock(&builtin_registry_mutex);
}

bool builtinNameRejectedByFrontend(const char* name) {
    if (!name) {
        return false;
    }
    int kind = (int)frontendGetKind();
    size_t count = atomic_load_explicit(&gBuiltinNameRejecterCount, memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (gBuiltinNameRejecters[i].frontendKind == kind &&
            gBuiltinNameRejecters[i].rejected(name)) {
            return true;
        }
    }
    return false;
}

static int builtinIdAsRegistered(const char *name) {
    if (!name) {
        return -1;
    }
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    char canonical[MAX_SYMBOL_LENGTH];
    if (!canonicalizeBuiltinName(name, canonical, sizeof(canonical))) {
        return -1;
    }

    pthread_mutex_lock(&builtin_registry_mutex);
    size_t id = SIZE_MAX;
    VmBuiltinMapping *mapping = builtinRegistryLookupMappingUnlocked(canonical, &id);
    int result = -1;
    if (mapping && id != SIZE_MAX && id <= (size_t)INT_MAX) {
        if (id < num_vm_builtins) {
            if (mapping->handler) {
                result = (int)id;
            }
        } else if (id - num_vm_builtins < num_extra_vm_builtins) {
            result = (int)id;
        }
    }
    pthread_mutex_unlock(&builtin_registry_mutex);

    return result;
}

int getVmBuiltinID(const char *name) {
    int id = builtinIdAsRegistered(name);
    return (shellViewOfId(id) == SHELL_VIEW_ONLY || vmBuiltinHiddenFromFrontend(id)) ? -1 : id;
}

void registerShellVmBuiltin(const char *name, VmBuiltinFn handler,
        BuiltinRoutineType type, const char *display_name, EffectMask effect_mask) {
    if (!name || !handler) return;
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    /* What the name was before, as registered: the registering thread may
     * itself be running Aether. A language builtin keeps its handler and
     * effect for Aether, recorded before the shell's replace them. */
    int prior = builtinIdAsRegistered(name);
    if (prior >= 0 && prior < SHELL_VIEW_MAX_IDS) {
        VmBuiltinFn prior_handler = handlerByIdAsRegistered(prior);
        EffectMask prior_mask = effectMaskByIdAsRegistered(prior);
        pthread_mutex_lock(&builtin_registry_mutex);
        size_t count = atomic_load_explicit(&g_shell_replaced_count, memory_order_relaxed);
        if (atomic_load_explicit(&g_shell_view[prior], memory_order_relaxed) == SHELL_VIEW_NONE &&
            prior_handler && count < SHELL_REPLACED_MAX) {
            g_shell_replaced[count].id = prior;
            g_shell_replaced[count].handler = prior_handler;
            g_shell_replaced[count].mask = prior_mask;
            atomic_store_explicit(&g_shell_replaced_count, count + 1, memory_order_release);
            atomic_store_explicit(&g_shell_view[prior], SHELL_VIEW_REPLACED, memory_order_release);
            atomic_store_explicit(&g_shell_view_used, true, memory_order_release);
        }
        pthread_mutex_unlock(&builtin_registry_mutex);
    }

    registerVmBuiltinFrom(name, handler, type, display_name, effect_mask, true);

    if (prior < 0) {
        int id = builtinIdAsRegistered(name);
        if (id >= 0 && id < SHELL_VIEW_MAX_IDS) {
            atomic_store_explicit(&g_shell_view[id], SHELL_VIEW_ONLY, memory_order_release);
            atomic_store_explicit(&g_shell_view_used, true, memory_order_release);
        }
    }
}

Value vmBuiltinSqr(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Sqr expects 1 argument.");
        return makeInt(0);
    }
    Value arg = args[0];
    if (IS_INTLIKE(arg)) {
        long long v = AS_INTEGER(arg);
        long long r;
        if (__builtin_mul_overflow(v, v, &r)) {
            if (frontendIsPascal() && !(vm && vm->pascal_overflow_checks)) {
                r = (long long)((unsigned long long)v * (unsigned long long)v);  /* wraps, as in fpc */
            } else {
                runtimeError(vm, "Runtime Error: Integer overflow.");
                return makeInt(0);
            }
        }
        return pscalIntResultLike1(arg, r);
    } else if (isRealType(VALUE_TYPE(arg))) {
        long double v = AS_REAL(arg);
        return makeReal(v * v);
    }
    runtimeError(vm, "Sqr expects an Integer or Real argument. Got %s.", varTypeToString(VALUE_TYPE(arg)));
    return makeInt(0);
}

Value vmBuiltinChr(VM* vm, int arg_count, Value* args) {
    /* chr(n, 1) is Pascal's WideChar(n) cast: the low 16 bits, a wide char. */
    if (arg_count == 2 && frontendIsPascal() && IS_INTLIKE(args[0]) && IS_INTLIKE(args[1]) &&
        AS_INTEGER(args[1]) != 0) {
        long long wide = AS_INTEGER(args[0]) & 0xFFFF;
        return wide <= PASCAL_CHAR_MAX ? makeChar((int)wide) : makeWideChar((int)wide);
    }
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "Chr expects 1 integer argument.");
        return makeChar('\0');
    }
    long long code = AS_INTEGER(args[0]);
    if (code < 0 || code > UNICODE_MAX) {
        if (frontendIsAether()) {
            runtimeError(vm, "[AETH-RUNTIME-CHR-RANGE] chr(%lld): not a Unicode code point; chr "
                             "takes 0 to 1114111 (0x10FFFF).\nhint: check the code first, e.g. "
                             "`if n >= 0 && n <= 1114111 { ... }`.", code);
        } else {
            runtimeError(vm, "Chr argument out of range (0-0x10FFFF).");
        }
        return makeChar('\0');
    }
    // Under Aether, Text is Unicode and chr(n) is code point n: 128..255 are
    // wide chars too (é for 233), so ord(chr(n)) == n. A byte char there
    // printed through CP437 (chr(233) was Θ) and did not equal "é".
    if (code <= (frontendIsAether() ? 127 : PASCAL_CHAR_MAX)) {
        return makeChar((int)code);
    }
    /* Pascal: a Char is a byte, and Chr keeps the low 8 bits as Free Pascal
     * does without {$R+} (Chr(300) is ','); under {$R+} the range check
     * raises before this is reached. */
    if (frontendIsPascal()) return makeChar((int)(code & 0xFF));
    /* Aether: a surrogate (U+D800..U+DFFF) names no character, and its UTF-8
     * form is U+FFFD; the value itself must be U+FFFD too, or `chr(55296) ==
     * "\ufffd"` was false until the result was stored in a Text local. */
    if (frontendIsAether() && code >= 0xD800 && code <= 0xDFFF) code = 0xFFFD;
    return makeWideChar((int)code);
}

/* The next (step 1) or the previous (-1) member of an enumeration, or a void value when there is none. */
Value pscalEnumNeighbour(Value member, int step) {
    int ordinal = AS_ENUM(member).ordinal + step;
    int members = pscalEnumMemberCount(&member);
    if (ordinal < 0 || (members >= 0 && ordinal >= members)) return makeVoid();
    Value result = makeEnum(AS_ENUM(member).enum_name, ordinal);
    ENUM_META(result) = ENUM_META(member);
    ENUM_TYPE_DEF(result) = ENUM_TYPE_DEF(member);
    return result;
}

Value vmBuiltinSucc(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Succ expects 1 argument.");
        return makeVoid();
    }
    Value arg = args[0];
    /* Pascal: a Char stays a Char (Succ('Z') is '['); IS_INTLIKE takes it too. */
    if (!(frontendIsPascal() && (VALUE_TYPE(arg) == TYPE_CHAR || VALUE_TYPE(arg) == TYPE_BOOLEAN)) &&
        IS_INTLIKE(arg)) {
        // The successor of the type's largest value does not exist: it was a
        // signed overflow (undefined behaviour, wrapping to the minimum).
        long long cur = AS_INTEGER(arg);
        if (VALUE_TYPE(arg) == TYPE_UINT64) {
            if ((unsigned long long)cur == ULLONG_MAX) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Succ integer overflow.");
                return makeVoid();
            }
            return pscalIntResultLike1(arg, (long long)((unsigned long long)cur + 1ULL));
        }
        long long next;
        if (__builtin_add_overflow(cur, 1LL, &next)) {
            if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Succ integer overflow.");
            return makeVoid();
        }
        return pscalIntResultLike1(arg, next);
    }
    switch(VALUE_TYPE(arg)) {
        case TYPE_CHAR:
            if (AS_CHAR(arg) >= PASCAL_CHAR_MAX) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Succ char overflow.");
                return makeVoid();
            }
            return makeChar(AS_CHAR(arg) + 1);
        case TYPE_BOOLEAN:
            /* Succ(False) is True; True has no successor, as Pred(False). */
            if (VAL_INT(arg) != 0) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Succ boolean overflow.");
                return makeVoid();
            }
            return makeBoolean(1);
        case TYPE_ENUM: {
            Value next = pscalEnumNeighbour(arg, 1);
            if (VALUE_TYPE(next) == TYPE_VOID && !vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) {
                runtimeError(vm, "Succ enum overflow.");
            }
            return next;
        }
        default:
            runtimeError(vm, "Succ requires an ordinal type argument. Got %s.",
                         varTypeToString(VALUE_TYPE(arg)));
            return makeVoid();
    }
}

Value vmBuiltinUpcase(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Upcase expects 1 argument, got %d.", arg_count);
        return makeChar('\0');
    }

    Value arg = args[0];
    int c;
    /* Pascal: UpCase of a string is the string with a..z in capitals, as
     * Free Pascal's string form (which leaves other characters alone). */
    if (frontendIsPascal() && isPascalStringType(VALUE_TYPE(arg))) {
        const char* src = AS_STRING(arg) ? AS_STRING(arg) : "";
        char* up = strdup(src);
        if (!up) { runtimeError(vm, "UpCase: out of memory."); return makeString(""); }
        for (char* p = up; *p; ++p) {
            if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 'a' + 'A');
        }
        Value result = makeString(up);
        free(up);
        return result;
    }
    if (VALUE_TYPE(arg) == TYPE_CHAR || VALUE_TYPE(arg) == TYPE_WIDECHAR) {
        c = AS_CHAR(arg);
    } else if (IS_INTLIKE(arg)) {
        c = (int)AS_INTEGER(arg);
    } else if (IS_REAL(arg)) {
        /*
         * Some frontends currently promote integer literals or variables to a
         * floating‑point type when used as arguments.  Accept real numbers and
         * coerce them back to an integer so `toupper` behaves correctly even if
         * the value was widened to a real earlier in the pipeline.
         */
        c = (int)AS_REAL(arg);
    } else if (isPascalStringType(VALUE_TYPE(arg))) {
        const char* s = AS_STRING(arg);
        if (s && s[0] != '\0') {
            uint32_t codepoint = 0;
            size_t advance = 0;
            if (decodeUtf8Codepoint(s, strlen(s), &codepoint, &advance)) {
                c = (int)codepoint;
            } else {
                c = (unsigned char)s[0];
            }
        } else {
            runtimeError(vm,
                         "Upcase expects a non-empty string or char argument. Got an empty string.");
            return makeChar('\0');
        }
    } else {
        runtimeError(vm,
                     "Upcase expects a char, int, or non-empty string argument. Got %s.",
                     varTypeToString(VALUE_TYPE(arg)));
        return makeChar('\0');
    }
    if (c >= 0 && c <= 255) {
        return makeChar(toupper((unsigned char)c));
    }
    return makeWideChar(c);
}

Value vmBuiltinPos(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) { // Changed this to a general error
        runtimeError(vm, "Pos expects 2 arguments.");
        return makeInt(0);
    }
    /* A static array of Char stands for its text (Free Pascal). */
    if (frontendIsPascal() && (VALUE_TYPE(args[0]) == TYPE_ARRAY || VALUE_TYPE(args[1]) == TYPE_ARRAY)) {
        Value conv[2] = { args[0], args[1] };
        bool made[2] = { false, false };
        for (int k = 0; k < 2; k++) {
            char *text = pascalCharArrayText(&args[k]);
            if (text) { conv[k] = makeString(text); made[k] = true; free(text); }
        }
        if (made[0] || made[1]) {
            Value r = vmBuiltinPos(vm, 2, conv);
            for (int k = 0; k < 2; k++) if (made[k]) freeValue(&conv[k]);
            return r;
        }
    }
    // Allow the first argument to be a char
    if (!isPascalStringType(VALUE_TYPE(args[0])) && !isPascalCharType(VALUE_TYPE(args[0]))) {
        runtimeError(vm, "Pos first argument must be a string or char.");
        return makeInt(0);
    }
    if (!vmArgIsText(&args[1])) {
        runtimeError(vm, "Pos second argument must be a string.");
        return makeInt(0);
    }

    const char* needle = NULL;
    char needle_buf[5] = {0};
    if (VALUE_TYPE(args[0]) == TYPE_CHAR) {
        needle_buf[0] = AS_CHAR(args[0]);
        needle = needle_buf;
    } else if (VALUE_TYPE(args[0]) == TYPE_WIDECHAR) {
        encodeUtf8Codepoint((uint32_t)AS_CHAR(args[0]), needle_buf);
        needle = needle_buf;
    } else {
        needle = AS_STRING(args[0]);
    }
    const char* haystack = AS_STRING(args[1]);

    /* The result follows the frontend's string base, and so does the "absent"
     * sentinel: 1-based frontends return 0 (which cannot be a valid 1-based
     * index), but 0 IS a valid index for a 0-based frontend -- a match at the
     * very start -- so those return -1 instead. Keeping 0 there would make a
     * prefix match indistinguishable from "not found". */
    const long long pos_base = frontendIsZeroBasedStrings() ? 0 : 1;
    const long long pos_absent = frontendIsZeroBasedStrings() ? -1 : 0;

    if (!needle || !haystack) return makeInt(pos_absent);
    // An empty substring is not found (Free Pascal: Pos('', s) = 0); strstr
    // matched it at the start. 0-based frontends keep their match at 0.
    if (needle[0] == '\0' && !frontendIsZeroBasedStrings()) return makeInt(pos_absent);

    const char* found = strstr(haystack, needle);
    if (!found) {
        return makeInt(pos_absent);
    }
    if (VALUE_TYPE(args[1]) == TYPE_UNICODE_STRING) {
        size_t prefix_len = (size_t)(found - haystack);
        return makeInt((long long)utf8CodepointCount(haystack, prefix_len) + pos_base);
    }
    return makeInt((long long)(found - haystack) + pos_base);
}

/* Format conversion helpers.
 *
 * Every integer argument these builtins hand to the C library is a long long
 * (or unsigned long long) and every real a long double, whatever length
 * modifier the program wrote -- the modifier only says how the program thinks
 * of the value. So the spec passed to the C library is rebuilt with the
 * modifier that matches what is actually passed: "ll" for the integer
 * conversions, "L" for the real ones, none for %c/%s/%p. Passing the
 * program's own modifier through made "%d" receive a long long and "%Lf" a
 * double (undefined behaviour; garbage on x86-64 Linux). */
static const char *builtinPrintfCLength(char spec) {
    switch (spec) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X':
            return "ll";
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
            return "L";
        default:
            return "";
    }
}

/* Accumulate one decimal digit of a width/precision field, saturating instead
 * of overflowing int on an absurdly long digit run. */
static int builtinPrintfAccumDigit(int value, char digit) {
    if (value > (INT_MAX - 9) / 10) {
        return value;
    }
    return value * 10 + (digit - '0');
}

/* snprintf into a heap buffer sized for the whole result: no fixed-size
 * scratch buffer to silently cut a piece short. Returns NULL on failure. */
static char *builtinAsprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(ap2);
        return NULL;
    }
    char *out = (char *)malloc((size_t)needed + 1);
    if (out) {
        vsnprintf(out, (size_t)needed + 1, fmt, ap2);
    }
    va_end(ap2);
    return out;
}

/* A format given as text, or as a char* or an array of char (then a copy in *owned). */
static const char* builtinFormatText(VM* vm, const Value* v, char** owned) {
    *owned = NULL;
    if (isPascalStringType(VALUE_TYPE(*v))) return AS_STRING(*v);
    if ((VALUE_TYPE(*v) == TYPE_POINTER || VALUE_TYPE(*v) == TYPE_ARRAY) && pascalValueIsPChar(v)) {
        *owned = pascalPCharToCString(vm, v);
    }
    return *owned;
}

Value vmBuiltinPrintf(VM* vm, int arg_count, Value* args) {
    char* owned = NULL;
    const char* fmt = arg_count > 0 ? builtinFormatText(vm, &args[0], &owned) : NULL;
    if (!fmt) {
        runtimeError(vm, "printf expects a format string as the first argument.");
        return makeInt(0);
    }
    char* shown_text;
    size_t shown_length;
    FILE* shown = crtTextOpen(&shown_text, &shown_length);
    long long written = vmPrintfTo(vm, shown ? shown : stdout, fmt, args + 1, arg_count - 1, !frontendIsClike());
    if (shown) crtTextClose(shown, &shown_text, &shown_length, false);
    free(owned);
    /* Each printf was flushed, to a pipe or a file too: a write per call where C's stdout
     * keeps a buffer. A terminal still sees each one at once. */
    if (vmStdoutFlushEachWrite()) {
        fflush(stdout);
    }
    return makeInt(written);
}

// fprintf(file, fmt, ...)
Value vmBuiltinFprintf(VM* vm, int arg_count, Value* args) {
    if (arg_count < 2) {
        runtimeError(vm, "fprintf expects at least (file, format).");
        return makeInt(0);
    }
    // Determine output FILE*
    FILE* output_stream = NULL;
    const Value* farg = &args[0];
    if (VALUE_TYPE(*farg) == TYPE_POINTER && AS_POINTER(*farg)) farg = (const Value*)AS_POINTER(*farg);
    if (VALUE_TYPE(*farg) == TYPE_FILE && AS_FILE(*farg)) {
        output_stream = vmOutputStream(AS_FILE(*farg));
    } else {
        runtimeError(vm, "fprintf first argument must be an open file.");
        return makeInt(0);
    }
    char* owned = NULL;
    const char* fmt = builtinFormatText(vm, &args[1], &owned);
    if (!fmt) {
        runtimeError(vm, "fprintf expects a format string as the second argument.");
        return makeInt(0);
    }
    if (output_stream == stderr) {
        /* What was printed before an error message comes before it where both go to one
         * place, now that printf to a pipe is buffered. */
        fflush(stdout);
    }
    long long written = vmPrintfTo(vm, output_stream, fmt, args + 2, arg_count - 2, !frontendIsClike());
    free(owned);
    fflush(output_stream);
    return makeInt(written);
}

// fflush([file])
Value vmBuiltinFflush(VM* vm, int arg_count, Value* args) {
    if (arg_count == 0) {
        pscalRuntimeVmFlushOutput();
        fflush(NULL);
        return makeInt(0);
    }
    if (arg_count != 1) {
        runtimeError(vm, "fflush expects (file).");
        return makeInt(0);
    }
    const Value* farg = &args[0];
    if (VALUE_TYPE(*farg) == TYPE_POINTER && AS_POINTER(*farg)) {
        farg = (const Value*)AS_POINTER(*farg);
    }
    if (VALUE_TYPE(*farg) != TYPE_FILE || !AS_FILE(*farg)) {
        runtimeError(vm, "fflush requires a valid file argument.");
        return makeInt(0);
    }
    fflush(vmOutputStream(AS_FILE(*farg)));
    return makeInt(0);
}

// fopen(path, mode) -> FILE
Value vmBuiltinFopen(VM* vm, int arg_count, Value* args) {
    char pathBuf[5], modeBuf[5];
    const char* path = arg_count == 2 ? valueText(&args[0], pathBuf) : NULL;
    const char* mode = arg_count == 2 ? valueText(&args[1], modeBuf) : NULL;
    if (!path || !mode) {
        runtimeError(vm, "fopen expects (path:string, mode:string).");
        return makeVoid();
    }
    FILE* f = vmOpenFile(vm, path, mode);
    if (!f) {
        runtimeError(vm, "fopen failed for '%s'", path);
        return makeVoid();
    }
    Value v = makeVoid();
    SET_VALUE_TYPE(&v, TYPE_FILE);
    pscalFileEnsureObj(&v);
    AS_FILE(v) = f;
    FILE_FILENAME(v) = strdup(path);
    return v;
}

// fclose(file)
Value vmBuiltinFclose(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "fclose expects (file).");
        return makeVoid();
    }
    Value* farg = (Value*)&args[0];
    if (VALUE_TYPE(*farg) == TYPE_POINTER && AS_POINTER(*farg)) farg = (Value*)AS_POINTER(*farg);
    if (VALUE_TYPE(*farg) != TYPE_FILE || !AS_FILE(*farg)) {
        runtimeError(vm, "fclose requires a valid file argument.");
        return makeVoid();
    }
    vmMaybeCloseFileValue(vm, farg);
    return makeVoid();
}

/* ---- Pascal's standard routines Delete, Insert, Assigned, GetTickCount and
 * Move. Only Pascal sees them (see languageOnlyBuiltins): CLike, Rea, Aether
 * and the shell keep these names for their own use. ---- */

/* Free Pascal's four string comparisons, as they behave there:
 *   CompareText      ASCII letters folded to upper case; the difference of
 *                    the first differing bytes, else of the lengths
 *   CompareStr       bytes; the sign of the first difference, else the
 *                    difference of the lengths
 *   AnsiCompareText  ASCII letters folded to lower case; -1, 0 or 1
 *   AnsiCompareStr   bytes; -1, 0 or 1
 * (TStringList sorts and searches with the Ansi pair.) */
static Value pascalCompareStrings(VM *vm, int arg_count, Value *args, const char *who, int mode) {
    char b1[5], b2[5];
    const char *s1 = (arg_count == 2) ? valueText(&args[0], b1) : NULL;
    const char *s2 = (arg_count == 2) ? valueText(&args[1], b2) : NULL;
    if (!s1 || !s2) {
        runtimeError(vm, "%s expects two strings.", who);
        return makeInt(0);
    }
    size_t n1 = strlen(s1), n2 = strlen(s2);
    size_t n = n1 < n2 ? n1 : n2;
    for (size_t i = 0; i < n; i++) {
        int c1 = (unsigned char)s1[i], c2 = (unsigned char)s2[i];
        if (mode == 0) {
            if (c1 >= 'a' && c1 <= 'z') c1 -= 32;
            if (c2 >= 'a' && c2 <= 'z') c2 -= 32;
        } else if (mode == 2) {
            if (c1 >= 'A' && c1 <= 'Z') c1 += 32;
            if (c2 >= 'A' && c2 <= 'Z') c2 += 32;
        }
        if (c1 != c2) {
            if (mode == 0) return makeInt(c1 - c2);
            return makeInt(c1 < c2 ? -1 : 1);
        }
    }
    long long d = (long long)n1 - (long long)n2;
    if (mode >= 2) d = (d > 0) - (d < 0);
    return makeInt(d);
}

Value vmBuiltinPascalCompareText(VM *vm, int arg_count, Value *args) {
    return pascalCompareStrings(vm, arg_count, args, "CompareText", 0);
}
Value vmBuiltinPascalCompareStr(VM *vm, int arg_count, Value *args) {
    return pascalCompareStrings(vm, arg_count, args, "CompareStr", 1);
}
Value vmBuiltinPascalAnsiCompareText(VM *vm, int arg_count, Value *args) {
    return pascalCompareStrings(vm, arg_count, args, "AnsiCompareText", 2);
}
Value vmBuiltinPascalAnsiCompareStr(VM *vm, int arg_count, Value *args) {
    return pascalCompareStrings(vm, arg_count, args, "AnsiCompareStr", 3);
}

/* IfThen(Cond, A, B): StrUtils' and Math's IfThen, one routine for all their
 * overloads. Both arguments are evaluated, as for any function. The result
 * is a string when either is text, a Double when either is real, an Int64
 * when either is 64-bit, an Integer otherwise; B defaults to '' or 0. */
Value vmBuiltinPascalIfThen(VM *vm, int arg_count, Value *args) {
    if ((arg_count != 2 && arg_count != 3) || !IS_BOOLEAN(args[0])) {
        runtimeError(vm, "IfThen expects (Boolean, Value, Value).");
        return makeInt(0);
    }
    Value *a = &args[1];
    Value *b = arg_count == 3 ? &args[2] : NULL;
    VarType ta = VALUE_TYPE(*a), tb = b ? VALUE_TYPE(*b) : ta;
    bool text = isPascalStringType(ta) || isPascalCharType(ta) || isPascalStringType(tb) || isPascalCharType(tb);
    bool real = !text && (isRealType(ta) || isRealType(tb));
    bool wide = !text && !real && (ta == TYPE_INT64 || ta == TYPE_UINT64 || tb == TYPE_INT64 || tb == TYPE_UINT64);
    bool chosen_a = AS_BOOLEAN(args[0]);
    Value *pick = chosen_a ? a : b;
    if (text) {
        if (!pick) return makeString("");
        char letter[5];
        const char *picked = valueText(pick, letter);
        if (picked) return makeString(picked);
        runtimeError(vm, "IfThen: both values must be strings.");
        return makeString("");
    }
    if (!pick) return real ? makeDouble(0.0) : (wide ? makeInt64(0) : makeInt(0));
    if (real) {
        if (isRealType(VALUE_TYPE(*pick))) return makeDouble((double)AS_REAL(*pick));
        if (IS_INTLIKE(*pick)) return makeDouble((double)AS_INTEGER(*pick));
    } else if (IS_INTLIKE(*pick)) {
        return wide ? makeInt64(AS_INTEGER(*pick)) : makeInt(AS_INTEGER(*pick));
    }
    runtimeError(vm, "IfThen: the values must be numbers or strings.");
    return makeInt(0);
}

/* __pas_qarith(a, b, op): +, - or * (op 0, 1, 2) of two integers under
 * {$Q+}. PSCAL, like Free Pascal on a 64-bit target, works out integer
 * arithmetic in 64 bits, so only an Int64 or QWord result can overflow; that
 * is an EIntOverflow instead of wrapping. A result too wide for the variable
 * it goes into is {$R+}'s business (__pas_range). */
Value vmBuiltinPascalQArith(VM *vm, int arg_count, Value *args) {
    if (arg_count != 3 || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "__pas_qarith expects 3 arguments.");
        return makeInt(0);
    }
    int op = (int)AS_INTEGER(args[2]);
    Value a = args[0], b = args[1];
    if (!isIntegerFamilyType(VALUE_TYPE(a)) || !isIntegerFamilyType(VALUE_TYPE(b))) {
        /* Not two integers after all (the compiler judged by declared types). */
        double x = asDbl(a), y = asDbl(b);
        return makeReal(op == 0 ? x + y : op == 1 ? x - y : x * y);
    }
    bool unsigned_op = VALUE_TYPE(a) == TYPE_UINT64 || VALUE_TYPE(b) == TYPE_UINT64;
    bool overflow;
    Value result = makeInt(0);
    if (unsigned_op) {
        __int128 x = VALUE_TYPE(a) == TYPE_UINT64 ? (__int128)(unsigned long long)AS_INTEGER(a) : (__int128)asI64(a);
        __int128 y = VALUE_TYPE(b) == TYPE_UINT64 ? (__int128)(unsigned long long)AS_INTEGER(b) : (__int128)asI64(b);
        __int128 r = op == 0 ? x + y : op == 1 ? x - y : x * y;
        overflow = r < 0 || r > (__int128)ULLONG_MAX;
        if (!overflow) result = makeUInt64((unsigned long long)r);
    } else {
        long long x = asI64(a), y = asI64(b), r = 0;
        overflow = op == 0 ? __builtin_add_overflow(x, y, &r)
                 : op == 1 ? __builtin_sub_overflow(x, y, &r)
                           : __builtin_mul_overflow(x, y, &r);
        if (!overflow) result = pscalIntResultLike2(a, b, r);
    }
    if (overflow) {
        if (!vmPascalRaiseRuntime(vm, "EIntOverflow", "Arithmetic overflow", true)) {
            runtimeError(vm, "Runtime Error: Arithmetic overflow (EIntOverflow): the result is outside %s's range.",
                         unsigned_op ? "QWord" : "Int64");
        }
        return makeInt(0);
    }
    return result;
}

/* __pas_range(v, lo, hi, kind) under {$R+}: v, about to be stored into an
 * ordinal variable or passed for an ordinal parameter, must be in its type.
 * kind 0: lo..hi; 1: a QWord (no negative value); 2: an Int64 (no QWord
 * above High(Int64)); 3: lo..hi are the ordinals of letters, Booleans or an
 * enumeration's members. Returns v; outside, an ERangeError. */
Value vmBuiltinPascalRange(VM *vm, int arg_count, Value *args) {
    if (arg_count != 4 || !IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2]) || !IS_INTLIKE(args[3])) {
        runtimeError(vm, "__pas_range expects 4 arguments.");
        return makeInt(0);
    }
    Value v = args[0];
    long long lo = AS_INTEGER(args[1]), hi = AS_INTEGER(args[2]);
    int kind = (int)AS_INTEGER(args[3]);
    bool member = kind == 3 && VALUE_TYPE(v) == TYPE_ENUM;
    if (!isIntlikeType(VALUE_TYPE(v)) && !member) {
        return makeCopyOfValue(&v);
    }
    bool is_uint64 = VALUE_TYPE(v) == TYPE_UINT64;
    long long n = member ? AS_ENUM(v).ordinal : asI64(v);
    bool ok;
    if (kind == 1) {
        ok = is_uint64 || n >= 0;
    } else if (kind == 2) {
        ok = !is_uint64 || n >= 0;
    } else {
        ok = !(is_uint64 && n < 0) && n >= lo && n <= hi;
    }
    if (ok) {
        return makeCopyOfValue(&v);
    }
    if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) {
        if (kind == 0 || kind == 3) {
            if (is_uint64) {
                runtimeError(vm, "Runtime Error: Range check error (ERangeError): %llu is outside %lld..%lld.",
                             (unsigned long long)n, lo, hi);
            } else {
                runtimeError(vm, "Runtime Error: Range check error (ERangeError): %lld is outside %lld..%lld.",
                             n, lo, hi);
            }
        } else if (kind == 1) {
            runtimeError(vm, "Runtime Error: Range check error (ERangeError): %lld is outside QWord's range.", n);
        } else {
            runtimeError(vm, "Runtime Error: Range check error (ERangeError): %llu is outside Int64's range.",
                         (unsigned long long)n);
        }
    }
    return makeInt(0);
}

/* __pas_shift(a, count, kind): Free Pascal's shl and shr on a 64-bit target.
 * kind is the left operand's VarType, plus 256 for shr. An operand of 32
 * bits or fewer is shifted as a 32-bit value (a Byte or Word as a Longint, a
 * Cardinal as itself), anything wider as 64 bits; the count is taken modulo
 * the width, as the hardware does; shr is always a logical shift. So
 * `1 shl 63` is $80000000 (a Longint), and a negative Longint shr 3 has
 * zeros shifted in at bit 31. */
Value vmBuiltinPascalShift(VM *vm, int arg_count, Value *args) {
    if (arg_count != 3 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "Operands for 'shl' and 'shr' must be integers.");
        return makeInt(0);
    }
    long long kind = AS_INTEGER(args[2]);
    bool shr = (kind & 256) != 0;
    VarType lt = (VarType)(kind & 255);
    bool wide = (lt == TYPE_INT64 || lt == TYPE_UINT64);
    unsigned long long a = (unsigned long long)AS_INTEGER(args[0]);
    unsigned long long count = (unsigned long long)AS_INTEGER(args[1]) & (wide ? 63u : 31u);
    if (wide) {
        unsigned long long r = shr ? (a >> count) : (a << count);
        return (lt == TYPE_UINT64) ? makeUInt64(r) : makeInt64((long long)r);
    }
    uint32_t a32 = (uint32_t)a;
    uint32_t r32 = shr ? (a32 >> count) : (a32 << count);
    if (lt == TYPE_UINT32) return makeUInt32(r32);
    return makeInt((long long)(int32_t)r32);
}

/* ---- Free Pascal 3.2.2's RandSeed, Random and Randomize, for a Pascal
 * program that names RandSeed (the semantic pass rewrites its calls to
 * these). The generator is the Mersenne Twister MT19937 as fpc's System unit
 * runs it, so a seed gives fpc's numbers: Random reseeds whenever RandSeed is
 * not what it left there, and leaves `not RandSeed` behind so that setting
 * the same seed again restarts the sequence. Like fpc's, the state is the
 * program's, shared by its threads (one per tab in the iOS app). ---- */
#define PAS_MT_N 624
#define PAS_MT_M 397
typedef struct {
    uint32_t state[PAS_MT_N];
    uint32_t index;
    uint32_t randseed;
    uint32_t old_randseed;
} PascalMtRng;
static PSCAL_THREAD_LOCAL PascalMtRng gPasMt = { {0}, PAS_MT_N + 1, 0, 0 };
static pthread_mutex_t gPasMtLock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t pasMtTwist(uint32_t u, uint32_t v) {
    uint32_t mix = (u & 0x80000000u) | (v & 0x7FFFFFFFu);
    return (mix >> 1) ^ ((uint32_t)(-(int32_t)(v & 1u)) & 0x9908B0DFu);
}

static uint32_t pasMtNextLocked(void) {
    PascalMtRng *g = &gPasMt;
    uint32_t idx = g->index++;
    if (g->randseed != g->old_randseed || idx >= PAS_MT_N + 1) {
        g->state[0] = g->randseed;
        for (uint32_t i = 1; i < PAS_MT_N; i++) {
            g->state[i] = 1812433253u * (g->state[i - 1] ^ (g->state[i - 1] >> 30)) + i;
        }
        g->randseed = ~g->randseed;
        g->old_randseed = g->randseed;
        idx = PAS_MT_N;
    }
    if (idx == PAS_MT_N) {
        /* fpc's update: N-M iterations, then the rest, then the last. */
        int k;
        for (k = 0; k < PAS_MT_N - PAS_MT_M; k++)
            g->state[k] = g->state[k + PAS_MT_M] ^ pasMtTwist(g->state[k], g->state[k + 1]);
        for (; k < PAS_MT_N - 1; k++)
            g->state[k] = g->state[k + (PAS_MT_M - PAS_MT_N)] ^ pasMtTwist(g->state[k], g->state[k + 1]);
        g->state[PAS_MT_N - 1] = g->state[PAS_MT_M - 1] ^ pasMtTwist(g->state[PAS_MT_N - 1], g->state[0]);
        idx = 0;
        g->index = 1;
    }
    uint32_t r = g->state[idx];
    r ^= r >> 11;
    r ^= (r << 7) & 0x9D2C5680u;
    r ^= (r << 15) & 0xEFC60000u;
    r ^= r >> 18;
    return r;
}

/* __pas_randseed(op, value): op 0 reads RandSeed, 1 stores value into it,
 * 2 is Randomize (RandSeed from the clock, as fpc does on Unix). */
Value vmBuiltinPascalRandSeed(VM *vm, int arg_count, Value *args) {
    if (arg_count != 2 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "__pas_randseed expects (op, value).");
        return makeUInt32(0);
    }
    long long op = AS_INTEGER(args[0]);
    pthread_mutex_lock(&gPasMtLock);
    if (op == 1) {
        gPasMt.randseed = (uint32_t)AS_INTEGER(args[1]);
    } else if (op == 2) {
        gPasMt.randseed = (uint32_t)time(NULL);
    }
    uint32_t seed = gPasMt.randseed;
    pthread_mutex_unlock(&gPasMtLock);
    return makeUInt32(seed);
}

/* __pas_mt_random(l): fpc's Random(l), its Int64 version for an Int64 or
 * QWord l and its Longint version for anything narrower. */
Value vmBuiltinPascalMtRandom(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "Random expects an integer argument.");
        return makeInt(0);
    }
    long long l = AS_INTEGER(args[0]);
    VarType lt = VALUE_TYPE(args[0]);
    bool wide = (lt == TYPE_INT64 || lt == TYPE_UINT64);
    pthread_mutex_lock(&gPasMtLock);
    if (!wide) {
        int32_t l32 = (int32_t)l;
        if (l32 < 0) l32++;
        uint32_t u = pasMtNextLocked();
        pthread_mutex_unlock(&gPasMtLock);
        return makeInt((long long)(int32_t)(((int64_t)u * (int64_t)l32) >> 32));
    }
    uint64_t lo = pasMtNextLocked();
    uint64_t hi = pasMtNextLocked();
    pthread_mutex_unlock(&gPasMtLock);
    int64_t r = (int64_t)(lo | ((hi << 32) & (uint64_t)INT64_MAX));
    return makeInt64(l != 0 ? r % l : 0);
}

/* __pas_mt_random_real(): fpc's Random with no argument, in [0, 1). */
Value vmBuiltinPascalMtRandomReal(VM *vm, int arg_count, Value *args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "Random with no argument takes none.");
        return makeReal(0.0);
    }
    pthread_mutex_lock(&gPasMtLock);
    uint32_t u = pasMtNextLocked();
    pthread_mutex_unlock(&gPasMtLock);
    return makeReal((long double)u * (1.0L / 4294967296.0L));
}

/* __pas_fmt_settings(DecimalSeparator, ThousandSeparator, CurrencyString,
 * CurrencyFormat, NegCurrFormat, CurrencyDecimals): what the compiler puts in
 * front of a Pascal Format, FormatFloat or FloatToStrF call when SysUtils'
 * DefaultFormatSettings (or a TFormatSettings argument) is in play. The
 * values hold for this thread until the next call; the result is ''. */
Value vmBuiltinPascalFmtSettings(VM *vm, int arg_count, Value *args) {
    if (arg_count != 6) {
        runtimeError(vm, "__pas_fmt_settings expects 6 arguments.");
        return makeString("");
    }
    char dec = '.', thou = ',';
    if (VALUE_TYPE(args[0]) == TYPE_CHAR) dec = (char)AS_CHAR(args[0]);
    else if (isPascalStringType(VALUE_TYPE(args[0])) && AS_STRING(args[0]) && AS_STRING(args[0])[0]) dec = AS_STRING(args[0])[0];
    if (VALUE_TYPE(args[1]) == TYPE_CHAR) thou = (char)AS_CHAR(args[1]);
    else if (isPascalStringType(VALUE_TYPE(args[1]))) thou = AS_STRING(args[1]) ? AS_STRING(args[1])[0] : 0;
    char letter[5];
    const char *cur = valueText(&args[2], letter);
    pscalFpcSetFormatSettings(dec, thou, cur ? cur : "",
                              IS_INTLIKE(args[3]) ? (int)AS_INTEGER(args[3]) : 1,
                              IS_INTLIKE(args[4]) ? (int)AS_INTEGER(args[4]) : 5,
                              IS_INTLIKE(args[5]) ? (int)AS_INTEGER(args[5]) : 2);
    return makeString("");
}

/* __pas_float_to_str_f(x, format, precision, digits): SysUtils.FloatToStrF,
 * format being TFloatFormat's ordinal (pscalFpcFloatToStrF). */
Value vmBuiltinPascalFloatToStrF(VM *vm, int arg_count, Value *args) {
    if (arg_count != 4 || !IS_INTLIKE(args[2]) || !IS_INTLIKE(args[3])) {
        runtimeError(vm, "FloatToStrF expects a value, a TFloatFormat, a precision and a digit count.");
        return makeString("");
    }
    double x = isRealType(VALUE_TYPE(args[0])) ? (double)AS_REAL(args[0]) : (double)AS_INTEGER(args[0]);
    long long fmt = (VALUE_TYPE(args[1]) == TYPE_ENUM) ? AS_ENUM(args[1]).ordinal : AS_INTEGER(args[1]);
    char *text = pscalFpcFloatToStrF(x, (int)fmt, (int)AS_INTEGER(args[2]), (int)AS_INTEGER(args[3]));
    Value out = makeString(text ? text : "");
    free(text);
    return out;
}

/* __pas_view_pointer(p, t): p cast to a pointer to the VarType t
 * (PWord(@s[i]), PUInt64(@buf[k])). Reading or writing through it takes t's
 * size in bytes of a string's characters or a byte array (the VM checks the
 * rest). */
Value vmBuiltinPascalViewPointer(VM *vm, int arg_count, Value *args) {
    if (arg_count != 2 || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "__pas_view_pointer expects a pointer and a type.");
        return makeNil();
    }
    if (VALUE_TYPE(args[0]) == TYPE_NIL) return makeNil();
    if (VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "A pointer typecast needs a pointer, not a(n) %s.", varTypeToString(VALUE_TYPE(args[0])));
        return makeNil();
    }
    Value out = makeCopyOfValue(&args[0]);
    PointerObj *po = PSCAL_VALUE_PTR(out, PointerObj);
    if (po) po->view_type = (uint8_t)AS_INTEGER(args[1]);
    return out;
}

/* SysErrorMessage(code): the system's text for an error number. */
Value vmBuiltinPascalSysErrorMessage(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "SysErrorMessage expects an error number.");
        return makeString("");
    }
    return makeString(strerror((int)AS_INTEGER(args[0])));
}

/* A string variable a var parameter points at, unshared so it can be edited. */
static bool resizeDynamicArrayValue(VM* vm, Value* array_value, int dimension_count, const long long* lengths);
static Value copyArraySlice(VM* vm, const Value* src, long long index, long long count);

static Value *pascalStringVarTarget(VM *vm, const Value *arg, const char *who) {
    Value *target = (VALUE_TYPE(*arg) == TYPE_POINTER) ? (Value *)AS_POINTER(*arg) : NULL;
    if (!target || !isPascalStringType(VALUE_TYPE(*target))) {
        runtimeError(vm, "%s expects a string variable.", who);
        return NULL;
    }
    vmOwnCellForWrite(vm, target);
    return target;
}

/* Byte offsets of character positions [from, from+count) of s, clipped to it;
 * positions count code points in a UnicodeString and bytes otherwise. */
static void pascalCharSpan(const char *s, bool unicode, size_t from, size_t count,
                           size_t *out_begin, size_t *out_end) {
    size_t len = strlen(s);
    if (!unicode) {
        size_t b = from < len ? from : len;
        size_t e = (count > len - b) ? len : b + count;
        *out_begin = b; *out_end = e;
        return;
    }
    size_t cps = utf8CodepointCount(s, len);
    size_t b = from < cps ? from : cps;
    size_t e = (count > cps - b) ? cps : b + count;
    *out_begin = utf8ByteOffsetForCodepointIndex(s, len, b);
    *out_end = utf8ByteOffsetForCodepointIndex(s, len, e);
}

/* The dynamic array a var argument names, or NULL. */
static Value *pascalArrayVarTarget(const Value *arg) {
    Value *target = (VALUE_TYPE(*arg) == TYPE_POINTER) ? (Value *)AS_POINTER(*arg) : NULL;
    return target && VALUE_TYPE(*target) == TYPE_ARRAY ? target : NULL;
}

/* The elements of a one-dimensional array, 0 for nil. */
static long long arrayLength(const Value *v) {
    const ArrayObj *a = VALUE_TYPE(*v) == TYPE_ARRAY ? PSCAL_VALUE_PTR(*v, ArrayObj) : NULL;
    if (!a || a->dimensions != 1 || !a->lower_bounds || !a->upper_bounds) return 0;
    const long long n = (long long)a->upper_bounds[0] - a->lower_bounds[0] + 1;
    return n > 0 ? n : 0;
}

/* Swaps `count` elements at `a` with those at `b`, from the end that keeps an overlap in order. */
static void arraySwapRuns(ArrayObj *array, long long a, long long b, long long count) {
    const bool up = a < b;
    for (long long k = 0; k < count; k++) {
        const long long i = up ? count - 1 - k : k;
        if (array->is_packed) {
            const uint8_t t = array->raw[a + i];
            array->raw[a + i] = array->raw[b + i];
            array->raw[b + i] = t;
        } else {
            const Value t = array->elements[a + i];
            array->elements[a + i] = array->elements[b + i];
            array->elements[b + i] = t;
        }
    }
}

/* Delete(A, Index, Count) on a dynamic array: Index counts from 0, and what lies outside A changes nothing. */
static void arrayDelete(VM *vm, Value *target, long long index, long long count) {
    const long long length = arrayLength(target);
    if (index < 0 || index >= length || count < 1) return;
    if (count > length - index) count = length - index;
    /* First an array of its own, if another variable has this one. */
    if (!resizeDynamicArrayValue(vm, target, 1, &length)) return;
    arraySwapRuns(PSCAL_VALUE_PTR(*target, ArrayObj), index + count, index, length - index - count);
    const long long left = length - count;
    (void)resizeDynamicArrayValue(vm, target, 1, &left);
}

/* Insert(Source, A, Index): the array Source before A's element Index (an element alone comes as an array of one). */
static void arrayInsert(VM *vm, const Value *source, Value *target, long long index) {
    if (VALUE_TYPE(*source) != TYPE_ARRAY) {
        runtimeError(vm, "Insert expects an element of the array or an array of the same type.");
        return;
    }
    const long long count = arrayLength(source), length = arrayLength(target);
    if (count == 0) return;
    if (index < 0) index = 0;
    if (index > length) index = length;
    const long long total = length + count;
    if (!resizeDynamicArrayValue(vm, target, 1, &total)) return;
    ArrayObj *array = PSCAL_VALUE_PTR(*target, ArrayObj);
    const ArrayObj *from = PSCAL_VALUE_PTR(*source, ArrayObj);
    arraySwapRuns(array, index, index + count, length - index);
    for (long long i = 0; i < count; i++) {
        Value v = from->is_packed ? makeInt(from->raw[i]) : from->elements[i];
        if (!vmStoreElement(vm, array, (size_t)(index + i), &v)) return;
    }
}

/* __pas_array(A, x, y, ...): a new dynamic array, A's elements and then the values. */
Value vmBuiltinPascalArray(VM *vm, int arg_count, Value *args) {
    if (arg_count < 1 || VALUE_TYPE(args[0]) != TYPE_ARRAY) {
        runtimeError(vm, "An array constructor needs the type of an array.");
        return makeVoid();
    }
    Value out = copyArraySlice(vm, &args[0], 0, LLONG_MAX);
    const long long had = arrayLength(&out), total = had + arg_count - 1;
    if (total == had || !resizeDynamicArrayValue(vm, &out, 1, &total)) return out;
    for (int i = 1; i < arg_count; i++) {
        if (!vmStoreElement(vm, PSCAL_VALUE_PTR(out, ArrayObj), (size_t)(had + i - 1), &args[i])) break;
    }
    return out;
}

/* Concat(A, B, ...) and A + B: a new array, an empty one among them adding nothing. */
static Value arrayConcat(VM *vm, int arg_count, const Value *args) {
    int first = 0;
    long long total = 0;
    for (int i = 0; i < arg_count; i++) {
        if (VALUE_TYPE(args[i]) != TYPE_ARRAY && VALUE_TYPE(args[i]) != TYPE_NIL) {
            runtimeError(vm, "Concat expects arrays of one type.");
            return makeEmptyArray(TYPE_UNKNOWN, NULL);
        }
        if (total == 0 && VALUE_TYPE(args[i]) == TYPE_ARRAY) first = i;
        total += arrayLength(&args[i]);
    }
    if (VALUE_TYPE(args[first]) != TYPE_ARRAY) return makeEmptyArray(TYPE_UNKNOWN, NULL);
    Value out = copyArraySlice(vm, &args[first], 0, LLONG_MAX);
    long long at = arrayLength(&out);
    if (at == total || !resizeDynamicArrayValue(vm, &out, 1, &total)) return out;
    ArrayObj *array = PSCAL_VALUE_PTR(out, ArrayObj);
    for (int i = first + 1; i < arg_count; i++) {
        const long long n = arrayLength(&args[i]);
        const ArrayObj *from = n > 0 ? PSCAL_VALUE_PTR(args[i], ArrayObj) : NULL;
        for (long long k = 0; k < n; k++) {
            Value v = from->is_packed ? makeInt(from->raw[k]) : from->elements[k];
            if (!vmStoreElement(vm, array, (size_t)at++, &v)) return out;
        }
    }
    return out;
}

/* Delete(var S: string; Index, Count: Integer): removes Count characters from
 * S starting at Index. An Index outside S or a Count below 1 changes nothing. */
Value vmBuiltinPascalDelete(VM* vm, int arg_count, Value* args) {
    if (arg_count != 3 || !IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "Delete expects (var string, Integer, Integer).");
        return makeVoid();
    }
    Value *list = pascalArrayVarTarget(&args[0]);
    if (list) {
        arrayDelete(vm, list, AS_INTEGER(args[1]), AS_INTEGER(args[2]));
        return makeVoid();
    }
    Value *target = pascalStringVarTarget(vm, &args[0], "Delete");
    if (!target) return makeVoid();
    long long base = frontendIsZeroBasedStrings() ? 0 : 1;
    long long index = AS_INTEGER(args[1]);
    long long count = AS_INTEGER(args[2]);
    char *s = AS_STRING(*target);
    if (!s || index < base || count < 1) return makeVoid();
    bool unicode = (VALUE_TYPE(*target) == TYPE_UNICODE_STRING);
    size_t begin = 0, end = 0;
    pascalCharSpan(s, unicode, (size_t)(index - base), (size_t)count, &begin, &end);
    if (end > begin) {
        memmove(s + begin, s + end, strlen(s + end) + 1);
    }
    return makeVoid();
}

/* Insert(Source: string; var S: string; Index: Integer): puts Source into S
 * before position Index. Index below 1 inserts at the front, past the end
 * appends; a string[N] keeps its first N characters. */
Value vmBuiltinPascalInsert(VM* vm, int arg_count, Value* args) {
    char srcbuf[5];
    Value *list = (arg_count == 3 && IS_INTLIKE(args[2])) ? pascalArrayVarTarget(&args[1]) : NULL;
    if (list) {
        arrayInsert(vm, &args[0], list, AS_INTEGER(args[2]));
        return makeVoid();
    }
    const char *src = (arg_count == 3) ? valueText(&args[0], srcbuf) : NULL;
    if (!src || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "Insert expects (string, var string, Integer).");
        return makeVoid();
    }
    Value *target = pascalStringVarTarget(vm, &args[1], "Insert");
    if (!target) return makeVoid();
    long long base = frontendIsZeroBasedStrings() ? 0 : 1;
    long long index = AS_INTEGER(args[2]);
    const char *s = AS_STRING(*target) ? AS_STRING(*target) : "";
    bool unicode = (VALUE_TYPE(*target) == TYPE_UNICODE_STRING);
    size_t at = 0, unused = 0;
    pascalCharSpan(s, unicode, index > base ? (size_t)(index - base) : 0, 0, &at, &unused);
    size_t slen = strlen(s), ilen = strlen(src);
    size_t total = slen + ilen;
    int max_len = STRING_MAX_LENGTH(*target);
    if (max_len > 0 && !unicode && total > (size_t)max_len) {
        total = (size_t)max_len;
    }
    /* A string[N]'s buffer is written in place up to N characters by later
     * stores (strncpy pads to N), so it must keep room for N. */
    size_t cap = slen + ilen;
    if (max_len > 0 && (size_t)max_len > cap) cap = (size_t)max_len;
    char *buf = (char *)calloc(cap + 1, 1);
    if (!buf) {
        runtimeError(vm, "Insert: memory allocation failed.");
        return makeVoid();
    }
    memcpy(buf, s, at);
    memcpy(buf + at, src, ilen);
    memcpy(buf + at + ilen, s + at, slen - at);
    buf[total] = '\0';
    free(AS_STRING(*target));
    AS_STRING(*target) = buf;
    return makeVoid();
}

/* Assigned(P): whether a pointer, procedure variable or object reference is
 * not nil. */
Value vmBuiltinPascalAssigned(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Assigned expects 1 argument.");
        return makeBoolean(false);
    }
    switch (VALUE_TYPE(args[0])) {
        case TYPE_NIL:
        case TYPE_VOID:
        case TYPE_UNKNOWN:
            return makeBoolean(false);
        case TYPE_POINTER:
            return makeBoolean(AS_POINTER(args[0]) != NULL);
        default:
            return makeBoolean(true);
    }
}

/* ---- Free Pascal System routines: Frac, Lo, Hi, HexStr, BinStr, RunError,
 * Assert. ---- */

/* Frac(X): the fractional part, with X's sign. */
Value vmBuiltinPascalFrac(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_NUMERIC(args[0])) {
        runtimeError(vm, "Frac expects 1 numeric argument.");
        return makeReal(0.0);
    }
    if (!isRealType(VALUE_TYPE(args[0]))) return makeReal(0.0);
    long double x = AS_REAL(args[0]);
    return makeReal(x - truncl(x));
}

/* The width in bits Lo and Hi split by: half of the argument's own size, as
 * Free Pascal's overloads do (a Byte gives nibbles, a Word bytes, a LongInt
 * words, an Int64 LongWords). */
static int pascalLoHiHalfBits(VarType t) {
    switch (t) {
        case TYPE_INT64: case TYPE_UINT64: return 32;
        case TYPE_INT32: case TYPE_UINT32: return 16;
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_INT8: return 4;
        default: return 8;
    }
}

static Value pascalLoHi(VM* vm, int arg_count, Value* args, bool hi) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, hi ? "Hi expects 1 integer argument." : "Lo expects 1 integer argument.");
        return makeInt(0);
    }
    int bits = pascalLoHiHalfBits(VALUE_TYPE(args[0]));
    unsigned long long v = (unsigned long long)AS_INTEGER(args[0]);
    unsigned long long mask = (1ULL << bits) - 1ULL;
    unsigned long long r = hi ? (v >> bits) & mask : v & mask;
    switch (bits) {
        case 32: return makeUInt32((uint32_t)r);
        case 16: return makeWord((unsigned)r);
        default: return makeByte((unsigned char)r); /* 8 or 4 */
    }
}

Value vmBuiltinPascalLo(VM* vm, int arg_count, Value* args) { return pascalLoHi(vm, arg_count, args, false); }
Value vmBuiltinPascalHi(VM* vm, int arg_count, Value* args) { return pascalLoHi(vm, arg_count, args, true); }

/* HexStr(Value, Digits) and BinStr(Value, Digits): the low Digits digits of
 * Value in base 16 or 2, zero-padded, upper case. */
static Value pascalRadixStr(VM* vm, int arg_count, Value* args, int shift, const char* name) {
    if (arg_count != 2 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "%s expects (integer value, integer digits).", name);
        return makeString("");
    }
    unsigned long long v = (unsigned long long)AS_INTEGER(args[0]);
    long long digits = AS_INTEGER(args[1]);
    if (digits < 0) digits = 0;
    if (digits > 64) digits = 64;
    char buf[65];
    unsigned mask = (1u << shift) - 1u;
    for (long long i = digits - 1; i >= 0; i--) {
        buf[i] = "0123456789ABCDEF"[v & mask];
        v >>= shift;
    }
    buf[digits] = '\0';
    return makeString(buf);
}

Value vmBuiltinPascalHexStr(VM* vm, int arg_count, Value* args) { return pascalRadixStr(vm, arg_count, args, 4, "HexStr"); }
Value vmBuiltinPascalBinStr(VM* vm, int arg_count, Value* args) { return pascalRadixStr(vm, arg_count, args, 1, "BinStr"); }

/* The System unit's bit routines. Each name fixes the width its argument is
 * taken at; the results are Free Pascal's. */
static bool pascalBitArgs(VM* vm, int arg_count, Value* args, int max_args, const char* name) {
    bool ok = arg_count >= 1 && arg_count <= max_args;
    for (int i = 0; ok && i < arg_count; i++) ok = IS_INTLIKE(args[i]);
    if (!ok) {
        runtimeError(vm, max_args == 1 ? "%s expects an integer argument."
                                       : "%s expects an integer and an optional number of bits.", name);
    }
    return ok;
}

static unsigned long long pascalLowBits(Value v, int bits) {
    unsigned long long u = (unsigned long long)AS_INTEGER(v);
    return bits == 64 ? u : u & ((1ULL << bits) - 1ULL);
}

static Value pascalUnsignedOf(int bits, unsigned long long u) {
    switch (bits) {
        case 8: return makeByte((unsigned char)u);
        case 16: return makeWord((unsigned)(u & 0xFFFFu));
        case 32: return makeUInt32((uint32_t)u);
        default: return makeUInt64(u);
    }
}

/* Index of the lowest or highest set bit; 255 when there is none. */
static Value pascalBitScan(VM* vm, int arg_count, Value* args, int bits, bool highest, const char* name) {
    if (!pascalBitArgs(vm, arg_count, args, 1, name)) return makeInt(0);
    unsigned long long u = pascalLowBits(args[0], bits);
    if (u == 0) return makeInt(255);
    return makeInt(highest ? 63 - __builtin_clzll(u) : __builtin_ctzll(u));
}

/* Rol/Ror: one bit, or the number given, modulo the width. */
static Value pascalRotate(VM* vm, int arg_count, Value* args, int bits, bool right, const char* name) {
    if (!pascalBitArgs(vm, arg_count, args, 2, name)) return makeInt(0);
    unsigned long long u = pascalLowBits(args[0], bits);
    unsigned n = (arg_count == 2 ? (unsigned)AS_INTEGER(args[1]) : 1u) & (unsigned)(bits - 1);
    if (n != 0) {
        unsigned left = right ? (unsigned)bits - n : n;
        u = (u << left) | (u >> ((unsigned)bits - left));
        if (bits < 64) u &= (1ULL << bits) - 1ULL;
    }
    return pascalUnsignedOf(bits, u);
}

/* Sar: the arithmetic shift right `shr` is not. */
static Value pascalSar(VM* vm, int arg_count, Value* args, int bits, const char* name) {
    if (!pascalBitArgs(vm, arg_count, args, 2, name)) return makeInt(0);
    unsigned n = (arg_count == 2 ? (unsigned)AS_INTEGER(args[1]) : 1u) & (unsigned)(bits - 1);
    long long v = AS_INTEGER(args[0]);
    switch (bits) {
        case 8: return makeInt8((int8_t)((int8_t)v >> n));
        case 16: return makeInt16((int16_t)((int16_t)v >> n));
        case 32: return makeInt((int32_t)v >> n);
        default: return makeInt64(v >> n);
    }
}

static int pascalIntegerBits(VarType t) {
    switch (t) {
        case TYPE_INT64: case TYPE_UINT64: return 64;
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_INT8: return 8;
        case TYPE_WORD: case TYPE_UINT16: case TYPE_INT16: return 16;
        default: return 32;
    }
}

Value vmBuiltinPascalPopCnt(VM* vm, int arg_count, Value* args) {
    if (!pascalBitArgs(vm, arg_count, args, 1, "PopCnt")) return makeInt(0);
    return makeInt(__builtin_popcountll(pascalLowBits(args[0], pascalIntegerBits(VALUE_TYPE(args[0])))));
}

Value vmBuiltinPascalSwapEndian(VM* vm, int arg_count, Value* args) {
    if (!pascalBitArgs(vm, arg_count, args, 1, "SwapEndian")) return makeInt(0);
    VarType t = VALUE_TYPE(args[0]);
    unsigned long long u = (unsigned long long)AS_INTEGER(args[0]);
    switch (pascalIntegerBits(t)) {
        case 8: return args[0];
        case 16: {
            uint16_t r = __builtin_bswap16((uint16_t)u);
            return t == TYPE_INT16 ? makeInt16((int16_t)r) : makeWord(r);
        }
        case 32: {
            uint32_t r = __builtin_bswap32((uint32_t)u);
            return t == TYPE_UINT32 ? makeUInt32(r) : makeInt((int32_t)r);
        }
        default: {
            uint64_t r = __builtin_bswap64(u);
            return t == TYPE_UINT64 ? makeUInt64(r) : makeInt64((long long)r);
        }
    }
}

Value vmBuiltinPascalBsfByte(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 8, false, "BsfByte"); }
Value vmBuiltinPascalBsfWord(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 16, false, "BsfWord"); }
Value vmBuiltinPascalBsfDWord(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 32, false, "BsfDWord"); }
Value vmBuiltinPascalBsfQWord(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 64, false, "BsfQWord"); }
Value vmBuiltinPascalBsrByte(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 8, true, "BsrByte"); }
Value vmBuiltinPascalBsrWord(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 16, true, "BsrWord"); }
Value vmBuiltinPascalBsrDWord(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 32, true, "BsrDWord"); }
Value vmBuiltinPascalBsrQWord(VM* vm, int arg_count, Value* args) { return pascalBitScan(vm, arg_count, args, 64, true, "BsrQWord"); }
Value vmBuiltinPascalRolByte(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 8, false, "RolByte"); }
Value vmBuiltinPascalRolWord(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 16, false, "RolWord"); }
Value vmBuiltinPascalRolDWord(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 32, false, "RolDWord"); }
Value vmBuiltinPascalRolQWord(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 64, false, "RolQWord"); }
Value vmBuiltinPascalRorByte(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 8, true, "RorByte"); }
Value vmBuiltinPascalRorWord(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 16, true, "RorWord"); }
Value vmBuiltinPascalRorDWord(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 32, true, "RorDWord"); }
Value vmBuiltinPascalRorQWord(VM* vm, int arg_count, Value* args) { return pascalRotate(vm, arg_count, args, 64, true, "RorQWord"); }
Value vmBuiltinPascalSarShortInt(VM* vm, int arg_count, Value* args) { return pascalSar(vm, arg_count, args, 8, "SarShortInt"); }
Value vmBuiltinPascalSarSmallInt(VM* vm, int arg_count, Value* args) { return pascalSar(vm, arg_count, args, 16, "SarSmallInt"); }
Value vmBuiltinPascalSarLongInt(VM* vm, int arg_count, Value* args) { return pascalSar(vm, arg_count, args, 32, "SarLongInt"); }
Value vmBuiltinPascalSarInt64(VM* vm, int arg_count, Value* args) { return pascalSar(vm, arg_count, args, 64, "SarInt64"); }

/* __pas_element_pointer(@a[k], @a): the element's address, holding on to the
 * static array it is in, so the pointer can be indexed (p[i]) and stays good
 * for as long as it is used. The compiler emits it for a written `@a[k]`;
 * a dynamic array's element address has its array already. */
/* The address of a row, for a VAR parameter or a pointer variable (pscalKeepRow). */
Value vmBuiltinPascalRowPointer(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !pscalKeepRow(&args[0])) {
        runtimeError(vm, "VM Error: no memory for the address of an array's row.");
        return makeNil();
    }
    Value given = args[0];
    args[0] = makeNil();
    return given;
}

Value vmBuiltinPascalElementPointer(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "VM Error: '@' expects an element of an array.");
        return makeNil();
    }
    Value result = makeCopyOfValue(&args[0]);
    PointerObj *po = PSCAL_VALUE_PTR(result, PointerObj);
    const Value *cell = VALUE_TYPE(args[1]) == TYPE_POINTER ? (const Value *)AS_POINTER(args[1]) : NULL;
    if (!po || po->retained_array || !po->address || !cell || VALUE_TYPE(*cell) != TYPE_ARRAY) return result;
    ArrayObj *a = PSCAL_VALUE_PTR(*cell, ArrayObj);
    if (!a || a->is_dynamic || a->view_of || !a->elements || !a->lower_bounds || !a->upper_bounds) {
        return result;
    }
    long long total = 1;
    for (int d = 0; d < a->dimensions; d++) {
        long long span = (long long)a->upper_bounds[d] - a->lower_bounds[d] + 1;
        total *= span > 0 ? span : 0;
    }
    const char *at = (const char *)po->address;
    const char *first = a->is_packed ? (const char *)a->raw : (const char *)a->elements;
    /* Up to and including just past the last element (@a[High(a)+1]). */
    if (at >= first && at <= first + (size_t)total * (a->is_packed ? 1 : sizeof(Value))) {
        pscalPointerRetainArray(a);
        po->retained_array = a;
    }
    return result;
}

/* Set by a program that takes the address of an array element or a record
 * field, with @ or as a var argument (__pas_interior_refs, which the compiler
 * emits at the program's start), or of a struct's field in CLike. */
static _Atomic bool s_pascalInteriorRefs = false;

Value vmBuiltinPascalInteriorRefs(VM* vm, int arg_count, Value* args) {
    (void)vm; (void)arg_count; (void)args;
    atomic_store(&s_pascalInteriorRefs, true);
    return makeVoid();
}

/* Free Pascal's PChar: a pointer to a character, read as the run of
 * characters from there to the first #0. In PSCAL it points either into a
 * string's bytes (PChar(s), a literal assigned to a PChar; the pointer pins
 * the string, so writes through it change s, as in fpc) or at an element of
 * an array of Char (p := @a[0], p := a). A view of one of the two: */
typedef struct {
    StringObj* str;    /* the string, or NULL */
    Value* cells;      /* the array's element cells (or the one Char cell) */
    long long pos;     /* where the pointer is: byte or element index */
    long long limit;   /* string length, or element count */
} PascalPCharView;

static bool pascalPCharOpen(const Value* p, PascalPCharView* view) {
    memset(view, 0, sizeof(*view));
    if (p && VALUE_TYPE(*p) == TYPE_ARRAY) {
        /* An array of Char where a PChar is wanted: its first element. */
        ArrayObj* a = PSCAL_VALUE_PTR(*p, ArrayObj);
        if (!a || a->is_packed || !a->elements || a->dimensions != 1 || !a->lower_bounds ||
            !a->upper_bounds || a->element_type != TYPE_CHAR) {
            return false;
        }
        long long total = (long long)a->upper_bounds[0] - a->lower_bounds[0] + 1;
        view->cells = a->elements;
        view->limit = total > 0 ? total : 0;
        return true;
    }
    if (!p || VALUE_TYPE(*p) != TYPE_POINTER) return false;
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    if (!po || !po->address) return false;
    if (po->base_type_node == STRING_CHAR_PTR_SENTINEL) {
        if (!po->retained_string || po->string_index_is_codepoint) return false;
        view->str = po->retained_string;
        view->pos = (long long)(ptrdiff_t)po->string_index;   /* may be before the string */
        view->limit = view->str->buffer ? (long long)strlen(view->str->buffer) : 0;
        return true;
    }
    if (isPointerSentinel(po->base_type_node)) return false;
    ArrayObj* a = po->retained_array;
    if (a && !a->is_packed && a->elements && a->dimensions >= 1 && a->lower_bounds && a->upper_bounds &&
        a->element_type == TYPE_CHAR) {
        long long total = 1; /* The rows of a table follow each other */
        for (int d = 0; d < a->dimensions && total > 0; d++) total *= (long long)a->upper_bounds[d] - a->lower_bounds[d] + 1;
        Value* at = po->address;
        if (total < 0 || at < a->elements || at > a->elements + (total > a->kept_to ? total : a->kept_to)) return false;
        view->cells = a->elements;
        view->pos = (long long)(at - a->elements);
        view->limit = total;
        return true;
    }
    if (!a && VALUE_TYPE(*po->address) == TYPE_CHAR) {
        view->cells = po->address;
        view->limit = 1;
        return true;
    }
    return false;
}

/* The character i places on from the pointer; the #0 after a string's
 * last character reads as #0. False past the end. */
static bool pascalPCharGet(const PascalPCharView* v, long long i, unsigned char* out) {
    long long at = v->pos + i;
    if (at < 0) return false;
    if (v->str) {
        if (at > v->limit) return false;
        *out = at < v->limit ? (unsigned char)v->str->buffer[at] : 0;
        return true;
    }
    if (at >= v->limit) return false;
    *out = (unsigned char)AS_CHAR(v->cells[at]);
    return true;
}

static bool pascalPCharSet(const PascalPCharView* v, long long i, unsigned char c) {
    long long at = v->pos + i;
    if (at < 0) return false;
    if (v->str) {
        if (at == v->limit) return c == 0;   /* the terminator stays #0 */
        if (at > v->limit) return false;
        v->str->buffer[at] = (char)c;
        return true;
    }
    if (at >= v->limit) return false;
    SET_INT_VALUE(&v->cells[at], c);
    return true;
}

/* The characters from a PChar to its #0 (or the end of its array), as a
 * malloc'd string; "" for nil. NULL, with an error raised, for a pointer
 * that is not a PChar. */
char* pascalPCharToCString(VM* vm, const Value* p) {
    if (p && (VALUE_TYPE(*p) == TYPE_NIL ||
              (VALUE_TYPE(*p) == TYPE_POINTER && !AS_POINTER(*p)))) {
        return strdup("");
    }
    PascalPCharView v;
    if (!pascalPCharOpen(p, &v)) {
        runtimeError(vm, "Runtime Error: this pointer is not a PChar: it points neither into a string nor into an array of Char.");
        return NULL;
    }
    if (v.str && (v.pos < 0 || v.pos > v.limit)) {
        runtimeError(vm, "Runtime Error: PChar position %lld is outside its string (%lld characters and the #0 after them).",
                     v.pos, v.limit);
        return NULL;
    }
    long long n = 0;
    unsigned char c;
    while (pascalPCharGet(&v, n, &c) && c != 0) n++;
    char* out = (char*)malloc((size_t)n + 1);
    if (!out) return NULL;
    for (long long i = 0; i < n; i++) {
        pascalPCharGet(&v, i, &c);
        out[i] = (char)c;
    }
    out[n] = '\0';
    return out;
}

bool pascalValueIsPChar(const Value* p) {
    PascalPCharView v;
    return pascalPCharOpen(p, &v);
}

/* __pas_pchar_to_string(p): a PChar's characters as a string (StrPas). */
Value vmBuiltinPascalPCharToString(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "StrPas expects 1 argument.");
        return makeString("");
    }
    if (isPascalStringType(VALUE_TYPE(args[0]))) return makeCopyOfValue(&args[0]);
    char* text = pascalPCharToCString(vm, &args[0]);
    if (!text) return makeString("");
    Value r = makeString(text);
    free(text);
    return r;
}

/* __pas_to_pchar(x, fresh): PChar(x). A string gives a pointer to its first
 * character, sharing the string (fresh: a literal, which gets its own copy
 * so a write through the pointer cannot change the program's constant); an
 * array of Char gives a pointer to its first element; a pointer is kept.
 * CLike's char* is made with it too, and its `str` is a UnicodeString, whose
 * bytes are always copied: a char* counts bytes. */
Value vmBuiltinPascalToPChar(VM* vm, int arg_count, Value* args) {
    if (arg_count < 1) {
        runtimeError(vm, "PChar expects 1 argument.");
        return makeNil();
    }
    Value* x = &args[0];
    bool fresh = arg_count > 1 && IS_INTLIKE(args[1]) && AS_INTEGER(args[1]) != 0;
    if (VALUE_TYPE(*x) == TYPE_POINTER && AS_POINTER(*x) && PTR_BASE_TYPE_NODE(*x) != STRING_CHAR_PTR_SENTINEL &&
        VALUE_TYPE(*(Value*)AS_POINTER(*x)) == TYPE_ARRAY) {
        x = (Value*)AS_POINTER(*x);   /* PChar(@a) / an array passed by address */
    }
    if (VALUE_TYPE(*x) == TYPE_NIL || VALUE_TYPE(*x) == TYPE_POINTER) return makeCopyOfValue(x);
    if (VALUE_TYPE(*x) == TYPE_CHAR) {
        char one[2] = { (char)AS_CHAR(*x), 0 };
        Value s = makeString(one);
        Value r = makeStringObjCharPointer(PSCAL_VALUE_PTR(s, StringObj), 0);
        freeValue(&s);
        return r;
    }
    if (VALUE_TYPE(*x) == TYPE_STRING || (VALUE_TYPE(*x) == TYPE_UNICODE_STRING && frontendIsClike())) {
        StringObj* so = PSCAL_VALUE_PTR(*x, StringObj);
        if (fresh || VALUE_TYPE(*x) != TYPE_STRING || !so || !so->buffer) {
            Value s = makeString(AS_STRING(*x) ? AS_STRING(*x) : "");
            Value r = makeStringObjCharPointer(PSCAL_VALUE_PTR(s, StringObj), 0);
            freeValue(&s);
            return r;
        }
        return makeStringObjCharPointer(so, 0);
    }
    if (VALUE_TYPE(*x) == TYPE_ARRAY) {
        ArrayObj* a = PSCAL_VALUE_PTR(*x, ArrayObj);
        if (a && !a->is_packed && a->elements && a->dimensions == 1 && a->element_type == TYPE_CHAR) {
            pscalPointerRetainArray(a);
            AST* charType = lookupType("char");
            return makeRetainedArrayElementPointer(a->elements, charType, a);
        }
    }
    runtimeError(vm, "Runtime Error: PChar needs a string, an array of Char or a pointer, got %s.",
                 varTypeToString(VALUE_TYPE(*x)));
    return makeNil();
}

/* Free Pascal's C-string routines (units Strings and SysUtils) on PChars. */
static bool pascalPCharArg(VM* vm, const Value* p, PascalPCharView* v, const char* who) {
    if (pascalPCharOpen(p, v)) return true;
    /* A string literal (or a Char) for a PChar parameter, as Free Pascal
     * converts a constant: a pointer to a copy of its text, in place of the
     * argument, which the VM frees after the call. */
    if (p && (VALUE_TYPE(*p) == TYPE_STRING || VALUE_TYPE(*p) == TYPE_CHAR)) {
        Value conv[2] = { *p, makeInt(1) };
        Value ptr = vmBuiltinPascalToPChar(vm, 2, conv);
        if (VALUE_TYPE(ptr) == TYPE_POINTER) {
            Value* slot = (Value*)p;
            freeValue(slot);
            *slot = ptr;
            if (pascalPCharOpen(p, v)) return true;
        } else {
            freeValue(&ptr);
        }
    }
    if (p && (VALUE_TYPE(*p) == TYPE_NIL || (VALUE_TYPE(*p) == TYPE_POINTER && !AS_POINTER(*p)))) {
        runtimeError(vm, "Runtime Error: %s was given a nil PChar.", who);
    } else {
        runtimeError(vm, "Runtime Error: %s needs a PChar (a pointer into a string or an array of Char).", who);
    }
    return false;
}

static long long pascalPCharLength(const PascalPCharView* v) {
    long long n = 0;
    unsigned char c;
    while (pascalPCharGet(v, n, &c) && c != 0) n++;
    return n;
}

/* StrLen(p): characters before the #0; 0 for nil. */
Value vmBuiltinPascalStrLen(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "StrLen expects 1 argument."); return makeInt64(0); }
    if (VALUE_TYPE(args[0]) == TYPE_NIL || (VALUE_TYPE(args[0]) == TYPE_POINTER && !AS_POINTER(args[0])))
        return makeInt64(0);
    if (isPascalStringType(VALUE_TYPE(args[0])))
        return makeInt64(AS_STRING(args[0]) ? (long long)strlen(AS_STRING(args[0])) : 0);
    PascalPCharView v;
    if (!pascalPCharArg(vm, &args[0], &v, "StrLen")) return makeInt64(0);
    return makeInt64(pascalPCharLength(&v));
}

/* Writes `n` characters of `src` (and a #0) at dest; false if dest runs out. */
static bool pascalPCharWrite(VM* vm, const PascalPCharView* d, long long at, const char* src, long long n, const char* who) {
    for (long long i = 0; i < n; i++) {
        if (!pascalPCharSet(d, at + i, (unsigned char)src[i])) {
            runtimeError(vm, "Runtime Error: %s writes past the end of its destination (%lld characters).", who, d->limit - d->pos);
            return false;
        }
    }
    if (!pascalPCharSet(d, at + n, 0)) {
        runtimeError(vm, "Runtime Error: %s has no room for the #0 after %lld characters.", who, at + n);
        return false;
    }
    return true;
}

static char* pascalPCharSourceText(VM* vm, const Value* src) {
    if (isPascalStringType(VALUE_TYPE(*src))) return strdup(AS_STRING(*src) ? AS_STRING(*src) : "");
    if (VALUE_TYPE(*src) == TYPE_CHAR) { char one[2] = { (char)AS_CHAR(*src), 0 }; return strdup(one); }
    return pascalPCharToCString(vm, src);
}

/* StrCopy(dest, src) / StrPCopy(dest, s) / StrLCopy(dest, src, n) /
 * StrPLCopy(dest, s, n): src's characters and a #0 into dest; dest back. */
static Value pascalStrCopyCommon(VM* vm, int arg_count, Value* args, bool limited, const char* who) {
    if (arg_count != (limited ? 3 : 2)) {
        runtimeError(vm, "%s expects %d arguments.", who, limited ? 3 : 2);
        return makeNil();
    }
    Value dest = makeNil();
    PascalPCharView d;
    Value destPtr = vmBuiltinPascalToPChar(vm, 1, &args[0]);
    if (!pascalPCharArg(vm, &destPtr, &d, who)) { freeValue(&destPtr); return makeNil(); }
    char* text = pascalPCharSourceText(vm, &args[1]);
    if (!text) { freeValue(&destPtr); return makeNil(); }
    long long n = (long long)strlen(text);
    if (limited && IS_INTLIKE(args[2]) && AS_INTEGER(args[2]) < n) n = AS_INTEGER(args[2]) < 0 ? 0 : AS_INTEGER(args[2]);
    bool ok = pascalPCharWrite(vm, &d, 0, text, n, who);
    free(text);
    if (!ok) { freeValue(&destPtr); return makeNil(); }
    dest = destPtr;
    return dest;
}
Value vmBuiltinPascalStrCopy(VM* vm, int arg_count, Value* args) { return pascalStrCopyCommon(vm, arg_count, args, false, "StrCopy"); }
Value vmBuiltinPascalStrPCopy(VM* vm, int arg_count, Value* args) { return pascalStrCopyCommon(vm, arg_count, args, false, "StrPCopy"); }
Value vmBuiltinPascalStrLCopy(VM* vm, int arg_count, Value* args) { return pascalStrCopyCommon(vm, arg_count, args, true, "StrLCopy"); }

/* StrCat(dest, src): src after dest's characters; dest back. */
Value vmBuiltinPascalStrCat(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) { runtimeError(vm, "StrCat expects 2 arguments."); return makeNil(); }
    Value destPtr = vmBuiltinPascalToPChar(vm, 1, &args[0]);
    PascalPCharView d;
    if (!pascalPCharArg(vm, &destPtr, &d, "StrCat")) { freeValue(&destPtr); return makeNil(); }
    char* text = pascalPCharSourceText(vm, &args[1]);
    if (!text) { freeValue(&destPtr); return makeNil(); }
    bool ok = pascalPCharWrite(vm, &d, pascalPCharLength(&d), text, (long long)strlen(text), "StrCat");
    free(text);
    if (!ok) { freeValue(&destPtr); return makeNil(); }
    return destPtr;
}

static int pascalPCharCompare(VM* vm, int arg_count, Value* args, bool nocase, bool limited, const char* who) {
    if (arg_count != (limited ? 3 : 2)) { runtimeError(vm, "%s expects %d arguments.", who, limited ? 3 : 2); return 0; }
    char* a = pascalPCharSourceText(vm, &args[0]);
    char* b = a ? pascalPCharSourceText(vm, &args[1]) : NULL;
    if (!a || !b) { free(a); free(b); return 0; }
    long long limit = limited && IS_INTLIKE(args[2]) ? AS_INTEGER(args[2]) : -1;
    int r = 0;
    for (long long i = 0; limit < 0 || i < limit; i++) {
        unsigned char ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        if (nocase) { ca = (unsigned char)toupper(ca); cb = (unsigned char)toupper(cb); }
        if (ca != cb) { r = (int)ca - (int)cb; break; }
        if (ca == 0) break;
    }
    free(a); free(b);
    return r;
}
Value vmBuiltinPascalStrComp(VM* vm, int n, Value* a) { return makeInt(pascalPCharCompare(vm, n, a, false, false, "StrComp")); }
Value vmBuiltinPascalStrIComp(VM* vm, int n, Value* a) { return makeInt(pascalPCharCompare(vm, n, a, true, false, "StrIComp")); }
Value vmBuiltinPascalStrLComp(VM* vm, int n, Value* a) { return makeInt(pascalPCharCompare(vm, n, a, false, true, "StrLComp")); }
Value vmBuiltinPascalStrLIComp(VM* vm, int n, Value* a) { return makeInt(pascalPCharCompare(vm, n, a, true, true, "StrLIComp")); }

/* A PChar `k` characters on from p (StrEnd, StrScan, StrPos). */
static Value pascalPCharAt(VM* vm, const Value* p, long long k) {
    Value base = vmBuiltinPascalToPChar(vm, 1, (Value*)p);
    PointerObj* po = VALUE_TYPE(base) == TYPE_POINTER ? PSCAL_VALUE_PTR(base, PointerObj) : NULL;
    if (!po) return base;
    if (po->base_type_node == STRING_CHAR_PTR_SENTINEL && po->retained_string) {
        Value r = makeStringObjCharPointer(po->retained_string, po->string_index + (size_t)k);
        freeValue(&base);
        return r;
    }
    po->address += k;
    return base;
}

Value vmBuiltinPascalStrEnd(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "StrEnd expects 1 argument."); return makeNil(); }
    PascalPCharView v;
    if (!pascalPCharArg(vm, &args[0], &v, "StrEnd")) return makeNil();
    long long n = pascalPCharLength(&v);
    if (!v.str && v.pos + n >= v.limit) {
        runtimeError(vm, "Runtime Error: StrEnd: the array of Char has no #0.");
        return makeNil();
    }
    return pascalPCharAt(vm, &args[0], n);
}

/* StrScan(p, c): the first c in p, or nil (c = #0 finds the #0). */
Value vmBuiltinPascalStrScan(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) { runtimeError(vm, "StrScan expects 2 arguments."); return makeNil(); }
    PascalPCharView v;
    if (!pascalPCharArg(vm, &args[0], &v, "StrScan")) return makeNil();
    unsigned char want = (unsigned char)(VALUE_TYPE(args[1]) == TYPE_CHAR ? AS_CHAR(args[1]) : AS_INTEGER(args[1]));
    unsigned char c;
    for (long long i = 0; pascalPCharGet(&v, i, &c); i++) {
        if (c == want) return pascalPCharAt(vm, &args[0], i);
        if (c == 0) break;
    }
    return makeNil();
}

/* StrPos(p, sub): where sub first starts in p, or nil. */
Value vmBuiltinPascalStrPos(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) { runtimeError(vm, "StrPos expects 2 arguments."); return makeNil(); }
    PascalPCharView v;
    if (!pascalPCharArg(vm, &args[0], &v, "StrPos")) return makeNil();
    char* hay = pascalPCharToCString(vm, &args[0]);
    char* needle = hay ? pascalPCharSourceText(vm, &args[1]) : NULL;
    if (!hay || !needle) { free(hay); free(needle); return makeNil(); }
    char* at = strstr(hay, needle);
    long long k = at ? (long long)(at - hay) : -1;
    free(hay); free(needle);
    return k < 0 ? makeNil() : pascalPCharAt(vm, &args[0], k);
}

/* StrUpper(p) / StrLower(p): in place; p back. */
static Value pascalPCharCase(VM* vm, int arg_count, Value* args, bool upper, const char* who) {
    if (arg_count != 1) { runtimeError(vm, "%s expects 1 argument.", who); return makeNil(); }
    PascalPCharView v;
    if (!pascalPCharArg(vm, &args[0], &v, who)) return makeNil();
    unsigned char c;
    for (long long i = 0; pascalPCharGet(&v, i, &c) && c != 0; i++) {
        pascalPCharSet(&v, i, (unsigned char)(upper ? toupper(c) : tolower(c)));
    }
    return makeCopyOfValue(&args[0]);
}
Value vmBuiltinPascalStrUpper(VM* vm, int n, Value* a) { return pascalPCharCase(vm, n, a, true, "StrUpper"); }
Value vmBuiltinPascalStrLower(VM* vm, int n, Value* a) { return pascalPCharCase(vm, n, a, false, "StrLower"); }

/* StrNew(p): a new PChar holding a copy of p's characters (nil for an empty
 * one, as in fpc); StrAlloc(n): room for n characters, all #0; StrDispose:
 * nothing to do, the string goes when no pointer holds it. */
Value vmBuiltinPascalStrNew(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "StrNew expects 1 argument."); return makeNil(); }
    char* text = pascalPCharSourceText(vm, &args[0]);
    if (!text) return makeNil();
    if (!text[0]) { free(text); return makeNil(); }
    Value s = makeString(text);
    free(text);
    Value r = makeStringObjCharPointer(PSCAL_VALUE_PTR(s, StringObj), 0);
    freeValue(&s);
    return r;
}

Value vmBuiltinPascalStrAlloc(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0]) || AS_INTEGER(args[0]) < 0) {
        runtimeError(vm, "StrAlloc expects a size.");
        return makeNil();
    }
    long long n = AS_INTEGER(args[0]);
    Value arr = makeArrayND(1, (int[]){0}, (int[]){(int)(n > 0 ? n - 1 : 0)}, TYPE_CHAR, lookupType("char"));
    ArrayObj* a = PSCAL_VALUE_PTR(arr, ArrayObj);
    for (long long i = 0; a && i < (n > 0 ? n : 1); i++) SET_INT_VALUE(&a->elements[i], 0);
    Value r = vmBuiltinPascalToPChar(vm, 1, &arr);
    freeValue(&arr);
    return r;
}

Value vmBuiltinPascalStrDispose(VM* vm, int arg_count, Value* args) {
    (void)vm; (void)arg_count; (void)args;
    return makeVoid();
}

/* Emitted at the start of a program compiled with {$Q+} / {$OVERFLOWCHECKS
 * ON}: integer overflow is a runtime error instead of wrapping. */
Value vmBuiltinPascalOverflowChecks(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    if (vm) vm->pascal_overflow_checks = true;
    return makeVoid();
}

/* Emitted just before the element address of a written @a[i]: Free Pascal
 * lets i be one past a's last element (p := @a[High(a)+1], then p[-k]).
 * The element address that follows consumes it. */
Value vmBuiltinPascalAddrOnePast(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    if (vm) vm->pascal_addr_one_past = true;
    return makeVoid();
}

/* __pas_value_array(a): a static array or a record passed by value. It is
 * normally shared with the argument until one of the two is written by its
 * name, which gives the parameter storage of its own (vmOwnSharedCell). A write
 * through an address inside the variable (@a[k], or a var parameter bound to
 * a[k]) does not look at who shares it, and the parameter would change as well.
 * So where a program takes such addresses the parameter is a copy at once. */
Value vmBuiltinPascalValueArray(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "VM Error: a by-value array or record expects 1 argument.");
        return makeNil();
    }
    ObjHeader *shared = NULL;
    if (VALUE_TYPE(args[0]) == TYPE_ARRAY) {
        ArrayObj *a = PSCAL_VALUE_PTR(args[0], ArrayObj);
        if (a && !a->is_dynamic && !a->view_of && atomic_load_explicit(&a->pins, memory_order_acquire) == 0) {
            shared = &a->header;
        }
    } else if (VALUE_TYPE(args[0]) == TYPE_RECORD) {
        RecordObj *r = PSCAL_VALUE_PTR(args[0], RecordObj);
        if (r) shared = &r->header;
    }
    // (What nobody else holds, a function's result, is the parameter's own.)
    if (shared && (!atomic_load_explicit(&s_pascalInteriorRefs, memory_order_relaxed) ||
                   atomic_load_explicit(&shared->refcount, memory_order_acquire) == 1)) {
        Value same = args[0];
        pscalObjRetain(shared);
        return same;
    }
    return makeCopyOfValue(&args[0]);
}

/* Pointer(x): a pointer as it is, or one that carries an integer
 * (vmIntegerAddress): UInt32(Pointer(i)) is i again, and using it as an
 * address is an error. */
Value vmBuiltinPascalToPointer(VM* vm, int arg_count, Value* args) {
    if (arg_count == 1) {
        if (VALUE_TYPE(args[0]) == TYPE_POINTER) return makeCopyOfValue(&args[0]);
        if (VALUE_TYPE(args[0]) == TYPE_NIL) return makePointer(NULL, NULL);
        if (IS_INTLIKE(args[0])) {
            unsigned long long n = (unsigned long long)AS_INTEGER(args[0]);
            Value *address = vmIntegerAddress(n);
            if (n != 0 && !address) runtimeError(vm, "Pointer: out of memory.");
            return makePointer(address, NULL);
        }
    }
    runtimeError(vm, "Pointer(x) converts a pointer or an integer, not %s.",
                 arg_count == 1 ? varTypeToString(VALUE_TYPE(args[0])) : "this");
    return makeNil();
}

/* PtrUInt(p): the integer a pointer carries, or its address. */
Value vmBuiltinPascalPointerValue(VM* vm, int arg_count, Value* args) {
    if (arg_count == 1) {
        if (VALUE_TYPE(args[0]) == TYPE_NIL) return makeUInt64(0);
        if (IS_INTLIKE(args[0])) return makeUInt64((unsigned long long)AS_INTEGER(args[0]));
        if (VALUE_TYPE(args[0]) == TYPE_POINTER) {
            unsigned long long n = 0;
            const void *address = AS_POINTER(args[0]);
            if (vmAddressIsInteger(address, &n)) return makeUInt64(n);
            /* A PChar into an array of Char (StrAlloc's buffer, a
             * char array): one VM cell holds each character, so the address
             * is the array's plus the character's index, and two such
             * addresses differ by characters, as Free Pascal's bytes do. */
            PascalPCharView v;
            if (address && pascalPCharOpen(&args[0], &v) && !v.str && v.cells) {
                return makeUInt64((unsigned long long)(uintptr_t)v.cells + (unsigned long long)v.pos);
            }
            return makeUInt64((unsigned long long)(uintptr_t)address);
        }
    }
    runtimeError(vm, "An integer cast of a pointer expects a pointer, got %s.",
                 arg_count == 1 ? varTypeToString(VALUE_TYPE(args[0])) : "nothing");
    return makeUInt64(0);
}

Value vmBuiltinPascalGetCurrentThreadId(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) runtimeError(vm, "GetCurrentThreadId takes no arguments.");
    return makeUInt64(vm ? (unsigned long long)vm->threadId : 0);
}

Value vmBuiltinPascalThreadSwitch(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) runtimeError(vm, "ThreadSwitch takes no arguments.");
    sched_yield();
    return makeVoid();
}

/* WaitForThreadTerminate(id, timeout): waits for the thread and gives its
 * function's result. The timeout is not used, as in Free Pascal on Unix. */
Value vmBuiltinPascalWaitForThreadTerminate(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "WaitForThreadTerminate expects (thread id, timeout in milliseconds).");
        return makeUInt32(0);
    }
    int id = (int)AS_INTEGER(args[0]);
    bool status = true, haveStatus = false;
    if (!vmJoinThreadByIdWithStatus(vm, id, &status, &haveStatus)) {
        VM *pool = vm->threadOwner ? vm->threadOwner : vm;
        if (!(pool->abort_requested || pool->exit_requested || vm->abort_requested || vm->exit_requested)) {
            runtimeError(vm, "WaitForThreadTerminate received invalid thread id %d.", id);
        }
        return makeUInt32(0);
    }
    Value result = makeNil();
    unsigned long long code = 0;
    if (vmThreadTakeResult(vm->threadOwner ? vm->threadOwner : vm, id, &result, true, &status, false) &&
        IS_INTLIKE(result)) {
        code = (unsigned long long)AS_INTEGER(result);
    }
    freeValue(&result);
    return makeUInt32((uint32_t)code);
}

/* CloseThread(id): a finished thread's slot is reused without it. */
Value vmBuiltinPascalCloseThread(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) runtimeError(vm, "CloseThread expects a thread id.");
    return makeUInt32(0);
}

/* The Interlocked routines: one atomic step on an integer variable's cell,
 * wrapping at the variable's own width. */
typedef enum { PAS_ATOMIC_ADD, PAS_ATOMIC_SET, PAS_ATOMIC_COMPARE } PascalAtomicOp;

static Value pascalInterlocked(VM* vm, int arg_count, Value* args, int expected, PascalAtomicOp op,
                               long long operand, bool give_new, const char* name) {
    Value *cell = (arg_count >= 1 && VALUE_TYPE(args[0]) == TYPE_POINTER) ? (Value *)AS_POINTER(args[0]) : NULL;
    bool ok = arg_count == expected && cell && PTR_BASE_TYPE_NODE(args[0]) != BYTE_ARRAY_PTR_SENTINEL &&
              PTR_BASE_TYPE_NODE(args[0]) != STRING_CHAR_PTR_SENTINEL;
    for (int i = 1; ok && i < arg_count; i++) ok = IS_INTLIKE(args[i]);
    if (!ok || !IS_INTLIKE(*cell)) {
        runtimeError(vm, "%s expects an integer variable%s.", name, expected > 1 ? " and integer values" : "");
        return makeInt(0);
    }
    Value before = makeInt(0);
    SET_VALUE_TYPE(&before, VALUE_TYPE(*cell));
    before.bits = __atomic_load_n(&cell->bits, __ATOMIC_SEQ_CST);
    for (;;) {
        Value after = before;
        if (op == PAS_ATOMIC_COMPARE) {
            Value comparand = before;
            SET_INT_VALUE(&comparand, AS_INTEGER(args[2]));
            if (comparand.bits != before.bits) return before;
            SET_INT_VALUE(&after, AS_INTEGER(args[1]));
        } else if (op == PAS_ATOMIC_SET) {
            SET_INT_VALUE(&after, operand);
        } else {
            SET_INT_VALUE(&after, (long long)((unsigned long long)AS_INTEGER(before) + (unsigned long long)operand));
        }
        if (__atomic_compare_exchange_n(&cell->bits, &before.bits, after.bits, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            return give_new ? after : before;
        }
    }
}

static long long pascalAtomicOperand(int arg_count, Value* args) {
    return (arg_count >= 2 && IS_INTLIKE(args[1])) ? AS_INTEGER(args[1]) : 0;
}

Value vmBuiltinPascalInterlockedIncrement(VM* vm, int arg_count, Value* args) {
    return pascalInterlocked(vm, arg_count, args, 1, PAS_ATOMIC_ADD, 1, true, "InterlockedIncrement");
}

Value vmBuiltinPascalInterlockedDecrement(VM* vm, int arg_count, Value* args) {
    return pascalInterlocked(vm, arg_count, args, 1, PAS_ATOMIC_ADD, -1, true, "InterlockedDecrement");
}

Value vmBuiltinPascalInterlockedExchange(VM* vm, int arg_count, Value* args) {
    return pascalInterlocked(vm, arg_count, args, 2, PAS_ATOMIC_SET, pascalAtomicOperand(arg_count, args), false,
                             "InterlockedExchange");
}

Value vmBuiltinPascalInterlockedExchangeAdd(VM* vm, int arg_count, Value* args) {
    return pascalInterlocked(vm, arg_count, args, 2, PAS_ATOMIC_ADD, pascalAtomicOperand(arg_count, args), false,
                             "InterlockedExchangeAdd");
}

Value vmBuiltinPascalInterlockedCompareExchange(VM* vm, int arg_count, Value* args) {
    return pascalInterlocked(vm, arg_count, args, 3, PAS_ATOMIC_COMPARE, 0, false, "InterlockedCompareExchange");
}

static int pascalCurrentLine(VM* vm) {
    if (vm && vm->chunk && vm->lastInstruction && vm->chunk->code && vm->chunk->lines &&
        vm->lastInstruction >= vm->chunk->code) {
        size_t off = (size_t)(vm->lastInstruction - vm->chunk->code);
        if (off < (size_t)vm->chunk->count) return vm->chunk->lines[off];
    }
    return 0;
}

/* Where the program is: "line 5", in a unit "line 5 of ua.pas". */
static const char* pascalPlace(VM* vm, char* place, size_t size) {
    int line = pascalCurrentLine(vm);
    const char* path = line > 0 ? bytecodeFileAt(vm->chunk, (size_t)(vm->lastInstruction - vm->chunk->code)) : NULL;
    const char* slash = path ? strrchr(path, '/') : NULL;
    if (path && path != vm->chunk->source_path) snprintf(place, size, "line %d of %s", line, slash ? slash + 1 : path);
    else snprintf(place, size, "line %d", line);
    return place;
}

/* Ends the program as Halt(code) does. */
static void pascalEndProgram(VM* vm, int code) {
    fflush(stdout);
    Value status = makeInt(code);
    vmBuiltinHalt(vm, 1, &status);
}

/* An exception no try takes, in a program using SysUtils (or one it
 * raised): reported as Free Pascal reports it, on standard error, and the
 * program ends with 217. Where it returns (vmHaltRun), nothing more of the
 * program runs. */
void vmPascalUnhandledException(VM* vm, const char* className, const char* message) {
    if (vmFailedAtItsEnd(vm)) {
        return;
    }
    fflush(stdout);
    char place[PATH_MAX];
    fprintf(stderr, "An unhandled exception occurred (%s):\n%s: %s\n", pascalPlace(vm, place, sizeof(place)),
            className && *className ? className : "Exception", message ? message : "");
    fflush(stderr);
    pascalEndProgram(vm, 217);
}

/* __pas_sysutils_on, at the start of a program that uses SysUtils: from
 * here its runtime errors are exceptions (vmPascalUsesSysUtils). */
Value vmBuiltinPascalSysUtilsOn(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    if (vm) vm->pas_sysutils = true;
    return makeVoid();
}

/* __pas_ansi_index, just before a string index under {$R+}{$H+}: the VM
 * checks that index as an AnsiString's, 1..Length. */
Value vmBuiltinPascalAnsiIndex(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    if (vm) vm->pas_strict_string_index = true;
    return makeVoid();
}

static const char* pascalIoErrorText(int code);
/* E.ErrorCode in a handler: an EInOutError's I/O error number, from its
 * message (__pas_exc_errorcode(class, message)); 0 for any other. */
Value vmBuiltinPascalExcErrorCode(VM* vm, int arg_count, Value* args) {
    (void)vm;
    if (arg_count != 2 || !isPascalStringType(VALUE_TYPE(args[0])) || !isPascalStringType(VALUE_TYPE(args[1])))
        return makeInt(0);
    const char* klass = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";
    const char* msg = AS_STRING(args[1]) ? AS_STRING(args[1]) : "";
    if (strcasecmp(klass, "EInOutError") != 0) return makeInt(0);
    for (int code = 1; code < 256; code++) {
        const char* text = pascalIoErrorText(code);
        if (text && strcmp(text, msg) == 0) return makeInt(code);
    }
    int code = 0;
    if (sscanf(msg, "I/O error %d", &code) == 1) return makeInt(code);
    return makeInt(0);
}

/* RunError(Code): ends the program with Free Pascal's message on standard
 * error and Code (0 means 0) as the exit status. */
Value vmBuiltinPascalRunError(VM* vm, int arg_count, Value* args) {
    long long code = 0;
    if (arg_count == 1 && IS_INTLIKE(args[0])) {
        code = AS_INTEGER(args[0]);
    } else if (arg_count != 0) {
        runtimeError(vm, "RunError expects 0 or 1 integer argument.");
        return makeVoid();
    }
    fflush(stdout);
    char place[PATH_MAX];
    fprintf(stderr, "Runtime error %lld (%s)\n", code, pascalPlace(vm, place, sizeof(place)));
    pascalEndProgram(vm, (int)(code & 0xFF));
    return makeVoid();
}

/* Assert(Condition [, Message]): a false condition ends the program with
 * the message (or "Assertion failed") and its line on standard error, and
 * exit status 227, Free Pascal's runtime error for a failed assertion. */
Value vmBuiltinPascalAssert(VM* vm, int arg_count, Value* args) {
    /* CLike's comparisons are integers, as in C: nonzero holds. */
    if (arg_count < 1 || arg_count > 2 ||
        (VALUE_TYPE(args[0]) != TYPE_BOOLEAN && !IS_INTLIKE(args[0]))) {
        runtimeError(vm, "Assert expects (Boolean condition [, string message]).");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) == TYPE_BOOLEAN ? AS_BOOLEAN(args[0]) : AS_INTEGER(args[0]) != 0) return makeVoid();
    const char* msg = "Assertion failed";
    if (arg_count == 2 && vmArgIsText(&args[1]) && AS_STRING(args[1]) &&
        AS_STRING(args[1])[0]) {
        msg = AS_STRING(args[1]);
    }
    fflush(stdout);
    char place[PATH_MAX];
    fprintf(stderr, "%s (%s).\n", msg, pascalPlace(vm, place, sizeof(place)));
    pascalEndProgram(vm, 227);
    return makeVoid();
}

/* Concat(S1, S2, ...): the strings and characters joined. */
Value vmBuiltinPascalConcat(VM* vm, int arg_count, Value* args) {
    char letter[5];
    size_t total = 0;
    bool unicode = false;
    for (int i = 0; i < arg_count; i++) {
        if (VALUE_TYPE(args[i]) == TYPE_ARRAY) return arrayConcat(vm, arg_count, args);
        const char* text = valueText(&args[i], letter);
        if (!text) {
            runtimeError(vm, "Concat expects strings or characters.");
            return makeString("");
        }
        total += strlen(text);
        unicode |= VALUE_TYPE(args[i]) == TYPE_UNICODE_STRING || VALUE_TYPE(args[i]) == TYPE_WIDECHAR;
    }
    char* joined = (char*)malloc(total + 1);
    if (!joined) {
        runtimeError(vm, "Concat: out of memory.");
        return makeString("");
    }
    char* end = joined;
    *end = '\0';
    for (int i = 0; i < arg_count; i++) end = stpcpy(end, valueText(&args[i], letter));
    Value out = unicode ? makeUnicodeString(joined) : makeString(joined);
    free(joined);
    return out;
}

/* Nanoseconds on a clock that never goes back. */
static uint64_t monotonicNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* GetTickCount and GetTickCount64: milliseconds, for timing. Both give the whole count;
 * fpc's GetTickCount wraps at 32 bits. */
Value vmBuiltinPascalGetTickCount(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "GetTickCount expects no arguments.");
        return makeInt64(0);
    }
    return makeInt64((long long)(monotonicNs() / 1000000u));
}

static long long pascalPointerStepBytes(const PointerObj *po);

/* One side of a Move: a whole variable, or the elements of a one-dimensional
 * array from a start index on. */
typedef struct {
    Value *cell;        /* the variable, or the array */
    bool is_array;
    bool packed;        /* a packed byte array */
    bool is_string;     /* a string's characters, from s[start + 1] on */
    long long start;    /* first element's flat offset */
    long long avail;    /* elements from start to the array's end */
    long long elem_size;
    ArrayObj *arr;      /* the array's storage, when is_array */
    StringObj *text;    /* the string a PChar points into, when is_string */
    bool via_pointer;   /* p^ or p[i] of a pointer into an array or a string: written in place */
} PascalMoveSide;

/* The size of an array's elements, sized from the one at `pos` where there is one; 0 when they have none. */
static long long pascalMoveElementSize(const ArrayObj *a, long long pos, long long total) {
    long long size = 0;
    if (a->is_packed) return 1;
    /* a set's size comes from its type, not from what it holds */
    if (a->element_type == TYPE_SET && pascalSetTypeSize(a->element_type_def, &size)) return size;
    if (total > 0 && computeValueSizeBytes(&a->elements[pos < total ? pos : 0], &size)) return size;
    return builtinSizeForVarType(a->element_type, &size) ? size : 0;
}

static bool pointsToRawBytes(const Value *v);

/* What the errors of these routines call themselves: Move, FillWord, IndexByte... */
static _Thread_local const char *s_byteRoutine = "Move";

/* The value a side's address leads to. A byte array's elements and a string's characters are none. */
static Value *pascalMoveCell(const Value *ref) {
    return VALUE_TYPE(*ref) == TYPE_POINTER && !pointsToRawBytes(ref) ? (Value *)AS_POINTER(*ref) : NULL;
}

/* The side that starts `index` steps on from where the pointer `p` leads: an array's elements from there, or a
 * string's characters. 1 when done, -1 after a runtime error, 0 when p leads to a variable that is part of neither. */
static int pascalMoveThrough(VM *vm, const Value *p, long long index, PascalMoveSide *out, const char *which) {
    PointerObj *po = VALUE_TYPE(*p) == TYPE_POINTER ? PSCAL_VALUE_PTR(*p, PointerObj) : NULL;
    if (!po || !po->address) return 0;
    long long pos, total;
    PascalPCharView chars;
    memset(out, 0, sizeof(*out));
    out->via_pointer = true;
    if (po->base_type_node == STRING_CHAR_PTR_SENTINEL && pascalPCharOpen(p, &chars)) {
        out->is_string = true;
        out->text = chars.str;
        out->elem_size = 1;
        pos = chars.pos + index * pascalPointerStepBytes(po);
        total = chars.limit;
    } else if ((!isPointerSentinel(po->base_type_node) || po->base_type_node == BYTE_ARRAY_PTR_SENTINEL) &&
               po->retained_array && !po->inside_element) {
        ArrayObj *a = po->retained_array;
        pos = pscalPointerElement(po, &total);
        if (pos >= 0) pos += index * (a->is_packed ? pascalPointerStepBytes(po) : 1);
        out->is_array = true;
        out->arr = a;
        out->packed = a->is_packed;
        out->elem_size = pos >= 0 ? pascalMoveElementSize(a, pos, total) : 1;
    } else {
        return 0;
    }
    if (pos < 0 || pos > total) {
        runtimeError(vm, "%s: the %s is outside what its pointer points into.", s_byteRoutine, which);
        return -1;
    }
    if (out->elem_size <= 0) {
        runtimeError(vm, "%s: cannot size the %s's elements.", s_byteRoutine, which);
        return -1;
    }
    out->start = pos;
    out->avail = total - pos;
    return 1;
}

/* `count` says how many bytes: more than the variable that p^ is go on into the array p points into. */
static bool pascalMoveSide(VM *vm, const Value *ref, const Value *index, long long count, PascalMoveSide *out,
                           const char *which) {
    Value *cell = pascalMoveCell(ref);
    if (VALUE_TYPE(*ref) == TYPE_POINTER && VALUE_TYPE(index[0]) == TYPE_NIL) {
        long long size = 0;
        if (!cell || !computeValueSizeBytes(cell, &size) || count > size) {
            int through = pascalMoveThrough(vm, ref, 0, out, which);
            if (through != 0) return through > 0;
        }
    }
    if (!cell) {
        runtimeError(vm, "%s: the %s must be a variable.", s_byteRoutine, which);
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->cell = cell;
    if (VALUE_TYPE(*cell) == TYPE_POINTER && IS_INTLIKE(index[0])) {
        int through = pascalMoveThrough(vm, cell, AS_INTEGER(index[0]), out, which);
        if (through == 0) runtimeError(vm, "%s: the %s's pointer does not point into an array.", s_byteRoutine, which);
        return through > 0;
    }
    if (VALUE_TYPE(*cell) == TYPE_STRING && VALUE_TYPE(index[0]) != TYPE_NIL) {
        /* s[i]: the string's bytes from position i on (1-based). */
        if (!IS_INTLIKE(index[0])) {
            runtimeError(vm, "%s: the %s's index must be an integer.", s_byteRoutine, which);
            return false;
        }
        long long pos = AS_INTEGER(index[0]);
        const char *text = AS_STRING(*cell);
        long long len = text ? (long long)strlen(text) : 0;
        if (pos < 1 || pos > len + 1) {
            runtimeError(vm, "%s: index %lld is outside the %s.", s_byteRoutine, pos, which);
            return false;
        }
        out->is_string = true;
        out->start = pos - 1;
        out->avail = len - out->start;
        out->elem_size = 1;
        return true;
    }
    if (VALUE_TYPE(*cell) != TYPE_ARRAY) {
        if (VALUE_TYPE(index[0]) != TYPE_NIL) {
            runtimeError(vm, "%s: the %s is not an array.", s_byteRoutine, which);
            return false;
        }
        if (!computeValueSizeBytes(cell, &out->elem_size) || out->elem_size <= 0) {
            runtimeError(vm, "%s: cannot size the %s (%s).", s_byteRoutine, which, varTypeToString(VALUE_TYPE(*cell)));
            return false;
        }
        out->avail = 1;
        return true;
    }
    ArrayObj *arr = PSCAL_VALUE_PTR(*cell, ArrayObj);
    /* A whole array of any rank is one run of elements, row after row. */
    if (!arr) {
        runtimeError(vm, "%s: the %s must be an array.", s_byteRoutine, which);
        return false;
    }
    out->is_array = true;
    out->arr = arr;
    out->packed = arr->is_packed;
    long long total = calculateArrayTotalSize(cell);
    if (VALUE_TYPE(index[0]) == TYPE_NIL) {
        out->start = 0;
    } else if (IS_INTLIKE(index[0])) {
        /* m[2] of an array[1..3, 1..4] is where its second row starts. */
        int idx = (int)AS_INTEGER(index[0]);
        long long row = 1;
        for (int d = 1; d < arr->dimensions; d++) row *= (long long)arr->upper_bounds[d] - arr->lower_bounds[d] + 1;
        out->start = arr->dimensions > 1 ? ((long long)idx - arr->lower_bounds[0]) * row : computeFlatOffset(cell, &idx);
        if (out->start < 0 || out->start > total) {
            runtimeError(vm, "%s: index %d is outside the %s.", s_byteRoutine, idx, which);
            return false;
        }
    } else {
        runtimeError(vm, "%s: the %s's index must be an integer.", s_byteRoutine, which);
        return false;
    }
    out->avail = total - out->start;
    out->elem_size = pascalMoveElementSize(arr, out->start, total);
    if (out->elem_size <= 0) {
        runtimeError(vm, "%s: cannot size the %s's elements.", s_byteRoutine, which);
        return false;
    }
    return true;
}

/* The side is written in: its variable gets storage of its own. A row of a
 * larger array (m[2] for m[2, 1]) is a view into that array, which has it
 * since the row's address was taken. */
static void pascalMoveOwn(VM *vm, PascalMoveSide *side) {
    if (side->via_pointer || side->is_string || (side->arr && side->arr->view_of)) return;
    vmOwnCellForWrite(vm, side->cell);
    if (side->is_array) side->arr = PSCAL_VALUE_PTR(*side->cell, ArrayObj);
}

/* a[i] where the elements are arrays or records and count bytes are no more
 * than one of them: that element is the side, as a variable of its own. */
static bool pascalMoveEnter(VM *vm, PascalMoveSide *side, long long count, bool written, const char *which) {
    while (side->is_array && !side->packed && side->avail > 0 && count <= side->elem_size) {
        Value *element = &side->arr->elements[side->start];
        VarType t = VALUE_TYPE(*element);
        if (t != TYPE_RECORD &&
            (t != TYPE_ARRAY || ARRAY_IS_DYNAMIC(*element) || calculateArrayTotalSize(element) <= 0)) break;
        if (written) vmOwnCellForWrite(vm, element);
        Value ref = makePointer(element, NULL), whole = makeNil();
        bool ok = pascalMoveSide(vm, &ref, &whole, count, side, which);
        freeValue(&ref);
        if (!ok) return false;
    }
    return true;
}

static const char *pascalMoveText(const PascalMoveSide *side) {
    return side->text ? side->text->buffer : AS_STRING(*side->cell);
}

/* `count` characters into the string of a side, which has that many. */
static void pascalMoveIntoText(VM *vm, PascalMoveSide *side, const unsigned char *bytes, long long count) {
    if (side->text) {
        memcpy(side->text->buffer + side->start, bytes, (size_t)count);
        return;
    }
    const char *old = AS_STRING(*side->cell);
    size_t len = old ? strlen(old) : 0;
    char *text = (char *)malloc(len + 1);
    if (text) {
        if (len) memcpy(text, old, len);
        memcpy(text + side->start, bytes, (size_t)count);
        text[len] = '\0';
    }
    if (!text || !builtinRebindStringValue(side->cell, text, len)) runtimeError(vm, "%s: out of memory.", s_byteRoutine);
    free(text);
}

/* A byte of one side of a string Move: a string's character, a packed array's
 * byte, or a Char or Byte element. False if the element is neither. */
static bool pascalMoveGetByte(const PascalMoveSide *side, long long i, unsigned char *out) {
    if (side->is_string) {
        *out = (unsigned char)pascalMoveText(side)[side->start + i];
        return true;
    }
    ArrayObj *arr = side->arr;
    if (side->packed) {
        *out = arr->raw[side->start + i];
        return true;
    }
    const Value *v = &arr->elements[side->start + i];
    if (VALUE_TYPE(*v) == TYPE_CHAR || IS_INTLIKE(*v)) {
        *out = (unsigned char)AS_INTEGER(*v);
        return true;
    }
    return false;
}

/* Move between a string's characters and a string, a packed byte array or an
 * array of Char or Byte: Count bytes, one per character or element. */
static bool pascalMoveBytes(VM *vm, PascalMoveSide *src, PascalMoveSide *dst, long long count) {
    if ((!src->is_string && !src->packed && src->elem_size != 1) ||
        (!dst->is_string && !dst->packed && dst->elem_size != 1) ||
        (!src->is_string && !src->is_array) || (!dst->is_string && !dst->is_array)) {
        runtimeError(vm, "%s: a string's characters copy only to or from a string or an array of Char or Byte.", s_byteRoutine);
        return false;
    }
    if (count > src->avail || count > dst->avail) {
        runtimeError(vm, "%s: %lld bytes run past the end of the %s.", s_byteRoutine, count,
                     count > src->avail ? "source" : "destination");
        return false;
    }
    unsigned char *bytes = (unsigned char *)malloc((size_t)count);
    if (!bytes) {
        runtimeError(vm, "%s: out of memory.", s_byteRoutine);
        return false;
    }
    for (long long i = 0; i < count; i++) {
        if (!pascalMoveGetByte(src, i, &bytes[i])) {
            free(bytes);
            runtimeError(vm, "%s: the source's elements are not Char or Byte.", s_byteRoutine);
            return false;
        }
    }
    if (dst->is_string) {
        if (memchr(bytes, 0, (size_t)count)) {
            free(bytes);
            runtimeError(vm, "%s: a #0 byte cannot go into a string; PSCAL strings cannot hold #0.", s_byteRoutine);
            return false;
        }
        pascalMoveIntoText(vm, dst, bytes, count);
        free(bytes);
        return true;
    }
    ArrayObj *da = dst->arr;
    for (long long i = 0; i < count; i++) {
        if (dst->packed) {
            da->raw[dst->start + i] = bytes[i];
        } else {
            Value *cell = &da->elements[dst->start + i];
            Value nv = (VALUE_TYPE(*cell) == TYPE_CHAR) ? makeChar((int)bytes[i]) : makeInt(bytes[i]);
            if (IS_INTLIKE(*cell) && VALUE_TYPE(*cell) != TYPE_CHAR) {
                VarType t = VALUE_TYPE(*cell);
                freeValue(cell);
                *cell = nv;
                SET_VALUE_TYPE(cell, t);
                continue;
            }
            freeValue(cell);
            *cell = nv;
        }
    }
    free(bytes);
    return true;
}

/* What `count` bytes of a side touch, as a value whose bytes can be taken: the
 * elements from the side's first on as an array of their own, `run`, which
 * borrows the storage (a row of a larger array, a dynamic array and what a
 * pointer points into have bytes this way too); any other variable, and a
 * bitpacked array, as it is, with the side `offset` bytes into it. */
static Value *pascalMoveRun(const PascalMoveSide *side, long long count, ArrayObj *run, int bounds[2],
                            Value *borrowed, long long *offset) {
    *offset = side->is_array ? side->start * side->elem_size : 0;
    if (!side->is_array || !side->arr || side->arr->is_bitpacked) return side->cell;
    long long n = (count + side->elem_size - 1) / side->elem_size;
    if (n > side->avail) n = side->avail;
    memset(run, 0, sizeof(*run));
    atomic_init(&run->header.refcount, 1u);
    bounds[0] = 0;
    bounds[1] = (int)n - 1;
    run->dimensions = 1;
    run->lower_bounds = &bounds[0];
    run->upper_bounds = &bounds[1];
    run->upper_bound = bounds[1];
    run->element_type = side->arr->element_type;
    run->element_type_def = side->arr->element_type_def;
    run->is_packed = side->packed;
    if (side->packed) run->raw = side->arr->raw + side->start;
    else run->elements = side->arr->elements + side->start;
    memset(borrowed, 0, sizeof(*borrowed));
    SET_VALUE_TYPE(borrowed, TYPE_ARRAY);
    pscalValueSetHeapPtrBits(borrowed, run);
    *offset = 0;
    return borrowed;
}

/* `count` bytes from a side's start on, in memory of their own (*out), or `count` bytes put there. The side's values
 * are taken as their Free Pascal bytes (pscalOverlayEncode: the layout SizeOf and typed files use), and the values it
 * is given read their bytes back. 1 when done, -1 after a runtime error, 0 for a side that has no fixed bytes (a long
 * string, a pointer, a class). */
static int pascalSideBytes(VM *vm, PascalMoveSide *side, long long count, const uint8_t *put, uint8_t **out,
                           const char *which) {
    ArrayObj run;
    int bounds[2];
    Value borrowed;
    long long size = 0, align = 1, offset = 0;
    if (side->is_string) return 0;
    Value *cell = pascalMoveRun(side, count, &run, bounds, &borrowed, &offset);
    if (!pscalOverlayEncodable(cell, NULL, 0) || !pascalValueLayout(cell, NULL, 0, &size, &align) || size <= 0 ||
        size > (1LL << 26)) {
        return 0;
    }
    if (offset + count > size) {
        runtimeError(vm, "%s: %lld bytes run past the end of the %s (%lld bytes from there).", s_byteRoutine, count, which,
                     size - offset);
        return -1;
    }
    uint8_t *bytes = (uint8_t *)calloc((size_t)size, 1);
    if (!bytes) {
        runtimeError(vm, "%s: out of memory.", s_byteRoutine);
        return -1;
    }
    if (VALUE_TYPE(*cell) == TYPE_RECORD) pscalRecordOverlayFlush(PSCAL_VALUE_PTR(*cell, RecordObj));
    overlayEncodeAt(cell, NULL, bytes, size, 0);
    if (put) {
        memcpy(bytes + offset, put, (size_t)count);
        overlayDecodeAt(cell, NULL, bytes, size, 0);
        free(bytes);
    } else {
        if (offset) memmove(bytes, bytes + offset, (size_t)count);
        *out = bytes;
    }
    return 1;
}

/* Move between values of different kinds (a LongInt into a byte buffer, a
 * record into an array of Word), or of part of an element: as Free Pascal
 * moves bytes. The answers are pascalSideBytes's. */
static int pascalMoveByBytes(VM *vm, PascalMoveSide *src, PascalMoveSide *dst, long long count) {
    uint8_t *bytes = NULL;
    if (src->is_string || dst->is_string) return 0;
    int done = pascalSideBytes(vm, src, count, NULL, &bytes, "source");
    if (done > 0) done = pascalSideBytes(vm, dst, count, bytes, NULL, "destination");
    free(bytes);
    return done;
}

/* Whether a Move between two sides can copy values as they are: the same
 * kind of value (a record with the same fields, an array with the same
 * element type). Otherwise it moves bytes (pascalMoveByBytes). */
static bool pascalMoveSameKind(const PascalMoveSide *a, const PascalMoveSide *b) {
    if (a->is_array && b->is_array) {
        return a->arr && b->arr && a->arr->element_type == b->arr->element_type;
    }
    if (a->is_array || b->is_array) return false;
    VarType ta = VALUE_TYPE(*a->cell), tb = VALUE_TYPE(*b->cell);
    if (ta != tb) return false;
    if (ta == TYPE_RECORD) {
        const RecordObj *ra = PSCAL_VALUE_PTR(*a->cell, RecordObj);
        const RecordObj *rb = PSCAL_VALUE_PTR(*b->cell, RecordObj);
        if (!ra || !rb || ra->field_count != rb->field_count || ra->pack_align != rb->pack_align) return false;
        for (uint32_t i = 0; i < ra->field_count; i++) {
            if (ra->field_block[i].declared_type != rb->field_block[i].declared_type) return false;
        }
    }
    return true;
}

/* Move(const Source; var Dest; Count): copies Count bytes' worth of whole
 * elements from Source to Dest, as Pascal's Move copies memory. Here a
 * variable holds values rather than bytes, so Count must be a whole number
 * of elements of the same size on both sides, and the copy stays inside both
 * arrays (an overlap is copied as memmove would). The compiler passes each
 * side as (variable or array, start index or nil). */
Value vmBuiltinPascalMove(VM* vm, int arg_count, Value* args) {
    if (arg_count != 5 || !IS_INTLIKE(args[4])) {
        runtimeError(vm, "Move expects (source, var dest, Integer).");
        return makeVoid();
    }
    long long count = AS_INTEGER(args[4]);
    if (count <= 0) return makeVoid();
    s_byteRoutine = "Move";
    PascalMoveSide src, dst;
    /* The destination gets its storage before the source is looked at: the
     * source may be in the same array, or a parameter that shared it. */
    if (!pascalMoveSide(vm, &args[2], &args[3], count, &dst, "destination")) return makeVoid();
    pascalMoveOwn(vm, &dst);
    if (!pascalMoveSide(vm, &args[0], &args[1], count, &src, "source")) return makeVoid();
    if (!src.is_string && !dst.is_string &&
        (!pascalMoveEnter(vm, &dst, count, true, "destination") || !pascalMoveEnter(vm, &src, count, false, "source"))) {
        return makeVoid();
    }
    if (src.is_string || dst.is_string) {
        if (!pascalMoveBytes(vm, &src, &dst, count)) return makeVoid();
        return makeVoid();
    }
    if (src.elem_size != dst.elem_size || src.is_array != dst.is_array || src.packed != dst.packed ||
        count % src.elem_size != 0 || !pascalMoveSameKind(&src, &dst) ||
        (src.is_array && src.arr && src.arr->is_bitpacked) || (dst.is_array && dst.arr && dst.arr->is_bitpacked)) {
        int done = pascalMoveByBytes(vm, &src, &dst, count);
        if (done != 0) return makeVoid();
    }
    if (src.elem_size != dst.elem_size || src.is_array != dst.is_array || src.packed != dst.packed) {
        runtimeError(vm, "%s: the source and destination hold different kinds of element.", s_byteRoutine);
        return makeVoid();
    }
    if (count % src.elem_size != 0) {
        runtimeError(vm, "%s: %lld bytes is not a whole number of %lld-byte elements.", s_byteRoutine, count, src.elem_size);
        return makeVoid();
    }
    long long n = count / src.elem_size;
    if (n > src.avail || n > dst.avail) {
        runtimeError(vm, "%s: %lld elements run past the end of the %s.", s_byteRoutine, n,
                     n > src.avail ? "source" : "destination");
        return makeVoid();
    }
    if (!src.is_array) {
        vmAssignCell(vm, dst.cell, src.cell);
        return makeVoid();
    }
    ArrayObj *sa = src.arr;
    ArrayObj *da = dst.arr;
    if (src.packed) {
        memmove(da->raw + dst.start, sa->raw + src.start, (size_t)n);
        return makeVoid();
    }
    bool backward = (sa == da && dst.start > src.start);
    for (long long k = 0; k < n; k++) {
        long long i = backward ? n - 1 - k : k;
        vmAssignCell(vm, &da->elements[dst.start + i], &sa->elements[src.start + i]);
    }
    return makeVoid();
}

/* One value of a FillChar: each of its bytes set to `b`, read back as the
 * value's own type (an Integer filled with $FF is -1, a Boolean with 1 is
 * True). Arrays and records are filled member by member. Zero bytes make a
 * string '', a pointer nil and an enumeration its ordinal 0, as Free
 * Pascal's zeroed memory reads back. False, with the error raised, for a
 * value that has no byte layout here (any other byte in a string, a pointer
 * or an enumeration). */
/* FillChar over the first `count` bytes of a ShortString (capacity cap):
 * byte 0 is its length, as in Free Pascal, so FillChar(s, SizeOf(s), ' ')
 * makes s 32 spaces (a string[10] holds at most 10). */
static bool pascalFillShortString(VM *vm, Value *v, int cap, long long count, unsigned char b) {
    unsigned char buf[256];
    memset(buf, 0, sizeof(buf));
    const char *old = AS_STRING(*v) ? AS_STRING(*v) : "";
    size_t len = strlen(old);
    if (len > (size_t)cap) len = (size_t)cap;
    buf[0] = (unsigned char)len;
    memcpy(buf + 1, old, len);
    if (count > cap + 1) count = cap + 1;
    memset(buf, b, (size_t)count);
    size_t newLen = buf[0] > cap ? (size_t)cap : buf[0];
    for (size_t i = 1; i <= newLen; i++) {
        if (buf[i] == 0) {
            runtimeError(vm, "FillChar: the string would hold #0, which PSCAL strings cannot hold.");
            return false;
        }
    }
    if (!builtinRebindStringValue(v, (const char *)buf + 1, newLen)) {
        runtimeError(vm, "FillChar: out of memory.");
        return false;
    }
    return true;
}

static int pascalShortStringValueCap(const Value *v) {
    if (!v || !isPascalStringType(VALUE_TYPE(*v))) return 0;
    int cap = STRING_MAX_LENGTH(*v);
    return (cap >= 1 && cap <= 255) ? cap : 0;
}

/* FillChar over the first `count` bytes (-1: all) of a bitpacked record or
 * array: its Free Pascal bytes (pscalOverlayEncode), those set to b, read
 * back. 1 when done, -1 after a runtime error, 0 for any other value. */
static int pascalFillBitpacked(VM *vm, Value *v, long long count, unsigned char b) {
    VarType t = VALUE_TYPE(*v);
    bool bitpacked = (t == TYPE_RECORD && PSCAL_VALUE_PTR(*v, RecordObj) &&
                      PSCAL_VALUE_PTR(*v, RecordObj)->pack_align == PSCAL_PACK_BITS) ||
                     (t == TYPE_ARRAY && PSCAL_VALUE_PTR(*v, ArrayObj) && PSCAL_VALUE_PTR(*v, ArrayObj)->is_bitpacked);
    long long size = 0, align = 1;
    if (!bitpacked || !pscalOverlayEncodable(v, NULL, 0) || !pascalValueLayout(v, NULL, 0, &size, &align) ||
        size <= 0 || size > (1LL << 24)) {
        return 0;
    }
    if (count < 0) count = size;
    if (count > size) {
        runtimeError(vm, "FillChar: %lld bytes run past the end of the variable (%lld bytes).", count, size);
        return -1;
    }
    uint8_t *buf = (uint8_t *)calloc((size_t)size, 1);
    if (!buf) {
        runtimeError(vm, "FillChar: out of memory.");
        return -1;
    }
    vmOwnCellForWrite(vm, v);
    if (t == TYPE_RECORD) pscalRecordOverlayFlush(PSCAL_VALUE_PTR(*v, RecordObj));
    if (count < size) overlayEncodeAt(v, NULL, buf, size, 0);
    memset(buf, b, (size_t)count);
    overlayDecodeAt(v, NULL, buf, size, 0);
    free(buf);
    return 1;
}

static bool pascalFillValue(VM *vm, Value *v, unsigned char b) {
    VarType t = VALUE_TYPE(*v);
    /* A bitpacked record or array: its Free Pascal bytes all b, read back
     * field by field (FillChar(r, SizeOf(r), $FF) makes a 0..5 field 7, as
     * there). */
    int bp = pascalFillBitpacked(vm, v, -1, b);
    if (bp != 0) return bp > 0;
    if (b != 0 && pascalShortStringValueCap(v) > 0) {
        int cap = pascalShortStringValueCap(v);
        return pascalFillShortString(vm, v, cap, cap + 1, b);
    }
    if (b == 0 && isPascalStringType(t)) {
        if (!builtinRebindStringValue(v, "", 0)) {
            runtimeError(vm, "FillChar: out of memory.");
            return false;
        }
        return true;
    }
    if (b == 0 && t == TYPE_POINTER) {
        AS_POINTER(*v) = NULL;
        return true;
    }
    if (b == 0 && t == TYPE_ENUM) {
        valueEnsureUnique(v);
        AS_ENUM(*v).ordinal = 0;
        return true;
    }
    if (t == TYPE_SET) {
        /* All-zero bytes are the empty set; other bytes would need the set's
         * element range, which a set value does not carry. */
        if (b != 0) {
            runtimeError(vm, "FillChar: a set can be filled only with 0 (the empty set).");
            return false;
        }
        freeValue(v);
        *v = makeValueForType(TYPE_SET, NULL, NULL);
        return true;
    }
    if (t == TYPE_ARRAY) {
        vmOwnCellForWrite(vm, v);
        ArrayObj *arr = PSCAL_VALUE_PTR(*v, ArrayObj);
        long long total = calculateArrayTotalSize(v);
        if (arr && arr->is_packed) {
            memset(arr->raw, b, (size_t)total);
            return true;
        }
        for (long long i = 0; arr && i < total; i++) {
            if (!pascalFillValue(vm, &arr->elements[i], b)) return false;
        }
        return true;
    }
    if (t == TYPE_RECORD) {
        vmOwnCellForWrite(vm, v);
        for (FieldValue *f = AS_RECORD(*v); f; f = f->next) {
            if (!pascalFillValue(vm, fieldValueStorage(f), b)) return false;
        }
        return true;
    }
    long long size = 0;
    if (!computeValueSizeBytes(v, &size) || size <= 0 || size > 8) {
        runtimeError(vm, "FillChar: cannot fill a %s.", varTypeToString(t));
        return false;
    }
    unsigned char bytes[8];
    memset(bytes, b, sizeof(bytes));
    if (isRealType(t)) {
        if (b == 0) {
            SET_REAL_VALUE(v, 0.0);
        } else if (t == TYPE_FLOAT && size == 4) {
            float fv;
            memcpy(&fv, bytes, 4);
            SET_REAL_VALUE(v, fv);
        } else if (size == 8) {
            double dv;
            memcpy(&dv, bytes, 8);
            SET_REAL_VALUE(v, dv);
        } else {
            runtimeError(vm, "FillChar: cannot fill a %s with a byte other than 0.", varTypeToString(t));
            return false;
        }
        return true;
    }
    if (isIntlikeType(t) || t == TYPE_BOOLEAN || t == TYPE_CHAR) {
        unsigned long long pattern = 0;
        for (long long i = 0; i < size; i++) pattern = (pattern << 8) | b;
        SET_INT_VALUE(v, (long long)pattern);
        return true;
    }
    runtimeError(vm, "FillChar: cannot fill a %s.", varTypeToString(t));
    return false;
}

/* FillChar(var X; Count, Value): Count bytes of X from its start (or from
 * the element a[i] named) set to Value, as whole elements; the arguments
 * come as Move's do, (variable or array, start index or nil). */
Value vmBuiltinPascalFillChar(VM* vm, int arg_count, Value* args) {
    if (arg_count != 4 || !IS_INTLIKE(args[2]) ||
        !(IS_INTLIKE(args[3]) || VALUE_TYPE(args[3]) == TYPE_CHAR || VALUE_TYPE(args[3]) == TYPE_BOOLEAN)) {
        runtimeError(vm, "FillChar expects (var X, Integer, Byte or Char).");
        return makeVoid();
    }
    long long count = AS_INTEGER(args[2]);
    if (count <= 0) return makeVoid();
    unsigned char b = (unsigned char)AS_INTEGER(args[3]);
    s_byteRoutine = "FillChar";
    if (VALUE_TYPE(args[1]) == TYPE_NIL) {
        Value *whole = pascalMoveCell(&args[0]);
        if (whole && VALUE_TYPE(*whole) == TYPE_SET) {
            pascalFillValue(vm, whole, b);   /* FillChar(aSet, SizeOf(aSet), 0) */
            return makeVoid();
        }
        int cap = pascalShortStringValueCap(whole);
        if (cap > 0) {
            if (count > cap + 1) {
                runtimeError(vm, "FillChar: %lld bytes run past the end of a string[%d] (%d bytes).", count, cap, cap + 1);
                return makeVoid();
            }
            pascalFillShortString(vm, whole, cap, count, b);
            return makeVoid();
        }
    }
    PascalMoveSide dst;
    if (!pascalMoveSide(vm, &args[0], &args[1], count, &dst, "destination")) {
        return makeVoid();
    }
    if (dst.is_string) {
        /* FillChar(s[i], n, c): n characters from s[i] become c. */
        if (b == 0) {
            runtimeError(vm, "FillChar: a string's characters cannot be set to #0; PSCAL strings cannot hold #0.");
            return makeVoid();
        }
        if (count > dst.avail) {
            runtimeError(vm, "FillChar: %lld characters run past the end of the string (%lld from that position).",
                         count, dst.avail);
            return makeVoid();
        }
        unsigned char *run = (unsigned char *)malloc((size_t)count);
        if (!run) {
            runtimeError(vm, "FillChar: out of memory.");
            return makeVoid();
        }
        memset(run, b, (size_t)count);
        pascalMoveIntoText(vm, &dst, run, count);
        free(run);
        return makeVoid();
    }
    /* A whole bitpacked record or array: its bytes, not its elements. */
    if (dst.cell && dst.start == 0 && (!dst.is_array || (dst.arr && dst.arr->is_bitpacked))) {
        if (pascalFillBitpacked(vm, dst.cell, count, b) != 0) return makeVoid();
    }
    pascalMoveOwn(vm, &dst);
    if (!pascalMoveEnter(vm, &dst, count, true, "destination")) return makeVoid();
    if (count % dst.elem_size != 0) {
        runtimeError(vm, "FillChar: %lld bytes is not a whole number of %lld-byte elements.", count, dst.elem_size);
        return makeVoid();
    }
    long long n = count / dst.elem_size;
    if (n > dst.avail) {
        runtimeError(vm, "FillChar: %lld elements run past the end of the variable.", n);
        return makeVoid();
    }
    if (!dst.is_array) {
        pascalFillValue(vm, dst.cell, b);
        return makeVoid();
    }
    if (dst.packed) {
        memset(dst.arr->raw + dst.start, b, (size_t)n);
        return makeVoid();
    }
    for (long long k = 0; k < n; k++) {
        if (!pascalFillValue(vm, &dst.arr->elements[dst.start + k], b)) break;
    }
    return makeVoid();
}

/* FillWord, FillDWord and FillQWord(var X; Count; Value): Count values of `width` bytes one after the other over X's
 * bytes. The compiler passes X as Move's sides are passed. */
static Value pascalFillWide(VM *vm, int arg_count, Value *args, int width, const char *who) {
    if (arg_count != 4 || !IS_INTLIKE(args[2]) || !IS_INTLIKE(args[3])) {
        runtimeError(vm, "%s expects (var X, count, value).", who);
        return makeVoid();
    }
    long long count = AS_INTEGER(args[2]);
    if (count <= 0) return makeVoid();
    if (count > (1LL << 26) / width) {
        runtimeError(vm, "%s: a count of %lld is too large.", who, count);
        return makeVoid();
    }
    s_byteRoutine = who;
    long long total = count * width;
    PascalMoveSide dst;
    if (!pascalMoveSide(vm, &args[0], &args[1], total, &dst, "destination")) return makeVoid();
    uint8_t *bytes = (uint8_t *)malloc((size_t)total);
    if (!bytes) {
        runtimeError(vm, "%s: out of memory.", who);
        return makeVoid();
    }
    unsigned long long value = (unsigned long long)AS_INTEGER(args[3]);
    for (long long i = 0; i < total; i++) bytes[i] = (uint8_t)(value >> (8 * (i % width)));
    if (dst.is_string) {
        if (total > dst.avail) {
            runtimeError(vm, "%s: %lld bytes run past the end of the string.", who, total);
        } else if (memchr(bytes, 0, (size_t)total)) {
            runtimeError(vm, "%s: a string's characters cannot be set to #0; PSCAL strings cannot hold #0.", who);
        } else {
            pascalMoveIntoText(vm, &dst, bytes, total);
        }
    } else {
        pascalMoveOwn(vm, &dst);
        if (pascalMoveEnter(vm, &dst, total, true, "destination") &&
            pascalSideBytes(vm, &dst, total, bytes, NULL, "destination") == 0) {
            runtimeError(vm, "%s: the destination has no fixed bytes to fill.", who);
        }
    }
    free(bytes);
    return makeVoid();
}
Value vmBuiltinPascalFillWord(VM *vm, int n, Value *a) { return pascalFillWide(vm, n, a, 2, "FillWord"); }
Value vmBuiltinPascalFillDWord(VM *vm, int n, Value *a) { return pascalFillWide(vm, n, a, 4, "FillDWord"); }
Value vmBuiltinPascalFillQWord(VM *vm, int n, Value *a) { return pascalFillWide(vm, n, a, 8, "FillQWord"); }

/* The bytes that a search or a comparison looks at: `count` from the side's start on, or, with fewer there, all that
 * there are (*count says how many). NULL after a runtime error. */
static uint8_t *pascalBytesToRead(VM *vm, const Value *ref, long long *count, const char *which) {
    PascalMoveSide side;
    if (!pascalMoveSide(vm, &ref[0], &ref[1], *count, &side, which)) return NULL;
    if (!side.is_string && !pascalMoveEnter(vm, &side, *count, false, which)) return NULL;
    long long there = side.avail * side.elem_size;
    if (side.cell && !side.is_array && !side.is_string) there = side.elem_size;
    if (*count > there) *count = there;
    uint8_t *bytes = NULL;
    if (*count == 0 || side.is_string) {
        bytes = (uint8_t *)malloc(*count > 0 ? (size_t)*count : 1);
        if (!bytes) runtimeError(vm, "%s: out of memory.", s_byteRoutine);
        else if (*count > 0) memcpy(bytes, pascalMoveText(&side) + side.start, (size_t)*count);
        return bytes;
    }
    if (pascalSideBytes(vm, &side, *count, NULL, &bytes, which) == 0) {
        runtimeError(vm, "%s: the %s has no fixed bytes to look at.", s_byteRoutine, which);
    }
    return bytes;
}

static unsigned long long pascalWideAt(const uint8_t *bytes, long long i, int width) {
    unsigned long long value = 0;
    for (int k = width - 1; k >= 0; k--) value = value << 8 | bytes[i * width + k];
    return value;
}

/* IndexByte, IndexWord, IndexDWord, IndexQWord and IndexChar(const Buf; Len; Value): where the value first is among
 * Buf's first Len ones, from 0 on, or -1. A Len below 0 looks at all of Buf. IndexChar0 stops at a #0. */
static Value pascalIndexWide(VM *vm, int arg_count, Value *args, int width, bool to_zero, const char *who) {
    if (arg_count != 4 || !IS_INTLIKE(args[2]) || !IS_INTLIKE(args[3])) {
        runtimeError(vm, "%s expects (buffer, length, value).", who);
        return makeInt64(-1);
    }
    long long length = AS_INTEGER(args[2]);
    if (length == 0) return makeInt64(-1);
    long long most = LLONG_MAX / 16, count = length < 0 || length > most ? most : length * width;
    long long asked = count;
    s_byteRoutine = who;
    uint8_t *bytes = pascalBytesToRead(vm, &args[0], &count, "buffer");
    if (!bytes) return makeInt64(-1);
    unsigned long long want = (unsigned long long)AS_INTEGER(args[3]);
    if (width < 8) want &= (1ULL << (8 * width)) - 1;
    long long at = -1;
    bool ended = false;
    for (long long i = 0; i < count / width && at < 0 && !ended; i++) {
        unsigned long long here = pascalWideAt(bytes, i, width);
        if (here == want) at = i;
        else if (to_zero && here == 0) ended = true;
    }
    free(bytes);
    if (at < 0 && !ended && length > 0 && count < asked) {
        runtimeError(vm, "%s: a length of %lld runs past the end of the buffer (%lld from there).", who, length,
                     count / width);
    }
    return makeInt64(at);
}
Value vmBuiltinPascalIndexByte(VM *vm, int n, Value *a) { return pascalIndexWide(vm, n, a, 1, false, "IndexByte"); }
Value vmBuiltinPascalIndexChar(VM *vm, int n, Value *a) { return pascalIndexWide(vm, n, a, 1, false, "IndexChar"); }
Value vmBuiltinPascalIndexChar0(VM *vm, int n, Value *a) { return pascalIndexWide(vm, n, a, 1, true, "IndexChar0"); }
Value vmBuiltinPascalIndexWord(VM *vm, int n, Value *a) { return pascalIndexWide(vm, n, a, 2, false, "IndexWord"); }
Value vmBuiltinPascalIndexDWord(VM *vm, int n, Value *a) { return pascalIndexWide(vm, n, a, 4, false, "IndexDWord"); }
Value vmBuiltinPascalIndexQWord(VM *vm, int n, Value *a) { return pascalIndexWide(vm, n, a, 8, false, "IndexQWord"); }

/* CompareByte, CompareWord, CompareDWord and CompareChar(const Buf1, Buf2; Len): 0 when the first Len values are the
 * same, else -1 or 1 as the first that differs is smaller or larger in Buf1. CompareChar0 stops at a #0 in both. */
static Value pascalCompareWide(VM *vm, int arg_count, Value *args, int width, bool to_zero, const char *who) {
    if (arg_count != 5 || !IS_INTLIKE(args[4])) {
        runtimeError(vm, "%s expects (buffer, buffer, length).", who);
        return makeInt64(0);
    }
    long long length = AS_INTEGER(args[4]);
    if (length <= 0) return makeInt64(0);
    if (length > LLONG_MAX / 16) length = LLONG_MAX / 16;
    long long first = length * width, second = first;
    s_byteRoutine = who;
    uint8_t *a = pascalBytesToRead(vm, &args[0], &first, "first buffer");
    uint8_t *b = a ? pascalBytesToRead(vm, &args[2], &second, "second buffer") : NULL;
    int order = 0;
    bool ended = false;
    long long both = (first < second ? first : second) / width;
    for (long long i = 0; b && i < both && order == 0 && !ended; i++) {
        unsigned long long x = pascalWideAt(a, i, width), y = pascalWideAt(b, i, width);
        if (x != y) order = x < y ? -1 : 1;
        else if (to_zero && x == 0) ended = true;
    }
    free(a);
    if (b && order == 0 && !ended && both < length) {
        runtimeError(vm, "%s: a length of %lld runs past the end of the %s buffer.", who, length,
                     first <= second ? "first" : "second");
    }
    free(b);
    return makeInt64(order);
}
Value vmBuiltinPascalCompareByte(VM *vm, int n, Value *a) { return pascalCompareWide(vm, n, a, 1, false, "CompareByte"); }
Value vmBuiltinPascalCompareChar(VM *vm, int n, Value *a) { return pascalCompareWide(vm, n, a, 1, false, "CompareChar"); }
Value vmBuiltinPascalCompareChar0(VM *vm, int n, Value *a) { return pascalCompareWide(vm, n, a, 1, true, "CompareChar0"); }
Value vmBuiltinPascalCompareWord(VM *vm, int n, Value *a) { return pascalCompareWide(vm, n, a, 2, false, "CompareWord"); }
Value vmBuiltinPascalCompareDWord(VM *vm, int n, Value *a) { return pascalCompareWide(vm, n, a, 4, false, "CompareDWord"); }

/* Pascal's Pred: the value before an ordinal one, of the same type. The value
 * before a type's first one does not exist, as Succ has none after the last. */
/* What the parser puts around a unit's finalization section: if __pas_at_exit() then begin ...; __pas_exit_done; end */
Value vmBuiltinPascalAtExit(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    return makeBoolean(vmPascalAtExit(vm));
}

Value vmBuiltinPascalExitDone(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    vmPascalExitCodeDone(vm);
    return makeVoid();
}

/* Pascal exceptions (the mechanism is beside vmPascalTryEnter in vm.c). The
 * front end opens each try body with __pas_try_enter and closes it with
 * __pas_try_leave. A raise sets the program's message and pending flag and
 * calls __pas_raise_unwind, which resumes at the innermost open try. Where
 * an exception may have no try to go to, the front end first calls
 * __pas_raise_check(message): with none open on this VM (a thread has its
 * own) the program ends there, as Free Pascal's does on an unhandled
 * exception. */
Value vmBuiltinPascalTryEnter(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    /* True now; false when a raise comes back to this call (vmPascalUnwindToTry). */
    return makeBoolean(vmPascalTryEnter(vm));
}

Value vmBuiltinPascalTryLeave(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    vmPascalTryLeave(vm);
    return makeVoid();
}

/* Leaves for the innermost open try. The front end asks __pas_raise_check
 * first wherever there may be none, so none here means its record was lost:
 * stop rather than run on with the exception pending. */
Value vmBuiltinPascalRaiseUnwind(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    if (vm && !vmPascalUnwindToTry(vm) && !vm->abort_requested) {
        runtimeError(vm, "Unhandled exception.");
    }
    return makeVoid();
}

Value vmBuiltinPascalRaiseCheck(VM* vm, int arg_count, Value* args) {
    if (!vm || vmPascalOpenTryCount(vm) > 0) {
        return makeVoid();
    }
    const char *message = "";
    if (arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_STRING && AS_STRING(args[0])) {
        message = AS_STRING(args[0]);
    }
    fflush(stdout);
    if (vm->threadOwner && vm->threadOwner != vm) {
        /* In a thread a runtime error ends only that thread, and the flag
         * left set would be taken by some other thread's try. The exception
         * is the program's: say so once and end the program, as a runtime
         * error of its main program would. */
        if (vmFailedAtItsEnd(vm)) {
            return makeVoid();
        }
        if (*message) {
            fprintf(stderr, "Unhandled exception: %s\n", message);
        } else {
            fprintf(stderr, "Unhandled exception.\n");
        }
        fflush(stderr);
        VM *root = vm->threadOwner;
        if (!root->pas_exit_status) root->pas_exit_status = 217;
        if (!vmRaiseEndsRun(vm)) {
            vmHaltProcess(vmRunExitStatus(root, INTERPRET_RUNTIME_ERROR));
        }
        return makeVoid();
    }
    /* Free Pascal ends a program with an unhandled exception with 217. */
    if (frontendIsPascal() && !vm->pas_exit_status) vm->pas_exit_status = 217;
    if (frontendIsPascal()) {
        vmPascalUnhandledException(vm, vmPascalExceptionClassName(vm), message);
        return makeVoid();
    }
    if (*message) {
        runtimeError(vm, "Unhandled exception: %s", message);
    } else {
        runtimeError(vm, "Unhandled exception.");
    }
    return makeVoid();
}

/* What a thrown value of Rea is, as `catch` names it: "int" for all whole numbers, "real" for all others, or one of
 * the rest. NULL for what cannot be thrown. */
static const char* reaThrownKind(const Value* value) {
    VarType type = VALUE_TYPE(*value);
    if (type == TYPE_BOOLEAN) return "bool";
    if (isPascalCharType(type)) return "char";
    if (isPascalStringType(type)) return "str";
    if (isRealType(type)) return "real";
    return isIntlikeType(type) ? "int" : NULL;
}

/* The end of a Rea program, or of its thread, by something that nothing catches. */
static void reaReportThrown(VM* vm, const char* place) {
    const Value* value = &vm->pasExc[1];
    const char* kind = VALUE_TYPE(vm->pasExc[2]) == TYPE_STRING && AS_STRING(vm->pasExc[2]) ? AS_STRING(vm->pasExc[2]) : "";
    char text[600];
    if (kind[0] == ';') {
        snprintf(text, sizeof(text), "an object of class '%.*s'", (int)strcspn(kind + 1, ";"), kind + 1);
    } else if (strcmp(kind, "str") == 0) {
        snprintf(text, sizeof(text), "%s", AS_STRING(*value) ? AS_STRING(*value) : "");
    } else if (strcmp(kind, "char") == 0) {
        snprintf(text, sizeof(text), "%c", (char)AS_CHAR(*value));
    } else if (strcmp(kind, "bool") == 0) {
        snprintf(text, sizeof(text), "%s", AS_BOOLEAN(*value) ? "true" : "false");
    } else if (strcmp(kind, "real") == 0) {
        snprintf(text, sizeof(text), "%f", (double)AS_REAL(*value));
    } else if (VALUE_TYPE(*value) == TYPE_UINT64) {
        snprintf(text, sizeof(text), "%llu", (unsigned long long)AS_INTEGER(*value));
    } else {
        snprintf(text, sizeof(text), "%lld", (long long)AS_INTEGER(*value));
    }
    if (place) {
        runtimeError(vm, "Unhandled exception: %s (thrown at %s)", text, place);
    } else {
        runtimeError(vm, "Unhandled exception: %s", text);
    }
}

/* `throw value`: __rea_throw(value, classes). `classes` is the class of an object as the compiler knows it, and
 * those above it, ";Late;Problem;", so that a `catch` of any of them can be told; "" for all other values. */
Value vmBuiltinReaThrow(VM* vm, int arg_count, Value* args) {
    const char* classes = arg_count == 2 && VALUE_TYPE(args[1]) == TYPE_STRING ? AS_STRING(args[1]) : NULL;
    const char* kind = arg_count == 2 ? reaThrownKind(&args[0]) : NULL;
    if (!kind && classes && *classes && (VALUE_TYPE(args[0]) == TYPE_POINTER || VALUE_TYPE(args[0]) == TYPE_NIL)) kind = classes;
    if (!kind) {
        runtimeError(vm, "Runtime Error: this value cannot be thrown.");
        return makeVoid();
    }
    vmReaThrow(vm, args[0], kind);
    if (!vmReaUnwind(vm)) reaReportThrown(vm, NULL);
    return makeVoid();
}

/* __rea_caught(kind): whether what was thrown is of this kind, or an object of the class in ";Problem;". */
Value vmBuiltinReaCaught(VM* vm, int arg_count, Value* args) {
    const char* wanted = arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_STRING ? AS_STRING(args[0]) : NULL;
    const char* kind = VALUE_TYPE(vm->pasExc[2]) == TYPE_STRING ? AS_STRING(vm->pasExc[2]) : NULL;
    if (!wanted || !kind) return makeBoolean(false);
    if (wanted[0] != ';') return makeBoolean(strcmp(wanted, kind) == 0);
    size_t length = strlen(wanted);
    for (const char* at = kind; (at = strchr(at, ';')) != NULL; at++) {
        if (strncasecmp(at, wanted, length) == 0) return makeBoolean(true);
    }
    return makeBoolean(false);
}

/* __rea_thrown(): the value, for the variable of `catch`. */
Value vmBuiltinReaThrown(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    Value value = vm->pasExc[1];
    vm->pasExc[1] = makeString("");
    return value;
}

/* The first and the last place in what `for (x : list)` goes through: an array counts from 0, a string from 1. */
Value vmBuiltinReaIndexFirst(VM* vm, int arg_count, Value* args) {
    (void)vm;
    return makeInt64(arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_ARRAY ? 0 : 1);
}

Value vmBuiltinReaIndexLast(VM* vm, int arg_count, Value* args) {
    Value length = vmBuiltinLength(vm, arg_count, args);
    long long count = AS_INTEGER(length);
    freeValue(&length);
    return makeInt64(arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_ARRAY ? count - 1 : count);
}

/* No `catch` of the innermost try takes what was thrown: on to the next one. */
Value vmBuiltinReaRethrow(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    if (vmReaUnwind(vm)) return makeVoid();
    char place[600];
    snprintf(place, sizeof(place), "%s", VALUE_TYPE(vm->pasExc[0]) == TYPE_STRING && AS_STRING(vm->pasExc[0])
                                             ? AS_STRING(vm->pasExc[0]) : "?");
    reaReportThrown(vm, place);
    return makeVoid();
}

Value vmBuiltinPascalPred(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Pred expects 1 argument.");
        return makeVoid();
    }
    Value arg = args[0];
    if (IS_INTLIKE(arg) && VALUE_TYPE(arg) != TYPE_CHAR && VALUE_TYPE(arg) != TYPE_WIDECHAR &&
        VALUE_TYPE(arg) != TYPE_BOOLEAN) {
        long long cur = AS_INTEGER(arg);
        if (VALUE_TYPE(arg) == TYPE_UINT64) {
            if ((unsigned long long)cur == 0ULL) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Pred integer overflow.");
                return makeVoid();
            }
            return pscalIntResultLike1(arg, (long long)((unsigned long long)cur - 1ULL));
        }
        long long prev;
        if (__builtin_sub_overflow(cur, 1LL, &prev)) {
            if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Pred integer overflow.");
            return makeVoid();
        }
        return pscalIntResultLike1(arg, prev);
    }
    switch (VALUE_TYPE(arg)) {
        case TYPE_CHAR:
            if (AS_CHAR(arg) <= 0) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Pred char underflow.");
                return makeVoid();
            }
            return makeChar(AS_CHAR(arg) - 1);
        case TYPE_WIDECHAR:
            if (AS_INTEGER(arg) <= 0) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Pred char underflow.");
                return makeVoid();
            }
            if (AS_INTEGER(arg) - 1 <= PASCAL_CHAR_MAX) {
                return makeChar((int)(AS_INTEGER(arg) - 1));
            }
            return makeWideChar((int)(AS_INTEGER(arg) - 1));
        case TYPE_BOOLEAN:
            if (VAL_INT(arg) == 0) {
                if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) runtimeError(vm, "Pred boolean underflow.");
                return makeVoid();
            }
            return makeBoolean(0);
        case TYPE_ENUM: {
            Value previous = pscalEnumNeighbour(arg, -1);
            if (VALUE_TYPE(previous) == TYPE_VOID && !vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", true)) {
                runtimeError(vm, "Pred enum underflow.");
            }
            return previous;
        }
        default:
            runtimeError(vm, "Pred requires an ordinal type argument. Got %s.",
                         varTypeToString(VALUE_TYPE(arg)));
            return makeVoid();
    }
}

/* __pascal_to_ordinal(value, VarType): an integer value converted to a
 * narrower integer type, wrapping as Free Pascal's value parameters do; the
 * compiler calls it for an argument passed to a Byte, Word or similar
 * parameter (pascalNarrowedArgType). */
Value vmBuiltinPascalToOrdinal(VM* vm, int arg_count, Value* args) {
    /* Currency(x): a number becomes a Currency, rounded to four places as a
     * store into a Currency variable rounds it. */
    if (arg_count == 2 && IS_INTLIKE(args[1]) && AS_INTEGER(args[1]) == TYPE_CURRENCY) {
        if (VALUE_TYPE(args[0]) == TYPE_CURRENCY) return args[0];
        if (isRealType(VALUE_TYPE(args[0]))) return makeCurrencyRaw(pscalCurrencyRawFromReal(AS_REAL(args[0])));
        if (IS_INTLIKE(args[0])) return makeCurrencyRaw((int64_t)AS_INTEGER(args[0]) * 10000);
    }
    if (arg_count != 2 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "__pascal_to_ordinal expects (integer, type).");
        return makeInt(0);
    }
    Value out = makeValueForType((VarType)AS_INTEGER(args[1]), NULL, NULL);
    if (!IS_INTLIKE(out)) {
        freeValue(&out);
        return makeInt64(AS_INTEGER(args[0]));
    }
    SET_INT_VALUE(&out, AS_INTEGER(args[0]));
    return out;
}

/* ---- CLike's and Rea's strinsert(s, pos, t) and strdelete(s, pos, n): a new
 * string with t put before position pos, or n characters removed from pos.
 * Positions follow the language's string base (1 here, as copy and pos) and
 * are clipped as Pascal's Insert and Delete clip them. ---- */

Value vmBuiltinStrInsert(VM* vm, int arg_count, Value* args) {
    char sbuf[5], tbuf[5];
    const char *s = (arg_count == 3) ? valueText(&args[0], sbuf) : NULL;
    const char *t = (arg_count == 3) ? valueText(&args[2], tbuf) : NULL;
    if (!s || !t || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "strinsert expects (string, int, string).");
        return makeString("");
    }
    long long base = frontendIsZeroBasedStrings() ? 0 : 1;
    long long pos = AS_INTEGER(args[1]);
    bool unicode = (VALUE_TYPE(args[0]) == TYPE_UNICODE_STRING || VALUE_TYPE(args[2]) == TYPE_UNICODE_STRING);
    size_t at = 0, unused = 0;
    pascalCharSpan(s, unicode, pos > base ? (size_t)(pos - base) : 0, 0, &at, &unused);
    size_t slen = strlen(s), tlen = strlen(t);
    char *buf = (char *)malloc(slen + tlen + 1);
    if (!buf) {
        runtimeError(vm, "strinsert: memory allocation failed.");
        return makeString("");
    }
    memcpy(buf, s, at);
    memcpy(buf + at, t, tlen);
    memcpy(buf + at + tlen, s + at, slen - at + 1);
    Value out = unicode ? makeUnicodeString(buf) : makeString(buf);
    free(buf);
    return out;
}

Value vmBuiltinStrDelete(VM* vm, int arg_count, Value* args) {
    char sbuf[5];
    const char *s = (arg_count == 3) ? valueText(&args[0], sbuf) : NULL;
    if (!s || !IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "strdelete expects (string, int, int).");
        return makeString("");
    }
    bool unicode = (VALUE_TYPE(args[0]) == TYPE_UNICODE_STRING);
    long long base = frontendIsZeroBasedStrings() ? 0 : 1;
    long long pos = AS_INTEGER(args[1]);
    long long count = AS_INTEGER(args[2]);
    if (pos < base || count < 1) {
        return unicode ? makeUnicodeString(s) : makeString(s);
    }
    size_t begin = 0, end = 0;
    pascalCharSpan(s, unicode, (size_t)(pos - base), (size_t)count, &begin, &end);
    size_t slen = strlen(s);
    char *buf = (char *)malloc(slen + 1);
    if (!buf) {
        runtimeError(vm, "strdelete: memory allocation failed.");
        return makeString("");
    }
    memcpy(buf, s, begin);
    memcpy(buf + begin, s + end, slen - end + 1);
    Value out = unicode ? makeUnicodeString(buf) : makeString(buf);
    free(buf);
    return out;
}

static bool resizeDynamicArrayValue(VM* vm, Value* array_value, int dimension_count,
                                    const long long* lengths);

/* Free Pascal's Copy(A, Index, Count) on a one-dimensional array: a new
 * dynamic array of Count elements starting Index elements in (0-based,
 * whatever A's low bound), each element copied as an assignment copies it.
 * Index and Count are clamped to the array, as in Free Pascal. */
static Value copyArraySlice(VM* vm, const Value* src, long long index, long long count) {
    ArrayObj* a = PSCAL_VALUE_PTR(*src, ArrayObj);
    if (!a || a->dimensions > 1) {
        runtimeError(vm, "Copy on an array takes a one-dimensional array.");
        return makeEmptyArray(TYPE_UNKNOWN, NULL);
    }
    long long len = 0;
    if (a->dimensions == 1 && a->lower_bounds && a->upper_bounds) {
        len = (long long)a->upper_bounds[0] - a->lower_bounds[0] + 1;
        if (len < 0) len = 0;
    }
    if (index < 0) index = 0;
    if (index > len) index = len;
    if (count < 0) count = 0;
    if (count > len - index) count = len - index;

    Value out = makeEmptyArray(a->element_type, a->element_type_def);
    if (count == 0) {
        return out;
    }
    if (!resizeDynamicArrayValue(vm, &out, 1, &count)) {
        freeValue(&out);
        return makeEmptyArray(a->element_type, a->element_type_def);
    }
    ArrayObj* r = PSCAL_VALUE_PTR(out, ArrayObj);
    if (a->is_packed && r->is_packed) {
        memcpy(r->raw, a->raw + index, (size_t)count);
    } else if (!a->is_packed && !r->is_packed) {
        for (long long i = 0; i < count; i++) {
            Value copy = makeCopyOfValue(&a->elements[index + i]);
            freeValue(&r->elements[i]);
            r->elements[i] = copy;
        }
    } else {
        runtimeError(vm, "Copy: the array's element storage is not supported.");
    }
    return out;
}

/* The array when v is a static array of Char with one dimension, else NULL. */
static ArrayObj *pascalCharArrayOf(const Value *v) {
    if (!v || VALUE_TYPE(*v) != TYPE_ARRAY) return NULL;
    ArrayObj *ca = PSCAL_VALUE_PTR(*v, ArrayObj);
    if (!ca || ca->is_dynamic || ca->dimensions != 1 || ca->element_type != TYPE_CHAR ||
        !ca->lower_bounds || !ca->upper_bounds || !(ca->is_packed ? ca->raw != NULL : ca->elements != NULL)) {
        return NULL;
    }
    return ca;
}

/* Free Pascal: a static array of Char stands for the string it holds, up to
 * its first #0 when it starts at index 0, else all of it. The text (malloc'd),
 * or NULL when v is not such an array (or memory ran out). */
char *pascalCharArrayText(const Value *v) {
    ArrayObj *ca = pascalCharArrayOf(v);
    if (!ca) return NULL;
    long long lower = ca->lower_bounds[0];
    long long n = (long long)ca->upper_bounds[0] - lower + 1;
    if (n < 0) n = 0;
    char *text = (char *)malloc((size_t)n + 1);
    if (!text) return NULL;
    long long len = 0;
    for (long long k = 0; k < n; k++) {
        char c = ca->is_packed ? (char)ca->raw[k] : (char)AS_CHAR(ca->elements[k]);
        if (c == '\0' && lower == 0) break;
        text[len++] = c;
    }
    text[len] = '\0';
    return text;
}

/* Text stored in a static array of Char (c := 'abc', Str, Read) fills its
 * elements from the first on and #0 the others; what is too long is cut, as in
 * Free Pascal. `view`: the target is a row of a larger array, whose storage is
 * the program's variable already. False when the target is no such array. */
bool pascalStoreTextInCharArray(VM *vm, Value *target, const char *text, size_t len, bool view) {
    ArrayObj *ca = pascalCharArrayOf(target);
    if (!ca) return false;
    if (!view && pscalStorageShares(&ca->header)) {
        vmOwnCellForWrite(vm, target);
        ca = PSCAL_VALUE_PTR(*target, ArrayObj);
    }
    long long n = (long long)ca->upper_bounds[0] - ca->lower_bounds[0] + 1;
    for (long long k = 0; k < n; k++) {
        unsigned char c = (size_t)k < len ? (unsigned char)text[k] : 0;
        if (ca->is_packed) ca->raw[k] = c;
        else ca->elements[k] = makeChar(c);
    }
    return true;
}

/* __pas_chars_of_text(s, low, high): the static array of Char a routine gets
 * for a string or a Char, `f('abc')` for f(c: TChars); without the bounds the
 * open array [0..length - 1]. */
Value vmBuiltinPascalCharsOfText(VM *vm, int arg_count, Value *args) {
    char one[2] = { 0, 0 };
    const char *text = NULL;
    size_t len = 0;
    if (arg_count >= 1 && isPascalStringType(VALUE_TYPE(args[0]))) {
        text = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";
        len = strlen(text);
    } else if (arg_count >= 1 && VALUE_TYPE(args[0]) == TYPE_CHAR) {
        one[0] = (char)AS_CHAR(args[0]);
        text = one;
        len = 1;
    } else if (arg_count >= 1) {
        return makeCopyOfValue(&args[0]);   /* an array already */
    }
    int low = 0, high = (int)len - 1;
    if (arg_count == 3 && IS_INTLIKE(args[1]) && IS_INTLIKE(args[2])) {
        low = (int)AS_INTEGER(args[1]);
        high = (int)AS_INTEGER(args[2]);
    }
    if (!text) {
        runtimeError(vm, "__pas_chars_of_text expects a string.");
        return makeVoid();
    }
    Value out = makeArrayND(1, &low, &high, TYPE_CHAR, lookupType("char"));
    pascalStoreTextInCharArray(vm, &out, text, len, true);
    return out;
}

/* __pas_open_array_value(a): a by-value open array parameter is the routine's
 * own copy. A static array argument already arrives as one; a dynamic array
 * is shared by reference, so it is copied here. */
Value vmBuiltinPascalOpenArrayValue(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "__pas_open_array_value expects 1 argument.");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) == TYPE_ARRAY) {
        ArrayObj *a = PSCAL_VALUE_PTR(args[0], ArrayObj);
        if (a && a->is_dynamic && a->dimensions == 1) {
            return copyArraySlice(vm, &args[0], 0, LLONG_MAX);
        }
    }
    return makeCopyOfValue(&args[0]);
}

Value vmBuiltinCopy(VM* vm, int arg_count, Value* args) {
    /* Free Pascal: a static array of Char stands for the string it holds (up
     * to its first #0 when it starts at 0), so Copy(chars, 1, 4) is text. */
    if (frontendIsPascal() && arg_count == 3 && VALUE_TYPE(args[0]) == TYPE_ARRAY &&
        IS_INTLIKE(args[1]) && IS_INTLIKE(args[2])) {
        char *text = pascalCharArrayText(&args[0]);
        if (text) {
            long long len = (long long)strlen(text);
            long long start = AS_INTEGER(args[1]);
            long long count = AS_INTEGER(args[2]);
            if (start < 1) start = 1;
            Value out;
            if (start > len || count <= 0) {
                out = makeString("");
            } else {
                if (count > len - start + 1) count = len - start + 1;
                text[start - 1 + count] = '\0';
                out = makeString(text + start - 1);
            }
            free(text);
            return out;
        }
    }
    if (arg_count == 3 && VALUE_TYPE(args[0]) == TYPE_ARRAY &&
        IS_INTLIKE(args[1]) && IS_INTLIKE(args[2])) {
        return copyArraySlice(vm, &args[0], AS_INTEGER(args[1]), AS_INTEGER(args[2]));
    }
    /* Free Pascal's shorter forms: Copy(A) is all of a dynamic array,
     * Copy(A, I) and Copy(S, I) everything from I on. */
    if (frontendIsPascal() && (arg_count == 1 || (arg_count == 2 && IS_INTLIKE(args[1])))) {
        if (VALUE_TYPE(args[0]) == TYPE_ARRAY) {
            return copyArraySlice(vm, &args[0], arg_count == 2 ? AS_INTEGER(args[1]) : 0, LLONG_MAX / 2);
        }
        if (arg_count == 2 && (isPascalStringType(VALUE_TYPE(args[0])) || isPascalCharType(VALUE_TYPE(args[0])))) {
            Value full[3] = { args[0], args[1], makeInt(INT32_MAX) };
            return vmBuiltinCopy(vm, 3, full);
        }
    }
    // Allow the first argument to be a char
    if (arg_count != 3 || (!isPascalStringType(VALUE_TYPE(args[0])) && !isPascalCharType(VALUE_TYPE(args[0]))) || !IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "Copy expects (String/Char, Integer, Integer).");
        return makeString("");
    }
    const char* source = NULL;
    char source_buf[5] = {0};
    if (VALUE_TYPE(args[0]) == TYPE_CHAR) {
        source_buf[0] = AS_CHAR(args[0]);
        source = source_buf;
    } else if (VALUE_TYPE(args[0]) == TYPE_WIDECHAR) {
        encodeUtf8Codepoint((uint32_t)AS_CHAR(args[0]), source_buf);
        source = source_buf;
    } else {
        source = AS_STRING(args[0]);
    }
    long long start_idx = AS_INTEGER(args[1]);
    long long count = AS_INTEGER(args[2]);

    /* `start` follows the frontend's string base: 0-based for Aether/shell,
     * 1-based for Pascal/rea/clike. Everything below works in 0-based byte and
     * codepoint offsets, so normalise once here. */
    const long long start_base = frontendIsZeroBasedStrings() ? 0 : 1;

    /* Aether lowers a Text slice `s[a..b]` to copy(s, a, b - a). A negative
     * bound is not "from the end" there: `s[-3..]` and `s[..-1]` both gave ""
     * with no message. An end before the start (`s[3..1]`) stays "". */
    /* `s[a..]` passes a count of 2^31 - 1: a start near the Int maximum
     * overflowed `start + count` into a negative "bound" the program never
     * wrote (an Aether test campaign, 2026-12-16). Past the maximum the end
     * is the maximum. */
    long long end_idx;
    if (__builtin_add_overflow(start_idx, count, &end_idx)) end_idx = count > 0 ? LLONG_MAX : LLONG_MIN;
    if (frontendIsAether() && source && (start_idx < 0 || end_idx < 0)) {
        long long bound = start_idx < 0 ? start_idx : end_idx;
        /* -1 is most often `index_of`'s answer for text that is not there:
         * `let i = index_of(line, " "); line[..i]` on a line with no space (a
         * model tester's Rust series, round 1160), which the last-n hint does
         * not fit. */
        runtimeError(vm,
                     "[ARR-003] slice bound %lld is negative: a Text slice counts from the "
                     "start, so both bounds of `s[a..b]` are 0 or more.\n"
                     "%s\n"
                     "help: see ARR-003 in the Aether guide",
                     bound,
                     bound == -1
                         ? "hint: -1 is what `index_of` gives when the text is not there: test the "
                           "index first, `if i < 0 { ... }`, and slice only when it is 0 or more."
                         : "hint: the last n characters are `s[length(s) - n..]`, and all but the "
                           "last n are `s[..length(s) - n]`.");
        return (VALUE_TYPE(args[0]) == TYPE_UNICODE_STRING) ? makeUnicodeString("") : makeString("");
    }

    if (!source || start_idx < start_base || count < 0) {
        return (VALUE_TYPE(args[0]) == TYPE_UNICODE_STRING) ? makeUnicodeString("") : makeString("");
    }

    size_t source_len = strlen(source);
    if (VALUE_TYPE(args[0]) == TYPE_UNICODE_STRING) {
        size_t source_cp_len = utf8CodepointCount(source, source_len);
        size_t start_0based = (size_t)(start_idx - start_base);
        if (start_0based >= source_cp_len) return makeUnicodeString("");

        size_t start_byte = utf8ByteOffsetForCodepointIndex(source, source_len, start_0based);
        size_t end_index = start_0based + (size_t)count;
        if (end_index > source_cp_len) {
            end_index = source_cp_len;
        }
        size_t end_byte = utf8ByteOffsetForCodepointIndex(source, source_len, end_index);
        return makeUnicodeStringLen(source + start_byte, end_byte - start_byte);
    }

    size_t start_0based = (size_t)(start_idx - start_base);
    if (start_0based >= source_len) return makeString("");

    size_t len_to_copy = count;
    if (start_0based + len_to_copy > source_len) {
        len_to_copy = source_len - start_0based;
    }

    return makeStringLen(source + start_0based, len_to_copy);
}

Value vmBuiltinTrim(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || (!builtinValueIsStringLike(&args[0]) && !isPascalCharType(VALUE_TYPE(args[0])))) {
        runtimeError(vm, "Trim expects 1 string argument.");
        return makeString("");
    }

    char char_buf[5];
    const char *source;
    if (VALUE_TYPE(args[0]) == TYPE_CHAR) {
        char_buf[0] = AS_CHAR(args[0]);
        char_buf[1] = '\0';
        source = char_buf;
    } else if (VALUE_TYPE(args[0]) == TYPE_WIDECHAR) {
        size_t n = encodeUtf8Codepoint((uint32_t)AS_CHAR(args[0]), char_buf);
        char_buf[n] = '\0';
        source = char_buf;
    } else {
        source = builtinValueToCString(&args[0]);
    }
    if (!source) {
        runtimeError(vm, "Trim expects a valid string argument.");
        return makeString("");
    }

    const unsigned char *start = (const unsigned char *)source;
    /* Free Pascal's Trim: every character up to ' ' goes, control
     * characters included. */
    while (*start != '\0' && *start <= ' ') {
        start++;
    }

    const unsigned char *end = (const unsigned char *)source + strlen(source);
    while (end > start && end[-1] <= ' ') {
        end--;
    }

    return makeStringLen((const char *)start, (size_t)(end - start));
}

Value vmBuiltinStringOfChar(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "StringOfChar expects (Char/String, Integer).");
        return makeString("");
    }

    int fill = 0;
    char encoded_fill[5] = {0};
    size_t encoded_fill_len = 0;
    bool unicode_fill = false;
    if (VALUE_TYPE(args[0]) == TYPE_CHAR) {
        fill = (unsigned char)AS_CHAR(args[0]);
        encoded_fill[0] = (char)fill;
        encoded_fill[1] = '\0';
        encoded_fill_len = 1;
    } else if (VALUE_TYPE(args[0]) == TYPE_WIDECHAR) {
        fill = AS_CHAR(args[0]);
        encoded_fill_len = encodeUtf8Codepoint((uint32_t)fill, encoded_fill);
        unicode_fill = true;
    } else if (VALUE_TYPE(args[0]) == TYPE_STRING) {
        const char *source = AS_STRING(args[0]);
        fill = (source && source[0]) ? (unsigned char)source[0] : 0;
        encoded_fill[0] = (char)fill;
        encoded_fill[1] = '\0';
        encoded_fill_len = 1;
    } else if (VALUE_TYPE(args[0]) == TYPE_UNICODE_STRING) {
        const char *source = AS_STRING(args[0]);
        uint32_t codepoint = 0;
        size_t advance = 0;
        if (source && decodeUtf8Codepoint(source, strlen(source), &codepoint, &advance)) {
            fill = (int)codepoint;
            encoded_fill_len = encodeUtf8Codepoint(codepoint, encoded_fill);
            unicode_fill = true;
        }
    } else if (IS_INTLIKE(args[0])) {
        fill = (unsigned char)AS_INTEGER(args[0]);
        encoded_fill[0] = (char)fill;
        encoded_fill[1] = '\0';
        encoded_fill_len = 1;
    } else {
        runtimeError(vm, "StringOfChar expects a character-like first argument.");
        return makeString("");
    }

    long long count = AS_INTEGER(args[1]);
    if (count <= 0) {
        return unicode_fill ? makeUnicodeString("") : makeString("");
    }
    if (fill == 0 && VALUE_TYPE(args[0]) == TYPE_CHAR && frontendIsPascal()) {
        /* The result would be '' (its text ends at the first #0). */
        runtimeError(vm, "Runtime Error: a string cannot hold #0 in PSCAL (the text would end there); use an array of Char or a byte array for data with zero bytes.");
        return makeString("");
    }

    // A string's length is an int everywhere downstream (Length, indexing),
    // and len * encoded_fill_len must not wrap: StringOfChar(chr(128512),
    // 2^62 + 1) used to malloc 5 bytes and then fill 4 * (2^62 + 1).
    if (count > INT_MAX || (unicode_fill && (size_t)count > (size_t)INT_MAX / encoded_fill_len)) {
        runtimeError(vm, "StringOfChar: count %lld is too large.", count);
        return unicode_fill ? makeUnicodeString("") : makeString("");
    }
    size_t len = (size_t)count;
    size_t total_bytes = unicode_fill ? len * encoded_fill_len : len;

    // Fill the result's own buffer directly rather than building a temporary
    // and copying it again.
    Value result = unicode_fill ? makeUnicodeStringLen(NULL, 0) : makeStringLen(NULL, 0);
    char *buffer = (char*)malloc(total_bytes + 1);
    if (!buffer) {
        freeValue(&result);
        runtimeError(vm, "StringOfChar: memory allocation failed.");
        return makeString("");
    }

    if (unicode_fill) {
        char *cursor = buffer;
        for (size_t i = 0; i < len; i++) {
            memcpy(cursor, encoded_fill, encoded_fill_len);
            cursor += encoded_fill_len;
        }
    } else {
        memset(buffer, fill, len);
    }
    buffer[total_bytes] = '\0';

    free(AS_STRING(result));
    AS_STRING(result) = buffer;
    return result;
}

// Pure flat-offset arithmetic over raw bound arrays, used only by
// resizeDynamicArrayValue's old-storage-to-new-storage copy loop below --
// deliberately not routed through computeFlatOffset (which takes a Value*
// and expects a fully-formed ArrayObj) since this needs to compute offsets
// against two different bound-array pairs (old and new) that don't have
// their own Value/ArrayObj wrappers.
static int flatOffsetFromBounds(int dims, const int* lower, const int* upper, const int* indices) {
    int offset = 0;
    int multiplier = 1;
    for (int i = dims - 1; i >= 0; i--) {
        offset += (indices[i] - lower[i]) * multiplier;
        multiplier *= (upper[i] - lower[i] + 1);
    }
    return offset;
}

// A slot SetLength adds to an array. An Aether array made from a bare `[]` the
// compiler could not type (an empty row of a nested literal, an `if` branch)
// has no element type; its grown slots are written by the append/concat
// lowering at once, so build them as makeValueForType would (a zeroed
// TYPE_UNKNOWN cell) without its "unhandled type 0 (UNKNOWN_VAR_TYPE)"
// warning, an engine internal the program cannot act on.
static Value setLengthSlotValue(VarType element_type, AST* element_type_def) {
    if (element_type == TYPE_UNKNOWN && frontendIsAether()) {
        Value v;
        memset(&v, 0, sizeof(Value));
        v.type = TYPE_UNKNOWN;
        return v;
    }
    return makeValueForType(element_type, element_type_def, NULL);
}

// Whether `address` leads into what `v` holds by value: a field of the record or an element of the static
// array in it, at any depth.
static bool valueHoldsCell(const Value* v, const Value* address) {
    if (VALUE_TYPE(*v) == TYPE_RECORD) {
        const RecordObj* r = PSCAL_VALUE_PTR(*v, RecordObj);
        for (uint32_t i = 0; r && i < r->field_count; i++) {
            const Value* cell = fieldValueStorage((FieldValue*)&r->fields[i]);
            if (cell && (cell == address || valueHoldsCell(cell, address))) return true;
        }
        return false;
    }
    const ArrayObj* a = VALUE_TYPE(*v) == TYPE_ARRAY ? PSCAL_VALUE_PTR(*v, ArrayObj) : NULL;
    if (!a || a->is_dynamic || !a->elements) return false;
    int total = calculateArrayTotalSize(v);
    if (a->is_packed) return (const uint8_t*)address >= a->raw && (const uint8_t*)address < a->raw + total;
    for (int i = 0; i < total; i++) {
        if (&a->elements[i] == address || valueHoldsCell(&a->elements[i], address)) return true;
    }
    return false;
}

// How many addresses SetLength takes along at most when it has to move the elements.
#define SETLENGTH_ADDRESSES 64

// SetLength for an array of one dimension, where it is: when only the variable holds it, and addresses that
// lead into it (VAR parameters, pointers, what a `with` works on). They go on with the same elements, as they
// do in Free Pascal while those stay where they are.
//
// A shorter array keeps its slots: Aether lowers `xs = xs[0..b]` to this, and popping a stack that way must not
// copy it. What is cut off is freed; while there are addresses it stays, for one of them may lead to it.
//
// A longer one gets twice the slots when it needs more, so n appends (`arr = arr + [x]` in Aether) move O(n)
// elements, not O(n^2). The addresses are moved along, which takes that all of them are found: those in the
// program's variables are, one kept in a record or an array is not. Then the caller makes a new array and the
// addresses stay with the old one.
//
// Every slot up to `capacity` always holds a Value that can be freed: see arrayObjDestroy. All of it is done
// under dynamic_array_refcount_mutex, under which copyDynamicArraySnapshotValue reads and retains, so nobody
// sees half of it, or comes to share the array meanwhile. The caller has a reference of its own on `a`.
static bool resizeArrayInPlace(VM* vm, ArrayObj* a, size_t old_total, size_t new_total) {
    bool packed = isPackedByteElementType(a->element_type);
    size_t slot_size = packed ? 1u : sizeof(Value);
    Value* freed = NULL;
    size_t freed_count = 0;
    ArrayObj* cut_off = NULL;
    PointerObj* found[SETLENGTH_ADDRESSES];
    size_t offset[SETLENGTH_ADDRESSES];

    pthread_mutex_lock(&dynamic_array_refcount_mutex);
    // The pins last: another thread's reference may become the pin of an address (pscalStorageCountAsPin).
    bool ok = pscalStorageShares(&a->header) == 1u;
    uint32_t addresses = atomic_load_explicit(&a->pins, memory_order_acquire);
    bool shorter = new_total < old_total;
    size_t slots = (size_t)a->capacity > old_total ? (size_t)a->capacity : old_total;
    size_t used = (size_t)a->kept_to > old_total ? (size_t)a->kept_to : old_total;
    size_t renew_from = shorter ? new_total : old_total;
    size_t renew_to = shorter && addresses ? renew_from : used;    // these slots get new contents
    bool grows = new_total > slots;
    ok = ok && (slots == 0 || a->is_packed == packed);
    if (ok && addresses && (grows || renew_to > renew_from)) {
        ok = vm && addresses <= SETLENGTH_ADDRESSES && vmFindAddressesInto(vm, a, found, addresses) == addresses;
    }
    if (ok && a->dimensions == 0) {
        if (!a->lower_bounds) a->lower_bounds = (int*)malloc(sizeof(int));
        if (!a->upper_bounds) a->upper_bounds = (int*)malloc(sizeof(int));
        ok = a->lower_bounds && a->upper_bounds;
    }
    if (ok && !packed && renew_to > renew_from) {
        freed = (Value*)malloc(sizeof(Value) * (renew_to - renew_from));
        ok = freed != NULL;
    }
    if (ok && grows) {
        for (uint32_t i = 0; i < addresses; i++) offset[i] = (size_t)((char*)found[i]->address - (char*)a->elements);
        size_t wanted = slots == 0 ? 4 : slots * 2;
        if (wanted < new_total) wanted = new_total;
        void* moved = realloc(a->elements, wanted * slot_size);
        ok = moved != NULL;
        if (ok) {
            a->elements = (Value*)moved;    // and a->raw: they are one pointer
            if (packed) memset(a->raw + slots, 0, wanted - slots);
            else for (size_t i = slots; i < wanted; i++) a->elements[i] = setLengthSlotValue(a->element_type, a->element_type_def);
            slots = wanted;
            for (uint32_t i = 0; i < addresses; i++) {
                if (!found[i]->inside_element) found[i]->address = (Value*)((char*)moved + offset[i]);
            }
        }
    }
    if (ok) {
        if (packed && renew_to > renew_from) memset(a->raw + renew_from, 0, renew_to - renew_from);
        for (size_t i = renew_from; !packed && i < renew_to; i++) {
            Value cut = a->elements[i];
            a->elements[i] = setLengthSlotValue(a->element_type, a->element_type_def);
            bool kept = false;
            for (uint32_t k = 0; k < addresses && !kept; k++) {
                kept = found[k]->inside_element && valueHoldsCell(&cut, found[k]->address);
            }
            if (!kept) {
                freed[freed_count++] = cut;
                continue;
            }
            ArrayObj* one = pscalArrayObjCreate();
            one->elements = (Value*)malloc(sizeof(Value));
            if (one->elements) {
                one->elements[0] = cut;
                one->capacity = 1;
            }
            one->cut_off = a->cut_off;
            a->cut_off = one;
        }
        if (!addresses) {
            cut_off = a->cut_off;
            a->cut_off = NULL;
        }
        a->dimensions = 1;
        a->is_packed = packed;
        a->capacity = (int)slots;
        a->kept_to = shorter && addresses ? (int)used : 0;
        a->lower_bounds[0] = a->lower_bound = 0;
        a->upper_bounds[0] = a->upper_bound = (int)new_total - 1;
    }
    pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    // A nested array among these takes the mutex itself.
    for (size_t i = 0; i < freed_count; i++) freeValue(&freed[i]);
    free(freed);
    if (cut_off) pscalObjRelease(&cut_off->header);
    return ok;
}

static bool resizeDynamicArrayValue(VM* vm,
                                    Value* array_value,
                                    int dimension_count,
                                    const long long* lengths) {
    if (!array_value || VALUE_TYPE(*array_value) != TYPE_ARRAY) {
        runtimeError(vm, "SetLength target is not an array.");
        return false;
    }
    if (dimension_count <= 0) {
        runtimeError(vm, "SetLength requires at least one dimension for arrays.");
        return false;
    }

    // VM 2.0 follow-up to dynamic_array_fresh_publish_race (pscal-core
    // f65432e): f65432e serialized this function's own release-old/
    // publish-new step (further down) against a concurrent READER's
    // copyDynamicArraySnapshotValue(), but left this function's own
    // initial read of *array_value's current ArrayObj -- used throughout
    // the rest of this function to read the array's existing
    // element_type/bounds/data for the resize -- unprotected against a
    // SECOND thread concurrently calling SetLength on the SAME array. If
    // that other thread's own publish step (the locked release+install
    // further down) runs while this thread is still reading `old`'s
    // fields, `old` can be freed out from under this thread: a genuine
    // use-after-free under concurrent-writer stress, not just the
    // reader/writer case f65432e covered.
    //
    // Retaining `old` here (matching copyDynamicArraySnapshotValue's own
    // retain-under-lock convention) gives this thread its OWN
    // independent reference, so `old` stays alive for the rest of this
    // function regardless of what a concurrent SetLength does to the
    // live cell. This retain is deliberately separate from -- and
    // released separately from -- the cell's own reference: the publish
    // step below no longer assumes the cell still holds `old` (another
    // thread may already have replaced it there), it re-reads the
    // cell's CURRENT content under lock and releases THAT, and only
    // then does this function release its own defensive retain of
    // `old`. Not a whole-function lock: the dimension_count > 1
    // recursive call further down only ever touches its own freshly
    // allocated, not-yet-published elements, never this outer
    // array_value cell, and by the time that recursion happens this
    // retain's own lock has long since been released -- so it cannot
    // deadlock against this (pthread_mutex_lock here is not reentrant).
    pthread_mutex_lock(&dynamic_array_refcount_mutex);
    ArrayObj* old = PSCAL_VALUE_PTR(*array_value, ArrayObj);
    if (old) pscalObjRetain(&old->header);
    pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    if (!old) {
        runtimeError(vm, "SetLength target is not an array.");
        return false;
    }

    VarType element_type = old->element_type;
    AST* element_type_def = old->element_type_def;
    bool use_packed = isPackedByteElementType(element_type);
    bool is_dynamic = old->is_dynamic;

    // The rows of `array of array of T` one by one, each where it is. While other threads run, the new array is
    // made on the side and put in place whole (below).
    if (element_type == TYPE_ARRAY && dimension_count > 1 && !vmProgramHasThreads(vm)) {
        pscalObjRelease(&old->header);
        if (!resizeDynamicArrayValue(vm, array_value, 1, lengths)) return false;
        ArrayObj* rows = PSCAL_VALUE_PTR(*array_value, ArrayObj);
        for (long long i = 0; i < lengths[0]; i++) {
            if (!resizeDynamicArrayValue(vm, &rows->elements[i], dimension_count - 1, lengths + 1)) return false;
        }
        return true;
    }

    // An array whose elements are arrays (`array of array of T`) is itself
    // one-dimensional: SetLength(a, n, m) gives `a` n elements and then sizes
    // each of them to m (the recursion further down). Shaping `a` as an n*m
    // 2-D array as well allocated n*m inner arrays (SetLength(a, 300, 300)
    // built 90,000 rows) and rejected re-dimensioning an array first sized
    // with SetLength(a, n).
    int own_dims = (element_type == TYPE_ARRAY && dimension_count > 1) ? 1 : dimension_count;

    if (old->dimensions > 0 && old->dimensions != own_dims) {
        runtimeError(vm, "SetLength dimension count (%d) does not match existing array (%d).",
                     own_dims,
                     old->dimensions);
        pscalObjRelease(&old->header);
        return false;
    }

    int* new_lower = (int*)malloc(sizeof(int) * own_dims);
    int* new_upper = (int*)malloc(sizeof(int) * own_dims);
    if (!new_lower || !new_upper) {
        if (new_lower) free(new_lower);
        if (new_upper) free(new_upper);
        runtimeError(vm, "SetLength: memory allocation failed for array bounds.");
        pscalObjRelease(&old->header);
        return false;
    }

    size_t new_total = 1;
    bool saw_zero = false;
    for (int i = 0; i < own_dims; ++i) {
        long long len = lengths[i];
        if (len < 0) {
            runtimeError(vm, "SetLength: array length must be non-negative.");
            free(new_lower);
            free(new_upper);
            pscalObjRelease(&old->header);
            return false;
        }
        if (len == 0) {
            new_lower[i] = 0;
            new_upper[i] = -1;
            saw_zero = true;
        } else {
            if (len > INT_MAX) {
                runtimeError(vm, "SetLength: array length exceeds supported range.");
                free(new_lower);
                free(new_upper);
                pscalObjRelease(&old->header);
                return false;
            }
            new_lower[i] = 0;
            new_upper[i] = (int)len - 1;
            if (!saw_zero) {
                if (new_total > SIZE_MAX / (size_t)len) {
                    runtimeError(vm, "SetLength: requested array size is too large.");
                    free(new_lower);
                    free(new_upper);
                    pscalObjRelease(&old->header);
                    return false;
                }
                new_total *= (size_t)len;
            }
        }
    }

    if (saw_zero) {
        new_total = 0;
    }

    size_t old_total = 0;
    int* old_lower_bounds = old->lower_bounds;
    int* old_upper_bounds = old->upper_bounds;
    Value* old_array_val = old->elements;
    unsigned char* old_array_raw = old->raw;
    bool old_array_is_packed = old->is_packed;
    if (old->dimensions > 0 && old_lower_bounds && old_upper_bounds) {
        old_total = 1;
        for (int i = 0; i < old->dimensions; ++i) {
            int span = old_upper_bounds[i] - old_lower_bounds[i] + 1;
            if (span <= 0) {
                old_total = 0;
                break;
            }
            old_total *= (size_t)span;
        }
    }

    if (dimension_count == 1 && !old->view_of && is_dynamic && old->dimensions <= 1 &&
        (old_total == 0 || (old_lower_bounds && old_lower_bounds[0] == 0)) &&
        resizeArrayInPlace(vm, old, old_total, new_total)) {
        free(new_lower);
        free(new_upper);
        pscalObjRelease(&old->header);
        return true;
    }
    // Shared with another variable, or an allocation failed and left `old` as it was: a new array, which
    // still has the old one's bounds and contents from above.

    Value* new_elements = NULL;
    unsigned char* new_raw = NULL;
    int* copy_lower = NULL;
    int* copy_upper = NULL;
    int* copy_indices = NULL;
    if (new_total > 0) {
        if (use_packed) {
            new_raw = (unsigned char*)calloc(new_total, sizeof(unsigned char));
            if (!new_raw) {
                runtimeError(vm, "SetLength: memory allocation failed for packed array contents.");
                goto setlength_cleanup_failure;
            }
        } else {
            new_elements = (Value*)malloc(sizeof(Value) * new_total);
            if (!new_elements) {
                runtimeError(vm, "SetLength: memory allocation failed for array contents.");
                goto setlength_cleanup_failure;
            }

            for (size_t i = 0; i < new_total; ++i) {
                new_elements[i] = setLengthSlotValue(element_type, element_type_def);
            }
        }

        if (old_total > 0 && old_lower_bounds && old_upper_bounds &&
            old->dimensions == own_dims &&
            ((use_packed && (old_array_raw || old_array_val)) ||
             (!use_packed && old_array_val))) {
            copy_lower = (int*)malloc(sizeof(int) * own_dims);
            copy_upper = (int*)malloc(sizeof(int) * own_dims);
            if (!copy_lower || !copy_upper) {
                runtimeError(vm, "SetLength: memory allocation failed while preserving array contents.");
                goto setlength_cleanup_failure;
            }

            bool has_overlap = true;
            for (int i = 0; i < own_dims; ++i) {
                int overlap_low = old_lower_bounds[i] > new_lower[i] ?
                                  old_lower_bounds[i] : new_lower[i];
                int overlap_high = old_upper_bounds[i] < new_upper[i] ?
                                   old_upper_bounds[i] : new_upper[i];
                if (overlap_high < overlap_low) {
                    has_overlap = false;
                    break;
                }
                copy_lower[i] = overlap_low;
                copy_upper[i] = overlap_high;
            }

            if (has_overlap) {
                copy_indices = (int*)malloc(sizeof(int) * own_dims);
                if (!copy_indices) {
                    runtimeError(vm, "SetLength: memory allocation failed while preserving array contents.");
                    goto setlength_cleanup_failure;
                }

                for (int i = 0; i < own_dims; ++i) {
                    copy_indices[i] = copy_lower[i];
                }

                while (true) {
                    int old_offset = flatOffsetFromBounds(own_dims, old_lower_bounds, old_upper_bounds, copy_indices);
                    int new_offset = flatOffsetFromBounds(own_dims, new_lower, new_upper, copy_indices);
                    if (use_packed) {
                        unsigned char byte = 0;
                        if (old_array_is_packed && old_array_raw) {
                            byte = old_array_raw[old_offset];
                        } else if (old_array_val) {
                            byte = valueToByte(&old_array_val[old_offset]);
                        }
                        new_raw[new_offset] = byte;
                    } else {
                        freeValue(&new_elements[new_offset]);
                        new_elements[new_offset] = makeCopyOfValue(&old_array_val[old_offset]);
                    }

                    int dim = own_dims - 1;
                    while (dim >= 0) {
                        if (copy_indices[dim] < copy_upper[dim]) {
                            copy_indices[dim]++;
                            break;
                        }
                        copy_indices[dim] = copy_lower[dim];
                        --dim;
                    }
                    if (dim < 0) {
                        break;
                    }
                }
            }
        }
    }

    if (element_type == TYPE_ARRAY && dimension_count > 1 && new_elements) {
        for (size_t i = 0; i < new_total; ++i) {
            if (!resizeDynamicArrayValue(vm, &new_elements[i], dimension_count - 1, lengths + 1)) {
                goto setlength_cleanup_failure;
            }
        }
    }

    if (copy_indices) {
        free(copy_indices);
        copy_indices = NULL;
    }
    if (copy_lower) {
        free(copy_lower);
        copy_lower = NULL;
    }
    if (copy_upper) {
        free(copy_upper);
        copy_upper = NULL;
    }

    // Always allocate a fresh ArrayObj wrapper rather than mutating `old`
    // in place: a dynamic array's ArrayObj can be shared (refcount > 1)
    // with other Values holding the SAME pointer, and mutating it in
    // place would make this SetLength visible through every alias instead
    // of just this one. pscalObjRelease below reproduces the pre-4e/4f
    // "decrement if shared, actually free storage if this was the last
    // owner" behavior without this function needing to know which case
    // applies -- see core/types.h's ArrayObj comment.
    ArrayObj* new_obj = pscalArrayObjCreate();
    new_obj->element_type = element_type;
    new_obj->element_type_def = element_type_def;
    new_obj->is_packed = use_packed;
    new_obj->is_dynamic = is_dynamic;
    new_obj->dimensions = own_dims;
    new_obj->lower_bounds = new_lower;
    new_obj->upper_bounds = new_upper;
    new_obj->lower_bound = (own_dims >= 1) ? new_lower[0] : 0;
    new_obj->upper_bound = (own_dims >= 1) ? new_upper[0] : -1;
    if (new_total > 0) {
        if (use_packed) {
            new_obj->raw = new_raw;
        } else {
            new_obj->elements = new_elements;
        }
    }

    // VM 2.0 follow-up to dynamic_array_fresh_publish_race (pscal-core
    // dbac64a): that fix serializes replaceValueCell()'s whole-value
    // reassignment against copyDynamicArraySnapshotValue()'s retain-under-
    // lock read, but SetLength's in-place resize publishes a fresh ArrayObj
    // through this exact same array_value cell via a completely different,
    // previously-unlocked path. Without the same two mutexes (same order:
    // value_cell_mutex, then dynamic_array_refcount_mutex, per
    // core/utils.h's dynamic_array_refcount_mutex comment), a concurrent
    // reader's snapshot/bounds read can retain `old` right as it's being
    // released here, or dereference it just after release frees its
    // storage -- both confirmed as real heap-corruption crashes under
    // concurrent SetLength()/read stress.
    //
    // f65432e follow-up (two-writer case): re-read the cell's CURRENT
    // ArrayObj here rather than assuming it is still `old` -- a second
    // thread racing this same SetLength() may already have published its
    // own new_obj into this cell before this thread got here. Releasing
    // whatever is actually installed right now (not necessarily `old`)
    // is what keeps the cell's own reference-count bookkeeping balanced
    // regardless of which thread's resize reaches this step first; this
    // function's own defensive retain of `old` (top of function) is then
    // released separately below, independent of that outcome.
    pthread_mutex_lock(&value_cell_mutex);
    pthread_mutex_lock(&dynamic_array_refcount_mutex);
    ArrayObj* current = PSCAL_VALUE_PTR(*array_value, ArrayObj);
    if (current) {
        pscalObjRelease(&current->header);
    }
    pscalValueSetHeapPtrBits(array_value, new_obj);
    pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    pthread_mutex_unlock(&value_cell_mutex);
    pscalObjRelease(&old->header);

    return true;

setlength_cleanup_failure:
    if (copy_indices) {
        free(copy_indices);
    }
    if (copy_lower) {
        free(copy_lower);
    }
    if (copy_upper) {
        free(copy_upper);
    }
    if (new_elements) {
        for (size_t i = 0; i < new_total; ++i) {
            freeValue(&new_elements[i]);
        }
        free(new_elements);
    }
    if (new_raw) {
        free(new_raw);
    }
    free(new_lower);
    free(new_upper);
    pscalObjRelease(&old->header);
    return false;
}

Value vmBuiltinSetlength(VM* vm, int arg_count, Value* args) {
    if (arg_count < 2 || VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "SetLength expects a pointer target followed by length arguments.");
        return makeVoid();
    }

    Value* target = (Value*)AS_POINTER(args[0]);
    if (!target) {
        runtimeError(vm, "SetLength received a nil pointer.");
        return makeVoid();
    }

    if (VALUE_TYPE(*target) != TYPE_ARRAY) {
        if (arg_count != 2 || !IS_INTLIKE(args[1])) {
            runtimeError(vm, "SetLength expects (var string, integer).");
            return makeVoid();
        }

        long long new_len = AS_INTEGER(args[1]);
        if (new_len < 0) new_len = 0;

        if (!isPascalStringType(VALUE_TYPE(*target))) {
            runtimeError(vm, "SetLength expects a string or dynamic array target.");
            return makeVoid();
        }

        // The buffer is replaced inside the target's StringObj below, which
        // copies of the variable (and a string literal it was assigned from)
        // may share by reference count: unshare it first.
        vmOwnCellForWrite(vm, target);

        /* A string[N] keeps its cap: it is cut to N, and its buffer keeps
         * room for N because later stores write it in place. */
        int fixed_cap = (VALUE_TYPE(*target) == TYPE_STRING) ? STRING_MAX_LENGTH(*target) : -1;
        if (fixed_cap > 0 && new_len > fixed_cap) new_len = fixed_cap;

        size_t alloc_len = (size_t)new_len;
        size_t copy_len = 0;
        bool unicode_target = (VALUE_TYPE(*target) == TYPE_UNICODE_STRING);

        if (unicode_target) {
            const char *src = AS_STRING(*target) ? AS_STRING(*target) : "";
            size_t src_len = strlen(src);
            size_t src_cp_len = utf8CodepointCount(src, src_len);
            size_t copy_cp_len = src_cp_len;
            if (copy_cp_len > (size_t)new_len) {
                copy_cp_len = (size_t)new_len;
            }
            copy_len = utf8ByteOffsetForCodepointIndex(src, src_len, copy_cp_len);
            alloc_len = copy_len + (((size_t)new_len > copy_cp_len) ? ((size_t)new_len - copy_cp_len) : 0);
        }

        if (fixed_cap > 0 && (size_t)fixed_cap > alloc_len) alloc_len = (size_t)fixed_cap;
        char* new_buf = (char*)calloc(alloc_len + 1, 1);
        if (!new_buf) {
            runtimeError(vm, "SetLength: memory allocation failed.");
            return makeVoid();
        }

        if (AS_STRING(*target)) {
            if (!unicode_target) {
                copy_len = strlen(AS_STRING(*target));
                if (copy_len > (size_t)new_len) copy_len = (size_t)new_len;
            }
            memcpy(new_buf, AS_STRING(*target), copy_len);
            free(AS_STRING(*target));
        }

        if ((size_t)new_len > (unicode_target ? utf8CodepointCount(new_buf, copy_len) : copy_len)) {
            size_t fill_len = unicode_target
                ? ((size_t)new_len - utf8CodepointCount(new_buf, copy_len))
                : ((size_t)new_len - copy_len);
            memset(new_buf + copy_len, ' ', fill_len);
            copy_len += fill_len;
        }
        new_buf[copy_len] = '\0';

        AS_STRING(*target) = new_buf;
        STRING_MAX_LENGTH(*target) = fixed_cap > 0 ? fixed_cap : -1;
        return makeVoid();
    }

    // VM 2.0 follow-up to dynamic_array_fresh_publish_race (pscal-core
    // f65432e / this fix): this back-fill (for a target whose element type
    // wasn't yet known, e.g. from an inferred/generic declaration) reads
    // *target's ArrayObj fields and, if still unset, mutates them in place
    // -- unprotected, both the read and the later mutate race a SECOND
    // thread's concurrent SetLength() on the SAME array publishing (and
    // freeing the old) ArrayObj via resizeDynamicArrayValue below, exactly
    // like that function's own now-fixed initial read did (confirmed via
    // Tests/vm_thread_stress/setlength_concurrent_writers_race.pas hitting
    // a use-after-free HERE, not in resizeDynamicArrayValue, under ASan).
    // Each of the two dereferences below re-fetches *target's CURRENT
    // ArrayObj fresh under dynamic_array_refcount_mutex rather than
    // trusting a pointer captured before or across makeValueForType()'s
    // (lock-free) work, so neither can observe a torn read or a freed
    // ArrayObj; value_cell_mutex is not needed here since this block only
    // ever mutates fields of whatever ArrayObj *target currently points
    // to, never swaps *target's own pointer bits the way
    // replaceValueCell/resizeDynamicArrayValue's publish step does.
    bool needs_type_backfill;
    {
        pthread_mutex_lock(&dynamic_array_refcount_mutex);
        ArrayObj *target_array = PSCAL_VALUE_PTR(*target, ArrayObj);
        needs_type_backfill = target_array &&
            (target_array->element_type == TYPE_UNKNOWN || target_array->element_type == TYPE_VOID ||
             target_array->element_type_def == NULL) &&
            PTR_BASE_TYPE_NODE(args[0]) != NULL;
        pthread_mutex_unlock(&dynamic_array_refcount_mutex);
    }
    if (needs_type_backfill) {
        Value typed_template = makeValueForType(TYPE_ARRAY, PTR_BASE_TYPE_NODE(args[0]), NULL);
        if (VALUE_TYPE(typed_template) == TYPE_ARRAY) {
            pthread_mutex_lock(&dynamic_array_refcount_mutex);
            ArrayObj *target_array = PSCAL_VALUE_PTR(*target, ArrayObj);
            if (target_array) {
                if (target_array->element_type == TYPE_UNKNOWN || target_array->element_type == TYPE_VOID) {
                    target_array->element_type = ARRAY_ELEMENT_TYPE(typed_template);
                }
                if (target_array->element_type_def == NULL) {
                    target_array->element_type_def = ARRAY_ELEMENT_TYPE_DEF(typed_template);
                }
                target_array->is_packed = ARRAY_IS_PACKED(typed_template);
            }
            pthread_mutex_unlock(&dynamic_array_refcount_mutex);
        }
        freeValue(&typed_template);
    }

    int dimension_count = arg_count - 1;
    long long* lengths = (long long*)malloc(sizeof(long long) * (size_t)dimension_count);
    if (!lengths) {
        runtimeError(vm, "SetLength: memory allocation failed.");
        return makeVoid();
    }

    for (int i = 0; i < dimension_count; ++i) {
        if (!IS_INTLIKE(args[i + 1])) {
            free(lengths);
            runtimeError(vm, "SetLength dimension arguments must be integers.");
            return makeVoid();
        }
        lengths[i] = AS_INTEGER(args[i + 1]);
    }

    if (!resizeDynamicArrayValue(vm, target, dimension_count, lengths)) {
        free(lengths);
        return makeVoid();
    }

    free(lengths);
    return makeVoid();
}

Value vmBuiltinRealtostr(VM* vm, int arg_count, Value* args) {
    /* An Aether Int widens to Real; `real_to_text(n)` stopped here, though every
     * other builtin with a Real parameter takes one (2026-12-02). */
    if (arg_count != 1 ||
        !(isRealType(VALUE_TYPE(args[0])) ||
          (frontendIsAether() && isIntegerFamilyType(VALUE_TYPE(args[0]))))) {
        runtimeError(vm, "RealToStr expects 1 real argument.");
        return makeString("");
    }
    if (frontendIsAether()) {
        char buffer[128];
        pscalFormatRealRepr((double)AS_REAL(args[0]), buffer, sizeof(buffer)); /* D74 */
        return makeString(buffer);
    }
    // "%Lf" of a large real runs to hundreds of digits (1e300 is 308 of
    // them); a fixed 128-byte buffer silently cut it short.
    char *text = builtinAsprintf("%Lf", AS_REAL(args[0]));
    if (!text) {
        runtimeError(vm, "RealToStr failed to format value.");
        return makeString("");
    }
    Value result = makeString(text);
    free(text);
    return result;
}

static bool appendFormatResultChunk(char** buffer, size_t* length, size_t* capacity, const char* text) {
    if (!buffer || !length || !capacity || !text) {
        return false;
    }
    size_t add_len = strlen(text);
    size_t needed = *length + add_len + 1;
    if (needed > *capacity) {
        size_t new_capacity = (*capacity == 0) ? DEFAULT_STRING_CAPACITY : *capacity;
        while (new_capacity < needed) {
            new_capacity *= 2;
        }
        char* resized = (char*)realloc(*buffer, new_capacity);
        if (!resized) {
            return false;
        }
        *buffer = resized;
        *capacity = new_capacity;
    }
    memcpy(*buffer + *length, text, add_len + 1);
    *length += add_len;
    return true;
}

/* x >= 0 in fixed point with `prec` decimals, rounded as Free Pascal rounds
 * it: from the value's 15 significant decimal digits, half away from zero
 * (99999.95 with one decimal is 100000.0, where printf's binary rounding
 * gives 99999.9). A malloc'd string. */
static char* pascalFixedDecimal(long double x, int prec) {
    if (prec < 0) prec = 0;
    if (prec > 30) prec = 30;
    char e[64];
    snprintf(e, sizeof(e), "%.14Le", x);          /* d.dddddddddddddde+XX */
    char dig[17];
    int nd = 0;
    const char* c = e;
    for (; *c && *c != 'e' && *c != 'E'; c++) {
        if (isdigit((unsigned char)*c) && nd < 15) dig[nd++] = *c;
    }
    int ex = (*c == 'e' || *c == 'E') ? atoi(c + 1) : 0;
    if (nd == 0 || x == 0) { nd = 1; dig[0] = '0'; ex = 0; }
    int point = ex + 1;                           /* digits before the point */
    int keep = point + prec;                      /* digits that are printed */
    char buf[128];
    if (keep < 0) {
        memset(dig, '0', 15); nd = 15; point = 1; keep = 1 + prec;
        dig[0] = '0';
    } else if (keep < nd) {
        bool up = dig[keep] >= '5';
        nd = keep;
        for (int k = nd - 1; up && k >= 0; k--) {
            if (dig[k] == '9') { dig[k] = '0'; } else { dig[k]++; up = false; }
        }
        if (up) {                                 /* 9.99 -> 10.0 */
            memmove(dig + 1, dig, (size_t)nd);
            dig[0] = '1'; nd++; point++; keep++;
        }
    }
    size_t b = 0;
    if (point <= 0) {
        buf[b++] = '0';
    } else {
        for (int k = 0; k < point && b < sizeof(buf) - 40; k++) buf[b++] = k < nd ? dig[k] : '0';
    }
    if (prec > 0) {
        buf[b++] = '.';
        for (int k = 0; k < prec && b < sizeof(buf) - 2; k++) {
            int at = point + k;
            buf[b++] = (at >= 0 && at < nd) ? dig[at] : '0';
        }
    }
    buf[b] = '\0';
    return strdup(buf);
}

/* A field of a record value, by name; NULL when it has none. */
static const Value *fmtRecordField(const Value *v, const char *name) {
    if (!v || VALUE_TYPE(*v) != TYPE_RECORD || !AS_RECORD(*v)) return NULL;
    const RecordObj *r = PSCAL_VALUE_PTR(*v, RecordObj);
    for (uint32_t i = 0; i < r->field_count; i++) {
        if (r->fields[i].name && strcasecmp(r->fields[i].name, name) == 0)
            return fieldValueStorageConst(&r->fields[i]);
    }
    return NULL;
}

/* The argument a TVarRec (an `array of const` element) holds, or v itself. */
static Value fmtVarRecValue(const Value *v) {
    const Value *vt = fmtRecordField(v, "vtype");
    if (!vt || !IS_INTLIKE(*vt)) return *v;
    static const struct { int vtype; const char *field; bool deref; } kinds[] = {
        {0, "vinteger", false}, {1, "vboolean", false}, {2, "vchar", false}, {3, "vextended", true},
        {4, "vstring", true}, {5, "vpointer", false}, {6, "vpchar", false}, {9, "vwidechar", false},
        {11, "vansistring", false}, {12, "vcurrency", true}, {15, "vwidestring", false},
        {16, "vint64", true}, {17, "vqword", true}, {18, "vunicodestring", false},
    };
    long long k = AS_INTEGER(*vt);
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (kinds[i].vtype != k) continue;
        const Value *f = fmtRecordField(v, kinds[i].field);
        if (!f) return *v;
        if (kinds[i].deref) {
            const Value *target = VALUE_TYPE(*f) == TYPE_POINTER ? (const Value *)AS_POINTER(*f) : NULL;
            return target ? *target : *f;
        }
        return *f;
    }
    return *v;
}

Value vmBuiltinFormat(VM* vm, int arg_count, Value* args) {
    if (arg_count < 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "Format expects a format string followed by values.");
        return makeString("");
    }
    /* Format(Fmt, Args) with an `array of const` parameter: its elements are
     * the values (read only, so shallow copies do). */
    if (frontendIsPascal() && arg_count == 2 && VALUE_TYPE(args[1]) == TYPE_ARRAY) {
        ArrayObj *a = PSCAL_VALUE_PTR(args[1], ArrayObj);
        long long n = a && !a->is_packed && a->elements ? calculateArrayTotalSize(&args[1]) : -1;
        if (n >= 0) {
            Value *flat = (Value *)calloc((size_t)n + 1, sizeof(Value));
            if (!flat) {
                runtimeError(vm, "Format: memory allocation failed.");
                return makeString("");
            }
            flat[0] = args[0];
            bool nested = false;
            for (long long i = 0; i < n; i++) {
                flat[i + 1] = fmtVarRecValue(&a->elements[i]);
                if (VALUE_TYPE(flat[i + 1]) == TYPE_ARRAY) nested = true;
            }
            Value out = nested ? makeVoid() : vmBuiltinFormat(vm, (int)n + 1, flat);
            free(flat);
            if (nested) {
                runtimeError(vm, "Format: an argument is an array.");
                return makeString("");
            }
            return out;
        }
    }

    const char* fmt = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";
    size_t flen = strlen(fmt);
    int arg_index = 1;
    char* result = NULL;
    size_t result_len = 0;
    size_t result_cap = 0;

    if (!appendFormatResultChunk(&result, &result_len, &result_cap, "")) {
        runtimeError(vm, "Format: memory allocation failed.");
        return makeString("");
    }

    for (size_t i = 0; i < flen; ++i) {
        if (fmt[i] != '%') {
            char literal[2] = { fmt[i], '\0' };
            if (!appendFormatResultChunk(&result, &result_len, &result_cap, literal)) {
                free(result);
                runtimeError(vm, "Format: memory allocation failed.");
                return makeString("");
            }
            continue;
        }

        if (i + 1 < flen && fmt[i + 1] == '%') {
            if (!appendFormatResultChunk(&result, &result_len, &result_cap, "%")) {
                free(result);
                runtimeError(vm, "Format: memory allocation failed.");
                return makeString("");
            }
            ++i;
            continue;
        }

        size_t j = i + 1;
        /* Free Pascal's "%n:" picks argument n (from 0); later conversions
         * go on from the one after it. */
        if (frontendIsPascal()) {
            size_t k = j;
            int index = 0;
            while (k < flen && isdigit((unsigned char)fmt[k])) {
                index = builtinPrintfAccumDigit(index, fmt[k]);
                ++k;
            }
            if (k > j && k < flen && fmt[k] == ':') {
                arg_index = index + 1;
                j = k + 1;
            }
        }
        if (arg_index >= arg_count) {
            free(result);
            runtimeError(vm, "Format: not enough arguments for format string.");
            return makeString("");
        }

        char flags[16];
        size_t flag_len = 0;
        while (j < flen && strchr("-+ #0", fmt[j]) != NULL && flag_len + 1 < sizeof(flags)) {
            flags[flag_len++] = fmt[j++];
        }
        flags[flag_len] = '\0';

        /* A '*' width or precision takes the next argument, an integer. */
        bool width_specified = false;
        int width = 0;
        if (j < flen && fmt[j] == '*') {
            if (arg_index + 1 >= arg_count || !IS_INTLIKE(args[arg_index])) {
                free(result);
                runtimeError(vm, "Format: '*' needs an integer argument followed by a value.");
                return makeString("");
            }
            width_specified = true;
            width = (int)AS_INTEGER(args[arg_index++]);
            if (width < 0) {
                /* A negative width left-aligns, as in C. */
                width = -width;
                if (flag_len + 1 < sizeof(flags) && !strchr(flags, '-')) {
                    flags[flag_len++] = '-';
                    flags[flag_len] = '\0';
                }
            }
            ++j;
        }
        while (j < flen && isdigit((unsigned char)fmt[j])) {
            width_specified = true;
            width = builtinPrintfAccumDigit(width, fmt[j]);
            ++j;
        }

        int precision = -1;
        if (j < flen && fmt[j] == '.') {
            ++j;
            precision = 0;
            if (j < flen && fmt[j] == '*') {
                if (arg_index + 1 >= arg_count || !IS_INTLIKE(args[arg_index])) {
                    free(result);
                    runtimeError(vm, "Format: '*' needs an integer argument followed by a value.");
                    return makeString("");
                }
                precision = (int)AS_INTEGER(args[arg_index++]);
                if (precision < 0) precision = -1;
                ++j;
            }
            while (j < flen && isdigit((unsigned char)fmt[j])) {
                precision = builtinPrintfAccumDigit(precision, fmt[j]);
                ++j;
            }
        }

        // Length modifiers are accepted and skipped: the spec handed to the C
        // library is rebuilt below with the one matching the argument this
        // code passes (see builtinPrintfCLength).
        const char* length_mods = "hlLjzt";
        while (j < flen && strchr(length_mods, fmt[j]) != NULL) {
            ++j;
        }

        char spec = (j < flen) ? fmt[j] : '\0';
        char fmtbuf[64];
        {
            const char *c_length = builtinPrintfCLength(spec);
            int n = 0;
            if (width_specified && precision >= 0) {
                n = snprintf(fmtbuf, sizeof(fmtbuf), "%%%s%d.%d%s%c", flags, width, precision, c_length, spec);
            } else if (width_specified) {
                n = snprintf(fmtbuf, sizeof(fmtbuf), "%%%s%d%s%c", flags, width, c_length, spec);
            } else if (precision >= 0) {
                n = snprintf(fmtbuf, sizeof(fmtbuf), "%%%s.%d%s%c", flags, precision, c_length, spec);
            } else {
                n = snprintf(fmtbuf, sizeof(fmtbuf), "%%%s%s%c", flags, c_length, spec);
            }
            if (n < 0 || (size_t)n >= sizeof(fmtbuf)) {
                fmtbuf[0] = '\0';
            }
        }

        // Each piece is sized to its own result: a fixed 255-byte buffer cut
        // Format('%s', [s]) to 255 characters and truncated any wide field.
        char* piece = NULL;
        Value v = args[arg_index++];

        /* Free Pascal's Format: %e, %f, %g, %n and %m are FloatToStrF
         * (exponent with `precision` digits, fixed and number with
         * `precision` decimals, general, currency), padded to the width;
         * %x is upper case, as fpc writes hex. */
        if (frontendIsPascal() && spec && strchr("eEfFgGnNmM", spec)) {
            double rv = isRealType(VALUE_TYPE(v)) ? (double)AS_REAL(v) : (double)AS_INTEGER(v);
            char lower = (char)tolower((unsigned char)spec);
            char *text = NULL;
            switch (lower) {
                case 'e': text = pscalFpcFloatToStrF(rv, 1, precision, 3); break;
                case 'f': text = pscalFpcFloatToStrF(rv, 2, 9999, precision); break;
                case 'g': text = pscalFpcFloatToStrF(rv, 0, precision, 3); break;
                case 'n': text = pscalFpcFloatToStrF(rv, 3, 9999, precision); break;
                default:  text = pscalFpcFloatToStrF(rv, 4, 9999, precision >= 0 ? precision : pscalFpcCurrencyDecimals()); break;
            }
            if (text) {
                bool left = strchr(flags, '-') != NULL;
                piece = builtinAsprintf(left ? "%-*s" : "%*s", width_specified ? width : 0, text);
                free(text);
            }
            if (!piece) {
                free(result);
                runtimeError(vm, "Format: could not format argument %d.", arg_index - 1);
                return makeString("");
            }
            bool appended_f = appendFormatResultChunk(&result, &result_len, &result_cap, piece);
            free(piece);
            if (!appended_f) {
                free(result);
                runtimeError(vm, "Format: memory allocation failed.");
                return makeString("");
            }
            i = j;
            continue;
        }
        if (frontendIsPascal() && spec == 'x') {
            char *xp = strrchr(fmtbuf, 'x');
            if (xp) *xp = 'X';
            spec = 'X';
        }

        switch (spec) {
            case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
                long long s = 0LL;
                if (isIntlikeType(VALUE_TYPE(v)) || VALUE_TYPE(v) == TYPE_BOOLEAN || VALUE_TYPE(v) == TYPE_CHAR || VALUE_TYPE(v) == TYPE_ENUM) {
                    s = AS_INTEGER(v);
                }
                bool is_unsigned = (spec == 'u' || spec == 'o' || spec == 'x' || spec == 'X');
                if (is_unsigned) {
                    piece = builtinAsprintf(fmtbuf, (unsigned long long)s);
                } else {
                    piece = builtinAsprintf(fmtbuf, s);
                }
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                long double rv = isRealType(VALUE_TYPE(v)) ? AS_REAL(v) : (long double)AS_INTEGER(v);
                piece = builtinAsprintf(fmtbuf, rv);
                break;
            }
            case 'c': {
                if ((VALUE_TYPE(v) == TYPE_WIDECHAR || isPascalStringType(VALUE_TYPE(v))) && fmtbuf[0]) {
                    char letter[5];   /* "x", or a letter of several bytes */
                    fmtbuf[strlen(fmtbuf) - 1] = 's';
                    piece = builtinAsprintf(fmtbuf, valueText(&v, letter));
                    break;
                }
                char ch = (VALUE_TYPE(v) == TYPE_CHAR) ? AS_CHAR(v) : (char)AS_INTEGER(v);
                piece = builtinAsprintf(fmtbuf, (unsigned int)(unsigned char)ch);
                break;
            }
            case 's': {
                char char_text[8] = {0};
                const char* sv = "";
                if (isPascalStringType(VALUE_TYPE(v)) && AS_STRING(v)) {
                    sv = AS_STRING(v);
                } else if (VALUE_TYPE(v) == TYPE_CHAR) {
                    char_text[0] = (char)AS_CHAR(v);
                    sv = char_text;
                } else if (VALUE_TYPE(v) == TYPE_WIDECHAR) {
                    encodeUtf8Codepoint((uint32_t)AS_CHAR(v), char_text);
                    sv = char_text;
                }
                piece = builtinAsprintf(fmtbuf, sv);
                break;
            }
            case 'n': case 'N': {
                /* Free Pascal's %n: fixed point (2 decimals unless given) with
                 * a thousands separator in the integer part: 1234.5 -> 1,234.50. */
                long double rv = isRealType(VALUE_TYPE(v)) ? AS_REAL(v) : (long double)AS_INTEGER(v);
                bool neg = rv < 0;
                char* digits = pascalFixedDecimal(neg ? -rv : rv, precision >= 0 ? precision : 2);
                if (!digits) break;
                if (neg && strspn(digits, "0.") == strlen(digits)) neg = false;   /* -0.00 is 0.00 */
                size_t dlen = strlen(digits);
                const char* dot = strchr(digits, '.');
                size_t int_len = dot ? (size_t)(dot - digits) : dlen;
                char* grouped = (char*)malloc(dlen + int_len / 3 + 2);
                if (!grouped) { free(digits); break; }
                size_t g = 0;
                if (neg) grouped[g++] = '-';
                for (size_t k = 0; k < int_len; k++) {
                    if (k > 0 && (int_len - k) % 3 == 0) grouped[g++] = ',';
                    grouped[g++] = digits[k];
                }
                memcpy(grouped + g, digits + int_len, dlen - int_len + 1);
                free(digits);
                bool left = strchr(flags, '-') != NULL;
                piece = builtinAsprintf(left ? "%-*s" : "%*s", width_specified ? width : 0, grouped);
                free(grouped);
                break;
            }
            default: {
                free(result);
                runtimeError(vm, "Format: the conversion '%%%c' is not supported.", spec ? spec : '?');
                return makeString("");
            }
        }

        if (!piece) {
            free(result);
            runtimeError(vm, "Format: could not format argument %d.", arg_index - 1);
            return makeString("");
        }
        bool appended = appendFormatResultChunk(&result, &result_len, &result_cap, piece);
        free(piece);
        if (!appended) {
            free(result);
            runtimeError(vm, "Format: memory allocation failed.");
            return makeString("");
        }
        i = j;
    }

    Value out = makeString(result ? result : "");
    free(result);
    return out;
}

Value vmBuiltinFormatfloat(VM* vm, int arg_count, Value* args) {
    /* Free Pascal's FormatFloat(pattern, value); other front ends keep
     * (number, places) and refuse a string. */
    if (frontendIsPascal() && arg_count == 2 && vmArgIsText(&args[0]) && IS_NUMERIC(args[1])) {
        double x = isRealType(VALUE_TYPE(args[1])) ? (double)AS_REAL(args[1]) : (double)AS_INTEGER(args[1]);
        const char *pattern = AS_STRING(args[0]);
        char *err = NULL;
        char *text = pscalFpcFormatFloat(pattern, x, &err);
        if (!text) {
            runtimeError(vm, "FormatFloat: %s.", err ? err : "out of memory");
            free(err);
            return makeString("");
        }
        Value out = makeString(text);
        free(text);
        return out;
    }
    if (arg_count < 1 || arg_count > 2 || !IS_NUMERIC(args[0])) {
        runtimeError(vm, "FormatFloat expects (numeric [, integer precision]).");
        return makeString("");
    }

    long double value = isRealType(VALUE_TYPE(args[0])) ? AS_REAL(args[0]) : (long double)AS_INTEGER(args[0]);

    int precision = PASCAL_DEFAULT_FLOAT_PRECISION;
    if (arg_count == 2) {
        if (!IS_INTLIKE(args[1])) {
            runtimeError(vm, "FormatFloat precision must be an integer.");
            return makeString("");
        }
        long long requested = AS_INTEGER(args[1]);
        if (requested < 0) {
            requested = 0;
        } else if (requested > 18) {
            requested = 18;
        }
        precision = (int)requested;
    }

    char fmt[16];
    snprintf(fmt, sizeof(fmt), "%%.%dLf", precision);

    // Sized to the result: FormatFloat(1e200, 2) is 204 characters, which a
    // fixed 128-byte buffer turned into a runtime error.
    char *buffer = builtinAsprintf(fmt, value);
    if (!buffer) {
        runtimeError(vm, "FormatFloat failed to format value.");
        return makeString("");
    }

    Value result = makeString(buffer);
    free(buffer);
    return result;
}

Value vmBuiltinParamcount(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "ParamCount expects 0 arguments.");
        return makeInt64(0);
    }
    /*
     * ParamCount should reflect the number of command line parameters as an
     * integer.  Since the VM now supports multiple integer widths, use the
     * widest standard signed integer to avoid inadvertent promotion to a
     * floating type or other category.
     */
    return makeInt64(gParamCount);
}

Value vmBuiltinParamstr(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "ParamStr expects 1 integer argument.");
        return makeString("");
    }
    long long idx = AS_INTEGER(args[0]);
    if (idx < 0 || idx > gParamCount) {
         return makeString("");
    }
    if (idx == 0) {
        /* The program's own path, as Free Pascal gives its executable's. */
        return makeString(gProgramPath ? gProgramPath : "");
    }
    return makeString(gParamValues[idx -1]);
}

Value vmBuiltinWherex(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "WhereX expects 0 arguments.");
        return makeInt(1);
    }
    int r, c;
    if (getCursorPosition(&r, &c) == 0) {
        return makeInt(c - gWindowLeft + 1);
    }
    return makeInt(1); // Default on error
}

Value vmBuiltinWherey(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "WhereY expects 0 arguments.");
        return makeInt(1);
    }
    int r, c;
    if (getCursorPosition(&r, &c) == 0) {
        return makeInt(r - gWindowTop + 1);
    }
    return makeInt(1); // Default on error
}

// --- Terminal helper for VM input routines ---
static struct termios vm_orig_termios;
static int vm_termios_saved = 0;
static pthread_mutex_t vm_term_mutex = PTHREAD_MUTEX_INITIALIZER;

static _Thread_local int vm_raw_mode = 0;
static _Thread_local int vm_alt_screen_depth = 0; // Track nested alternate screen buffers

/* What the signal handlers put back, captured outside signal context. A
 * handler may only make async-signal-safe calls (tcsetattr, write, sigaction,
 * raise, _exit): the old one ran vmAtExitCleanup, which takes vm_term_mutex
 * (a deadlock if the signal lands while it is held), fcloses the fx journal
 * and calls getenv/fprintf. Set with vm_term_mutex held. */
static struct termios g_vm_signal_termios;
static volatile sig_atomic_t g_vm_signal_termios_valid = 0;

static void vmNoteSignalTermios(void) {
    if (!g_vm_signal_termios_valid) {
        g_vm_signal_termios = vm_orig_termios;
        atomic_signal_fence(memory_order_seq_cst);
        g_vm_signal_termios_valid = 1;
    }
}

typedef struct {
    char fg[32];
    char bg[32];
    int valid;
} VmColorState;

#define VM_COLOR_STACK_MAX 16
static _Thread_local VmColorState vm_color_stack[VM_COLOR_STACK_MAX];
static _Thread_local int vm_color_stack_depth = 0;
// _Atomic (not plain volatile sig_atomic_t): set from vmSignalHandler
// (actual SIGINT handler context, so only lock-free atomic ops are safe
// here) but also read/cleared from ordinary multi-threaded code
// (pscalRuntimeConsumeSigint(), called concurrently by TaskSpawn'd worker
// VMs) -- volatile alone only guarantees signal-safety within one thread,
// not cross-thread visibility/ordering. atomic_int is still async-signal-
// safe for a lock-free type (C11 7.17.4) while fixing the cross-thread race.
// Not static: the VM's instruction loop reads these three inline through
// runtime_signal_flags.h.
atomic_int g_vm_sigint_seen = 0;
static atomic_int g_vm_sigint_pipe[2] = {-1, -1};
static pthread_once_t g_vm_sigint_pipe_once = PTHREAD_ONCE_INIT;
atomic_bool g_vm_interrupt_broadcast = false;
atomic_bool g_vm_suspend_requested = false;
/* Set when a cursor-position probe (getCursorPosition) gave up before its
 * ESC[row;colR reply arrived, so the reply may still turn up in the input;
 * the next canonical read flushes pending input only in that case. */
static PSCAL_THREAD_LOCAL atomic_bool g_vm_dsr_reply_pending = false;
static void vmDrainSigintFd(int fd, bool is_host);

static void vmEnableRawMode(void); // Forward declaration
static void vmSetupTermHandlers(void);
static void vmRegisterRestoreHandlers(void);
static void vmPushColorState(void);
static void vmPopColorState(void);
static void vmRestoreColorState(void);
static int vmQueryColor(const char *query, char *dest, size_t dest_size);
static void vmAtExitCleanup(void);

static pthread_key_t vm_thread_cleanup_key;
static pthread_once_t vm_thread_cleanup_key_once = PTHREAD_ONCE_INIT;
static pthread_once_t vm_restore_once = PTHREAD_ONCE_INIT;

static void vmRestoreTerminal(void);
static int vmTcgetattr(int fd, struct termios *term);
static int vmTcsetattr(int fd, int optional_actions, const struct termios *term);
static bool vmTermiosIsRaw(const struct termios *term);

/* What vm_thread_cleanup_key holds, for its destructor: on Darwin the thread's
 * _Thread_local values already read as zero there, and in the app its vproc
 * is gone too, so stdin no longer names its terminal. */
typedef struct {
    bool raw;
    struct termios restore;
#if defined(PSCAL_TARGET_IOS)
    VProcTerminalHold *tty;
#endif
} VmThreadTerm;

/* A thread that set up the terminal handlers is exiting (killed, or a worker
 * as its pool shuts down). It undoes raw mode it set itself, if the terminal
 * is still raw, and nothing else: this used to run the whole exit cleanup, so
 * any worker thread finishing ended the process-wide fx record/replay session
 * and took the terminal out of raw mode under the main thread. The
 * process-level cleanup belongs to vmExitWithCleanup and the atexit handler. */
static void vmThreadCleanup(void *arg) {
    VmThreadTerm *term = (VmThreadTerm *)arg;
    /* No vm_term_mutex: this uses only its own record, and a thread cancelled
     * while it held the mutex would never end. */
    if (term->raw) {
        struct termios current;
#if defined(PSCAL_TARGET_IOS)
        if (vprocTerminalHoldFetchTermios(term->tty, &current) && vmTermiosIsRaw(&current)) {
            (void)vprocTerminalHoldApplyTermios(term->tty, &term->restore);
        }
#else
        if (vmTcgetattr(STDIN_FILENO, &current) == 0 && vmTermiosIsRaw(&current)) {
            (void)vmTcsetattr(STDIN_FILENO, TCSANOW, &term->restore);
        }
#endif
    }
#if defined(PSCAL_TARGET_IOS)
    vprocTerminalHoldRelease(term->tty);
#endif
    free(term);
}

static void vmCreateThreadKey(void) {
    pthread_key_create(&vm_thread_cleanup_key, vmThreadCleanup);
}

/* This thread's record, made on first use; NULL when out of memory. */
static VmThreadTerm *vmThreadTerm(void) {
    pthread_once(&vm_thread_cleanup_key_once, vmCreateThreadKey);
    VmThreadTerm *term = (VmThreadTerm *)pthread_getspecific(vm_thread_cleanup_key);
    if (!term) {
        term = (VmThreadTerm *)calloc(1, sizeof(*term));
        if (term && pthread_setspecific(vm_thread_cleanup_key, term) != 0) {
            free(term);
            term = NULL;
        }
    }
    return term;
}

/* Called with vm_term_mutex held wherever vm_raw_mode changes, so the
 * destructor knows too, and where the terminal goes back to. */
static void vmNoteRawMode(bool raw) {
    vm_raw_mode = raw ? 1 : 0;
    VmThreadTerm *term = vmThreadTerm();
    if (!term) {
        return;
    }
    term->raw = raw;
#if defined(PSCAL_TARGET_IOS)
    vprocTerminalHoldRelease(term->tty);
    term->tty = raw ? vprocTerminalHold(STDIN_FILENO) : NULL;
#endif
    if (raw) {
        term->restore = vm_orig_termios;
    }
}

static int vmTcgetattr(int fd, struct termios *term) {
    int res;
#if defined(PSCAL_TARGET_IOS)
    /* No terminal, no modes: ENOTTY, as on Linux. The fallbacks below reach the session's
     * terminal, and changing it for a program reading a pipe from a pipeline not in the
     * foreground (`... | pascal key.pas` in a script) stopped the whole job with SIGTTOU. */
    if (vprocIsattyShim(fd) != 1) {
        errno = ENOTTY;
        return -1;
    }
    if (term) {
#if defined(TIOCGETA)
        do {
            res = vprocIoctlShim(fd, TIOCGETA, term);
        } while (res < 0 && errno == EINTR);
        if (res == 0) {
            return 0;
        }
#endif
#if defined(TCGETS)
        do {
            res = vprocIoctlShim(fd, TCGETS, term);
        } while (res < 0 && errno == EINTR);
        if (res == 0) {
            return 0;
        }
#endif
        if (vprocSessionStdioFetchTermios(fd, term)) {
            return 0;
        }
    }
#endif
    do {
        res = tcgetattr(fd, term);
    } while (res < 0 && errno == EINTR);
    return res;
}

static int vmTcsetattr(int fd, int optional_actions, const struct termios *term) {
    int res;
#if defined(PSCAL_TARGET_IOS)
    /* No terminal, no modes: ENOTTY, as on Linux. The fallbacks below reach the session's
     * terminal, and changing it for a program reading a pipe from a pipeline not in the
     * foreground (`... | pascal key.pas` in a script) stopped the whole job with SIGTTOU. */
    if (vprocIsattyShim(fd) != 1) {
        errno = ENOTTY;
        return -1;
    }
    int cmd = 0;
#if defined(TCSETS)
    switch (optional_actions) {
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
    switch (optional_actions) {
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
    if (cmd != 0) {
        do {
            res = vprocIoctlShim(fd, (unsigned long)cmd, (void *)term);
        } while (res < 0 && errno == EINTR);
        if (res == 0) {
            return 0;
        }
    }
    if (vprocSessionStdioApplyTermios(fd, optional_actions, term)) {
        return 0;
    }
#endif
    do {
        res = tcsetattr(fd, optional_actions, term);
    } while (res < 0 && errno == EINTR);
    return res;
}

static bool vmTermiosIsRaw(const struct termios *term) {
    if (!term) {
        return false;
    }
    return (term->c_lflag & (ICANON | ECHO)) == 0;
}

static bool vmTermiosDebugEnabled(void) {
    return (getenv("PSCALI_TOOL_DEBUG") != NULL) || (getenv("PSCALI_VPROC_DEBUG") != NULL);
}

static void vmLogTermios(const char *tag, const struct termios *term) {
    if (!vmTermiosDebugEnabled() || !tag || !term) {
        return;
    }
    fprintf(stderr,
            "[termios] %s lflag=0x%lx iflag=0x%lx oflag=0x%lx cflag=0x%lx vmin=%u vtime=%u verase=0x%02x raw=%d icanon=%d echo=%d icrnl=%d\n",
            tag,
            (unsigned long)term->c_lflag,
            (unsigned long)term->c_iflag,
            (unsigned long)term->c_oflag,
            (unsigned long)term->c_cflag,
            (unsigned int)term->c_cc[VMIN],
            (unsigned int)term->c_cc[VTIME],
            (unsigned int)term->c_cc[VERASE],
            vmTermiosIsRaw(term) ? 1 : 0,
            (term->c_lflag & ICANON) ? 1 : 0,
            (term->c_lflag & ECHO) ? 1 : 0,
            (term->c_iflag & ICRNL) ? 1 : 0);
}

static void vmRestoreTerminal(void) {
    pthread_mutex_lock(&vm_term_mutex);
    if (!vm_termios_saved) {
        if (vmTcgetattr(STDIN_FILENO, &vm_orig_termios) == 0) {
            vm_termios_saved = 1;
            vmNoteSignalTermios();
        }
    }

    if (vm_termios_saved) {
        /* A thread that made the terminal raw puts back what it found; another
         * one goes back to the base of the last terminal made raw. */
        const struct termios *target = &vm_orig_termios;
        VmThreadTerm *mine = vm_raw_mode ? (VmThreadTerm *)pthread_getspecific(vm_thread_cleanup_key) : NULL;
        if (mine && mine->raw) {
            target = &mine->restore;
        }
        if (vmTermiosDebugEnabled()) {
            vmLogTermios("restore target", target);
        }
        bool should_restore = vm_raw_mode;
        struct termios current;
        if (vmTcgetattr(STDIN_FILENO, &current) == 0) {
            vmLogTermios("restore current", &current);
            if ((current.c_lflag & (ICANON | ECHO)) != (target->c_lflag & (ICANON | ECHO))) {
                should_restore = true;
            }
        } else if (vmTermiosDebugEnabled()) {
            fprintf(stderr, "[termios] restore get failed errno=%d\n", errno);
        }
        if (should_restore) {
            if (vmTermiosDebugEnabled()) {
                fprintf(stderr, "[termios] restore apply raw_mode=%d\n", vm_raw_mode);
            }
            if (vmTcsetattr(STDIN_FILENO, TCSANOW, target) == 0) {
                vmNoteRawMode(false);
                vmLogTermios("restore applied", target);
            } else if (vmTermiosDebugEnabled()) {
                fprintf(stderr, "[termios] restore set failed errno=%d\n", errno);
            }
        } else if (vmTermiosDebugEnabled()) {
            fprintf(stderr, "[termios] restore skipped raw_mode=%d\n", vm_raw_mode);
        }
    } else if (vmTermiosDebugEnabled()) {
        fprintf(stderr, "[termios] restore skipped (termios not saved)\n");
    }
    pthread_mutex_unlock(&vm_term_mutex);
}

// Query terminal for current color (OSC 10/11) and store result in dest
/* Wait up to the OSC-response timeout for stdin to become readable. Returns
 * false on timeout or error, meaning the terminal is not going to answer. */
static bool vmQueryColorWaitReadable(int fd) {
    /* 500 ms, which matches the VTIME=5 intent above. In steps: a call that a signal breaks off may
     * come back at once each time. */
    for (int step = 0; step < 50; ++step) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 10);
        if (rc > 0)
            return (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
        if (rc < 0 && errno != EINTR)
            return false;
    }
    return false; /* terminal did not answer */
}

static int vmQueryColor(const char *query, char *dest, size_t dest_size) {
    struct termios oldt, raw;
    char buf[64];
    size_t i = 0;
    char ch;

    // The query goes out on stdout and the reply comes back on stdin, so both
    // must be the terminal; with stdout redirected the query would only land
    // in the output.
    if (!pscalRuntimeStdinIsInteractive() || !pscalRuntimeStdoutIsInteractive())
        return -1;

    if (vmTcgetattr(STDIN_FILENO, &oldt) < 0)
        return -1;

    raw = oldt;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 5; // 0.5s timeout

    if (vmTcsetattr(STDIN_FILENO, TCSANOW, &raw) < 0) {
        vmTcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        return -1;
    }

    if (write(STDOUT_FILENO, query, strlen(query)) == -1) {
        vmTcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        return -1;
    }

    /* VMIN=0/VTIME=5 bounds this read on a real tty, but stdin here can be a
     * vproc session PTY whose read shim waits on a condition variable and
     * ignores VMIN/VTIME. A terminal that never answers the OSC query -- the
     * app's hterm session, for one -- would block the program forever before
     * it executed a single statement. Gate every read on poll() so the wait is
     * bounded no matter which read path is underneath. */
    while (i < sizeof(buf) - 1) {
        if (!vmQueryColorWaitReadable(STDIN_FILENO))
            break;
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n <= 0)
            break;
        if (ch == '\a')
            break; // BEL terminator
        if (ch == '\x1B') {
            if (!vmQueryColorWaitReadable(STDIN_FILENO))
                break;
            ssize_t n2 = read(STDIN_FILENO, &ch, 1);
            if (n2 <= 0)
                break;
            if (ch == '\\')
                break; // ESC \ terminator
            buf[i++] = '\x1B';
        }
        buf[i++] = ch;
    }
    buf[i] = '\0';

    vmTcsetattr(STDIN_FILENO, TCSANOW, &oldt);

    char *p = strchr(buf, ';');
    if (!p)
        return -1;
    p++;
    strncpy(dest, p, dest_size - 1);
    dest[dest_size - 1] = '\0';
    return 0;
}

// Save current terminal foreground and background colors
static void vmPushColorState(void) {
    if (vm_color_stack_depth >= VM_COLOR_STACK_MAX)
        return;
    VmColorState *cs = &vm_color_stack[vm_color_stack_depth];
    cs->valid = 0;
    if (vmQueryColor("\x1B]10;?\x07", cs->fg, sizeof(cs->fg)) == 0 &&
        vmQueryColor("\x1B]11;?\x07", cs->bg, sizeof(cs->bg)) == 0) {
        cs->valid = 1;
    }
    vm_color_stack_depth++;
}

static void vmPopColorState(void) {
    if (vm_color_stack_depth > 1)
        vm_color_stack_depth--;
}

// Restore terminal colors from the top of the stack
static void vmRestoreColorState(void) {
    if (vm_color_stack_depth == 0)
        return;
    VmColorState *cs = &vm_color_stack[vm_color_stack_depth - 1];
    if (!cs->valid)
        return;
    char seq[64];
    int len = snprintf(seq, sizeof(seq), "\x1B]10;%s\x07", cs->fg);
    if (len > 0) {
        if (write(STDOUT_FILENO, seq, len) != len) {
            perror("vmRestoreColorState: write fg");
        }
    }
    len = snprintf(seq, sizeof(seq), "\x1B]11;%s\x07", cs->bg);
    if (len > 0) {
        if (write(STDOUT_FILENO, seq, len) != len) {
            perror("vmRestoreColorState: write bg");
        }
    }
}

// atexit handler: restore terminal settings and ensure cursor visibility
static void vmAtExitCleanup(void) {
    pscalRuntimeVmFlushOutput();
#if !defined(PSCAL_TARGET_IOS)
    vmLeaveOutputPipes();
#endif
    pscalFxEndSession();
    vmRestoreTerminal();
    if (pscalRuntimeStdoutIsInteractive()) {
        const char show_cursor[] = "\x1B[?25h"; // Ensure cursor is visible
        if (write(STDOUT_FILENO, show_cursor, sizeof(show_cursor) - 1) != (ssize_t)(sizeof(show_cursor) - 1)) {
            perror("vmAtExitCleanup: write show_cursor");
        }
        if (gTerminalScrollsRows) {
            gTerminalScrollsRows = 0;
            if (write(STDOUT_FILENO, kScrollWholeScreen, sizeof(kScrollWholeScreen) - 1) < 0) {
                perror("vmAtExitCleanup: write scroll region");
            }
        }
        if (vm_color_stack_depth > 0)
            vm_color_stack_depth = 1; // Restore base screen colors
        vmRestoreColorState();
    }
}

#if !defined(PSCAL_TARGET_IOS)
/* Put the terminal back the way the program found it, from signal context:
 * the saved termios and a visible cursor, nothing that is not
 * async-signal-safe. */
static void vmSignalRestoreTerminal(void) {
    if (g_vm_signal_termios_valid) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &g_vm_signal_termios);
    }
    if (isatty(STDOUT_FILENO)) {
        static const char show_cursor[] = "\x1B[?25h";
        (void)!write(STDOUT_FILENO, show_cursor, sizeof(show_cursor) - 1);
        if (gTerminalScrollsRows) {
            (void)!write(STDOUT_FILENO, kScrollWholeScreen, sizeof(kScrollWholeScreen) - 1);
        }
    }
}

// Signal handler to ensure terminal state is restored on interrupts.
static void vmSignalHandler(int signum) {
    if (signum == SIGINT) {
        const int before = errno;
        atomic_store(&g_vm_sigint_seen, 1);
        const int told = atomic_load(&g_vm_sigint_pipe[1]);
        if (told >= 0) {
            char c = 'i';
            (void)!write(told, &c, 1);
        }
        if (!frontendIsShell()) {
            vmLetGoOfPipes(true);
        }
        errno = before;
        return;
    }
    vmTakeOutputBack();
    vmSignalRestoreTerminal();
    _exit(128 + signum);
}

/* A crash (SIGSEGV, SIGBUS, SIGABRT) is not turned into a plain exit any
 * more: that hid it (exit status 139 with no core dump, and no report from
 * a sanitizer whose handler this one had replaced). The terminal is restored
 * and the signal goes on to whatever handled it before -- the default action
 * or a sanitizer -- with its original details: a hardware fault re-faults on
 * return, a sent signal is raised again. */
static struct sigaction g_vm_prev_segv_action;
static struct sigaction g_vm_prev_bus_action;
static struct sigaction g_vm_prev_abrt_action;

static void vmFatalSignalHandler(int signum, siginfo_t *info, void *context) {
    (void)context;
    vmSignalRestoreTerminal();
    const struct sigaction *prev = (signum == SIGSEGV) ? &g_vm_prev_segv_action
                                 : (signum == SIGBUS)  ? &g_vm_prev_bus_action
                                                       : &g_vm_prev_abrt_action;
    (void)sigaction(signum, prev, NULL);
#if defined(__APPLE__)
    /* Darwin fills in a SIGSEGV sent with kill() exactly like a fault
     * (si_code SEGV_ACCERR, si_pid 0), so the two cannot be told apart.
     * With the default action behind us, raising is right for both (a real
     * fault's raised signal is delivered at the faulting instruction as this
     * handler returns). A handler behind us (a sanitizer) needs the fault's
     * own details, so a fault is left to re-fault into it; a signal sent
     * from outside is then absorbed once. */
    (void)info;
    bool hardware_fault = (signum == SIGSEGV || signum == SIGBUS) &&
                          prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN;
#else
    bool hardware_fault = (signum == SIGSEGV || signum == SIGBUS) && info && info->si_code > 0;
#endif
    if (!hardware_fault) {
        (void)raise(signum);
    }
}

/* A shell keeps its own for the signals it sees to: its traps and the end of a line hang on them. */
static void vmCatchSignal(int signum, const struct sigaction *action) {
    struct sigaction now;
    if (frontendIsShell() && sigaction(signum, NULL, &now) == 0 && now.sa_handler != SIG_DFL) {
        return;
    }
    (void)sigaction(signum, action, NULL);
}
#endif

static void vmRegisterRestoreHandlers(void) {
    atexit(vmAtExitCleanup);
    /* In the app each program finds a signal on its own task, and the terminal is its tab's. */
#if !defined(PSCAL_TARGET_IOS)
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = vmSignalHandler;
    sigemptyset(&sa.sa_mask);
    vmCatchSignal(SIGINT, &sa);
    vmCatchSignal(SIGTERM, &sa);
    vmCatchSignal(SIGQUIT, &sa);

    struct sigaction fatal;
    memset(&fatal, 0, sizeof(fatal));
    fatal.sa_sigaction = vmFatalSignalHandler;
    sigemptyset(&fatal.sa_mask);
    // SA_ONSTACK: a stack overflow can only be handled on an alternate
    // signal stack (a sanitizer installs one).
    fatal.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &fatal, &g_vm_prev_segv_action);
    sigaction(SIGBUS, &fatal, &g_vm_prev_bus_action);
    sigaction(SIGABRT, &fatal, &g_vm_prev_abrt_action);
#endif
}

static void vmSetupTermHandlers(void) {
    (void)vmThreadTerm();

    pthread_mutex_lock(&vm_term_mutex);
    if (!vm_termios_saved) {
        if (vmTcgetattr(STDIN_FILENO, &vm_orig_termios) == 0) {
            vm_termios_saved = 1;
            vmNoteSignalTermios();
        }
    }
    pthread_mutex_unlock(&vm_term_mutex);

    pthread_once(&vm_restore_once, vmRegisterRestoreHandlers);
}

static void init_pipe_once(void);

static void vmEnsureSigintPipe(void) {
    pthread_once(&g_vm_sigint_pipe_once, init_pipe_once);
}

static void init_pipe_once(void) {
    int ends[2] = {-1, -1};
#if defined(PSCAL_TARGET_IOS)
    const bool made = vprocHostPipeUnowned(ends) == 0;
#else
    const bool made = pipe(ends) == 0;
    /* Out of the way of the numbers that a shell's scripts use: after `exec 3<> fifo` the shell would have
     * read that instead, for ever. */
    for (int i = 0; made && i < 2; ++i) {
        const int high = fcntl(ends[i], F_DUPFD, 64);
        if (high >= 0) {
            close(ends[i]);
            ends[i] = high;
        }
    }
#endif
    for (int i = 0; made && i < 2; ++i) {
        (void)fcntl(ends[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(ends[i], F_SETFL, O_NONBLOCK);
        atomic_store(&g_vm_sigint_pipe[i], ends[i]); /* a signal handler may look at any moment */
    }
}

static void vmDrainSigintFd(int fd, bool is_host) {
    if (fd < 0) {
        return;
    }
    // Force non-blocking to avoid wedging on drained host pipes.
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && !(flags & O_NONBLOCK)) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    while (true) {
        int pending = 0;
        if (ioctl(fd, FIONREAD, &pending) != 0) {
            pending = 0;
        }
        char drain[64];
        size_t want = (pending > (int)sizeof(drain)) ? sizeof(drain)
                                                     : (pending > 0 ? (size_t)pending : sizeof(drain));
#if defined(PSCAL_TARGET_IOS)
        ssize_t n = is_host ? vprocHostRead(fd, drain, want)
                            : read(fd, drain, want);
#else
        (void)is_host;
        ssize_t n = read(fd, drain, want);
#endif
        if (n > 0) {
            continue;
        }
        if (n == 0) {
            break; // pipe closed
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
}

// The process has caught a SIGINT itself. In the app that is a debugger's or a test's, whose shell runs
// on the host's terminal: it goes to that terminal's foreground group, as the key would.
void pscalRuntimeRequestSigint(void) {
#if defined(PSCAL_TARGET_IOS)
    bool dbg = (getenv("PSCALI_TOOL_DEBUG") != NULL) || (getenv("PSCALI_VPROC_DEBUG") != NULL);
    bool from_vproc = (vprocCurrent() != NULL);
    int shell_pid = -1;
    int shell_pgid = -1;
    int sid = -1;
    int fg_pgid = -1;
    (void)vprocGetShellJobControlState(&shell_pid, &shell_pgid, &sid, &fg_pgid);
    bool delivered_to_foreground = false;
    if (!from_vproc && shell_pid > 0 && fg_pgid > 0) {
        errno = 0;
        int rc = vprocKillLive(-fg_pgid, SIGINT);
        int kill_errno = errno;
        if (rc == 0) {
            delivered_to_foreground = true;
        }
        if (dbg) {
            fprintf(stderr, "[sigint] routed-to-fg shell=%d shell_pgid=%d sid=%d fg=%d rc=%d errno=%d\n",
                    shell_pid, shell_pgid, sid, fg_pgid, rc, kill_errno);
        }
    }
    if (dbg && shell_pid > 0) {
        fprintf(stderr,
                "[sigint] shell=%d shell_pgid=%d sid=%d fg=%d delivered_fg=%d from_vproc=%d\n",
                shell_pid, shell_pgid, sid, fg_pgid, delivered_to_foreground ? 1 : 0, from_vproc ? 1 : 0);
    }
    /* The program or the shell finds it on its task (vprocTakeInterrupt). The flags below are one for
     * the whole app: raised as well, they ended a program of another tab, or that tab's shell took them. */
    if (delivered_to_foreground) {
        return;
    }
#endif
    vmEnsureSigintPipe();
    atomic_store(&g_vm_sigint_seen, 1);
    atomic_store(&g_vm_interrupt_broadcast, true);
    if (g_vm_sigint_pipe[1] >= 0) {
        char c = 'i';
#if defined(PSCAL_TARGET_IOS)
        (void)vprocHostWrite(g_vm_sigint_pipe[1], &c, 1);
#else
        (void)write(g_vm_sigint_pipe[1], &c, 1);
#endif
    }
}

int pscalRuntimeCurrentForegroundPgid(void) {
#if defined(PSCAL_TARGET_IOS)
    int fg_pgid = -1;
    if (vprocGetShellJobControlState(NULL, NULL, NULL, &fg_pgid) && fg_pgid > 0) {
        return fg_pgid;
    }
#endif
    return -1;
}

bool pscalRuntimeSigintPending(void) {
    if (atomic_load(&g_vm_sigint_seen) != 0) {
        return true;
    }
    if (atomic_load(&g_vm_interrupt_broadcast)) {
        return true;
    }
    return false;
}

bool pscalRuntimeSigtstpPending(void) {
    return atomic_load(&g_vm_suspend_requested);
}

bool pscalRuntimeInterruptFlag(void) {
    return atomic_load(&g_vm_interrupt_broadcast);
}

void pscalRuntimeClearInterruptFlag(void) {
    atomic_store(&g_vm_interrupt_broadcast, false);
}

bool pscalRuntimeConsumeSigint(void) {
    vmEnsureSigintPipe();
    bool seen = atomic_exchange(&g_vm_sigint_seen, 0) != 0;
    int fd = g_vm_sigint_pipe[0];
    if (fd >= 0) {
        char drain[64];
        while (true) {
            ssize_t n;
#if defined(PSCAL_TARGET_IOS)
            n = vprocHostRead(fd, drain, sizeof(drain));
#else
            n = read(fd, drain, sizeof(drain));
#endif
            if (n > 0) {
                seen = true;
                continue;
            }
            if (n == 0) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            break;
        }
    }
    if (seen) {
        atomic_store(&g_vm_interrupt_broadcast, false);
    }
    return seen;
}

bool pscalRuntimeConsumeSigtstp(void) {
    return atomic_exchange(&g_vm_suspend_requested, false);
}

/* Whether this program's group is the terminal's foreground group, or stdin is no terminal
 * with one. Changing a terminal from the background stops the job with SIGTTOU. */
static bool vmTerminalIsOurs(void) {
#if defined(PSCAL_TARGET_IOS)
    const pid_t foreground = vprocTcgetpgrpShim(STDIN_FILENO);
    return foreground <= 0 || foreground == vprocGetpgrpShim();
#else
    const pid_t foreground = tcgetpgrp(STDIN_FILENO);
    return foreground <= 0 || foreground == getpgrp();
#endif
}

/* Whether what a program writes to stdout goes out with each call that writes it: yes on a
 * terminal, as Free Pascal's Output and C's line-buffered stdout show it there; no to a pipe
 * or a file, which keeps its buffer. -1 until the run's first write asks, so a write to a
 * pipe asks the system once per run, not once per call. */
static PSCAL_PER_THREAD int gVmStdoutFlushEachWrite = -1;

bool vmStdoutFlushEachWrite(void) {
    if (gVmStdoutFlushEachWrite < 0) {
        gVmStdoutFlushEachWrite = pscalRuntimeStdoutIsInteractive() ? 1 : 0;
    }
    return gVmStdoutFlushEachWrite == 1;
}

FILE* pscalRuntimeVmOutput(void) {
    return stdout;
}

void vmResetStdoutFlushMode(void) {
    gVmStdoutFlushEachWrite = -1;
}

/* The builtins that ask for single keys or for a place on the screen, in order. A program that calls one has
 * the terminal out of line mode while it runs, as with Free Pascal's Crt: what is typed isn't shown, and a key
 * needs no Enter. Any other program finds the terminal as every program does: what is typed while it works is
 * shown and can be corrected, and Ctrl-D ends its input. Each read used to leave line mode for all of them,
 * and a Ctrl-D typed before the next one was a character: the program waited for ever. */
static const char *const kScreenBuiltins[] = {
    "biwherex", "biwherey", "cursoroff", "cursoron", "deline", "delline", "gotoxy", "hidecursor", "insline", "keypressed",
    "pollkeyany", "popscreen", "pushscreen", "readkey", "restorecursor", "savecursor", "showcursor", "wherex",
    "wherey", "window",
};

static int vmCompareBuiltinName(const void *name, const void *entry) {
    return strcasecmp((const char *)name, *(const char *const *)entry);
}

static bool vmProgramCalls(BytecodeChunk *chunk, const char *const *names, size_t count) {
    for (int offset = 0, length; offset < chunk->count; offset += length > 0 ? length : 1) {
        length = getInstructionLength(chunk, offset);
        const int at = chunk->code[offset] == CALL_BUILTIN ? 1 : chunk->code[offset] == CALL_BUILTIN_PROC ? 3 : 0;
        if (!at || offset + at + 1 >= chunk->count) {
            continue;
        }
        const int index = chunk->code[offset + at] << 8 | chunk->code[offset + at + 1];
        if (index >= chunk->constants_count || VALUE_TYPE(chunk->constants[index]) != TYPE_STRING ||
            !AS_STRING(chunk->constants[index])) {
            continue;
        }
        if (bsearch(AS_STRING(chunk->constants[index]), names, count, sizeof(names[0]), vmCompareBuiltinName)) {
            return true;
        }
    }
    return false;
}

static bool vmProgramUsesScreen(BytecodeChunk *chunk) {
    return vmProgramCalls(chunk, kScreenBuiltins, sizeof(kScreenBuiltins) / sizeof(kScreenBuiltins[0]));
}

static bool vmProgramHasWindows(VM *vm) {
    static const char *const kWindow[] = {"window"};
    VM *root = vm && vm->threadOwner ? vm->threadOwner : vm;
    return root && root->chunk && vmProgramCalls(root->chunk, kWindow, 1);
}

/* The line that is being read comes from the keyboard now, so the terminal shows the Enter at its end. */
static PSCAL_THREAD_LOCAL bool gLineIsTyped = false;

/* A read has ended: a program for the screen is out of line mode again. */
static void vmLineIsRead(VM *vm, const char *line) {
    if (gLineIsTyped && gCrtScreen) {
        flockfile(stdout);
        pthread_cleanup_push(vmWriteUnlockStream, stdout);
        crtLineTyped(gCrtScreen, line);
        fflush(stdout);
        pthread_cleanup_pop(1);
    } else if (gLineIsTyped && gWindowLeft > 1) {
        windowLineBegins(stdout);
        fflush(stdout);
    }
    gLineIsTyped = false;
    VM *root = vm && vm->threadOwner ? vm->threadOwner : vm;
    if (root && root->chunk) {
        int uses = atomic_load(&root->uses_screen);
        if (!uses) {
            uses = vmProgramUsesScreen(root->chunk) ? 1 : -1;
            atomic_store(&root->uses_screen, uses);
        }
        if (uses < 0) {
            return;
        }
    }
    vmEnableRawMode();
}

void vmInitTerminalState(BytecodeChunk *program) {
    vmSetupTermHandlers();
    // The terminal's colours are no longer queried here: the OSC 10/11 query
    // waited up to half a second per colour on a terminal that does not
    // answer, and read away whatever input was already typed ahead -- on
    // every Pascal start, for programs that never touch the screen. Only the
    // screen stack needs them; PushScreen saves them on first use.
    // A program started in the background leaves the terminal alone: there the change
    // would stop it, on Linux too, before it ran a line. ReadKey takes it when it reads.
    if (vmTerminalIsOurs() && (!program || vmProgramUsesScreen(program))) {
        vmEnableRawMode();
    }
    if (isatty(STDOUT_FILENO)) {
        setvbuf(stdout, NULL, _IOFBF, 65536);
    }
    vmResetStdoutFlushMode();
}

/*
// Pause to allow the user to read messages before the VM exits.  The pause
// occurs before any terminal cleanup is performed.
void vmPauseBeforeExit(void) {
    // Only pause when running interactively.
    if (!pscalRuntimeStdinIsInteractive() || !pscalRuntimeStdoutIsInteractive())
        return;

    sleep(10);

    fprintf(stderr, "Press any key to exit");
    fflush(stderr);

    tcflush(STDIN_FILENO, TCIFLUSH); // Discard any pending input
    vmEnableRawMode();               // Ensure we can read single key presses
    const char show_cursor[] = "\x1B[?25h";
    if (write(STDOUT_FILENO, show_cursor, sizeof(show_cursor) - 1) != (ssize_t)(sizeof(show_cursor) - 1)) {
        perror("vmPrepareCanonicalInput: write show_cursor");
    }

    char ch;
    while (read(STDIN_FILENO, &ch, 1) < 0) {
        if (errno != EINTR) {
            break; // Ignore other read errors and continue with cleanup
        }
    }
}
 */

int vmExitWithCleanup(int status) {
    // vmPauseBeforeExit();
    vmAtExitCleanup();
#ifdef SUPPRESS_EXIT
    /* A fatal error that neither a compiler nor a VM came to ask about, in a parser for one. */
    if (pscalRunFailed() && status == EXIT_SUCCESS) {
        status = EXIT_FAILURE;
    }
#endif
    return status;
}

static void vmEnableRawMode(void) {
#if defined(PSCAL_TARGET_IOS)
    VProcSessionStdio *session_stdio = vprocSessionStdioCurrent();
    if (session_stdio && vprocSessionStdioIsDefault(session_stdio) &&
        PSCALRuntimeGetCurrentRuntimeStdio) {
        VProcSessionStdio *runtime_stdio = PSCALRuntimeGetCurrentRuntimeStdio();
        if (runtime_stdio && !vprocSessionStdioIsDefault(runtime_stdio)) {
            vprocSessionStdioActivate(runtime_stdio);
        }
    }
#endif
    vmSetupTermHandlers();
    pthread_mutex_lock(&vm_term_mutex);
    if (vm_raw_mode) {
        struct termios current;
        if (vmTcgetattr(STDIN_FILENO, &current) == 0 && vmTermiosIsRaw(&current)) {
            if (vmTermiosDebugEnabled()) {
                vmLogTermios("raw already", &current);
            }
            pthread_mutex_unlock(&vm_term_mutex);
            return;
        }
    }

    /* The base is the terminal as it is now, not as it was when a program
     * first took it: in the app every command shares this process, and an
     * stty, or another tab's settings, came after that. A terminal another
     * thread has made raw keeps the base it has. */
    struct termios current;
    if (vmTcgetattr(STDIN_FILENO, &current) != 0) {
        if (vmTermiosDebugEnabled()) {
            fprintf(stderr, "[termios] raw get failed errno=%d\n", errno);
        }
        pthread_mutex_unlock(&vm_term_mutex);
        return;
    }
    if (!vm_termios_saved || !vmTermiosIsRaw(&current)) {
        vm_orig_termios = current;
        vm_termios_saved = 1;
        vmNoteSignalTermios();
    }
    vmLogTermios("raw base", &vm_orig_termios);

    struct termios raw = vm_orig_termios;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN]  = 1;
    raw.c_cc[VTIME] = 0;

    if (vmTcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
        vmNoteRawMode(true);
        vmLogTermios("raw applied", &raw);
    } else if (vmTermiosDebugEnabled()) {
        fprintf(stderr, "[termios] raw set failed errno=%d\n", errno);
    }
    pthread_mutex_unlock(&vm_term_mutex);
}

#if defined(PSCAL_TARGET_IOS)
/* The iOS build on a host terminal (the host-side test configuration): stdin is the host's
 * terminal, not one of vproc's. In canonical mode that terminal holds a typed Ctrl-C or
 * Ctrl-Z in its line until Enter, so the session reader never sees it: there the keys can
 * only arrive as the host's signals. Asked once tcgetattr on stdin has worked, so a
 * session with neither a pty nor a vproc descriptor for stdin is on a host terminal. */
static bool vmStdinIsHostTerminal(void) {
    VProcSessionStdio *session = vprocSessionStdioCurrent();
    return session && !session->pty_active &&
           !session->stdin_pscal_fd && session->stdin_host_fd >= 0;
}

/* The host's Ctrl-Z, there. The shell leads its own session, so its group is orphaned and
 * the host drops a stop signal it would only have stopped with: caught, it arrives. The VM's
 * read loops and instruction check take the request and stop the task through vproc. */
static void vmHostSigtstpHandler(int signo) {
    (void)signo;
    atomic_store(&g_vm_suspend_requested, true);
}

static void vmCatchHostSigtstp(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = vmHostSigtstpHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    (void)vprocHostSigaction(SIGTSTP, &sa, NULL);
}

static pthread_once_t g_vm_host_sigtstp_once = PTHREAD_ONCE_INIT;
#endif

// Restore the terminal to a canonical, line-buffered state suitable for
// Read()/ReadLn().  This undoes any prior ReadKey-induced raw mode,
// discards leftover input, ensures echoing, and makes the cursor visible.
static void vmPrepareCanonicalInput(void) {
    gLineIsTyped = !vmInputHasBuffered(stdin) && pscalRuntimeStdinIsInteractive();
#if defined(PSCAL_TARGET_IOS)
    VProcSessionStdio *session_stdio = vprocSessionStdioCurrent();
    if (session_stdio && vprocSessionStdioIsDefault(session_stdio) &&
        PSCALRuntimeGetCurrentRuntimeStdio) {
        VProcSessionStdio *runtime_stdio = PSCALRuntimeGetCurrentRuntimeStdio();
        if (runtime_stdio && !vprocSessionStdioIsDefault(runtime_stdio)) {
            vprocSessionStdioActivate(runtime_stdio);
        }
    }
#endif
    vmRestoreTerminal();
    pthread_mutex_lock(&vm_term_mutex);
    struct termios term;
    if (vmTcgetattr(STDIN_FILENO, &term) == 0) {
        vmLogTermios("canon before", &term);
        bool changed = false;
        if ((term.c_lflag & (ICANON | ECHO)) != (ICANON | ECHO)) {
            term.c_lflag |= (ICANON | ECHO);
            changed = true;
        }
        /* ISIG stays as it is: the terminal turns Ctrl-C and Ctrl-Z into signals to the
         * foreground group, on iOS too (L20). */
#if defined(PSCAL_TARGET_IOS)
        if (vmStdinIsHostTerminal()) {
            pthread_once(&g_vm_host_sigtstp_once, vmCatchHostSigtstp);
        }
        if (vmStdinIsHostTerminal() && !(term.c_lflag & ISIG)) {
            term.c_lflag |= ISIG;
            changed = true;
        }
#endif
        if ((term.c_iflag & ICRNL) == 0) {
            term.c_iflag |= ICRNL;
            changed = true;
        }
        if (term.c_iflag & IGNCR) {
            term.c_iflag &= ~IGNCR;
            changed = true;
        }
        if (term.c_iflag & INLCR) {
            term.c_iflag &= ~INLCR;
            changed = true;
        }
        if (term.c_cc[VERASE] != 0x7f) {
            term.c_cc[VERASE] = 0x7f;
            changed = true;
        }
        if (term.c_cc[VMIN] != 1 || term.c_cc[VTIME] != 0) {
            term.c_cc[VMIN] = 1;
            term.c_cc[VTIME] = 0;
            changed = true;
        }
        if (changed) {
            if (vmTcsetattr(STDIN_FILENO, TCSANOW, &term) == 0) {
                vmNoteRawMode(false);
                vmLogTermios("canon after", &term);
            } else if (vmTermiosDebugEnabled()) {
                fprintf(stderr, "[termios] canon set failed errno=%d\n", errno);
            }
        } else if (vmTermiosDebugEnabled()) {
            fprintf(stderr, "[termios] canon unchanged raw_mode=%d\n", vm_raw_mode);
        }
    } else if (vmTermiosDebugEnabled()) {
        fprintf(stderr, "[termios] canon get failed errno=%d\n", errno);
    }
    pthread_mutex_unlock(&vm_term_mutex);
    // Flushing pending input here on every read threw away whatever the user
    // had typed ahead: pasting three lines into three readln calls kept only
    // some of them. The flush is only for a late reply to a cursor-position
    // probe, so it happens only while one may be outstanding; a reply that
    // still gets through is swallowed by vmReadLineInterruptible's DSR filter.
    if (atomic_exchange(&g_vm_dsr_reply_pending, false)) {
        tcflush(STDIN_FILENO, TCIFLUSH);
    }
    // The cursor escape is for a terminal. Written into a pipe or a file it
    // becomes stray bytes in the program's output (every stdin readln added
    // ESC[?25h ahead of the next line), so it goes out only when stdout is
    // interactive -- the same gate vmAtExitCleanup uses, which also covers
    // the iOS session stdio where fd 1 is not a plain tty.
    if (pscalRuntimeStdoutIsInteractive()) {
        const char show_cursor[] = "\x1B[?25h";
        if (write(STDOUT_FILENO, show_cursor, sizeof(show_cursor) - 1) != (ssize_t)(sizeof(show_cursor) - 1)) {
            perror("vmPrepareCanonicalInput: write show_cursor");
        }
    }
    fflush(stdout);
}

static bool vmBufferIsPureDsr(const char *buf, size_t len);

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} VmLineBuf;

#if defined(PSCAL_TARGET_IOS)
typedef void (*VmSuspendWaitHookFn)(void);
static __thread VmSuspendWaitHookFn gVmSuspendBeforeWaitHook = NULL;
static __thread VmSuspendWaitHookFn gVmSuspendAfterWaitHook = NULL;

void vmSetSuspendWaitHooks(VmSuspendWaitHookFn before_hook, VmSuspendWaitHookFn after_hook) {
    gVmSuspendBeforeWaitHook = before_hook;
    gVmSuspendAfterWaitHook = after_hook;
}

static bool vmShouldUseCooperativeSuspend(void) {
    if (vprocIsShellSelfThread()) {
        return true;
    }
    int pid = vprocGetPidShim();
    int shell_pid = vprocGetShellSelfPid();
    if (pid <= 0) {
        pid = shell_pid;
    }
    if (pid <= 0) {
        return true;
    }
    if (shell_pid > 0 && pid == shell_pid) {
        return true;
    }
    return vprocGetStopUnsupported(pid);
}

/* Whether the task was stopped, and so has been continued. */
static bool vmWaitIfStoppedWithCheckpoint(void) {
    VM *vm = pscalRunVm();
    const int locks = vmRunLockRelease(vm);
    if (gVmSuspendBeforeWaitHook) {
        gVmSuspendBeforeWaitHook();
    }
    const bool waited = vprocWaitIfStopped(vprocCurrent());
    if (gVmSuspendAfterWaitHook) {
        gVmSuspendAfterWaitHook();
    }
    vmRunLockRetake(vm, locks);
    return waited;
}

static bool vmRequestHardSuspendCurrentVproc(void) {
    int pid = vprocGetPidShim();
    int shell_pid = vprocGetShellSelfPid();
    if (pid <= 0) {
        pid = shell_pid;
    }
    int pgid = (pid > 0) ? vprocGetPgid(pid) : -1;

    /*
     * For non-shell foreground workers, group-directed delivery can be
     * downgraded to a cooperative pending signal on the current thread.
     * Prefer direct pid delivery first so Ctrl-Z results in a real stoppage
     * that fg/bg can later resume.
     */
    if (pid > 0 && vprocKillLive(pid, SIGTSTP) == 0) {
        return true;
    }
    if (pgid > 0 && vprocKillLive(-pgid, SIGTSTP) == 0) {
        return true;
    }
    if (vprocRequestControlSignal(SIGTSTP)) {
        return true;
    }
    return false;
}

static bool vmHandleCtrlZReadRequest(VM *vm, char *buffer) {
    if (getenv("PSCALI_TOOL_DEBUG")) {
        int pid_dbg = vprocGetPidShim();
        int shell_pid_dbg = vprocGetShellSelfPid();
        bool self_thread_dbg = vprocIsShellSelfThread();
        bool stop_unsupported_dbg = (pid_dbg > 0) ? vprocGetStopUnsupported(pid_dbg) : false;
        fprintf(stderr,
                "[ctrlz] pid=%d shell=%d self_thread=%d stop_unsupported=%d coop=%d\n",
                pid_dbg,
                shell_pid_dbg,
                (int)self_thread_dbg,
                (int)stop_unsupported_dbg,
                (int)vmShouldUseCooperativeSuspend());
    }
    if (!vmShouldUseCooperativeSuspend()) {
        if (vmRequestHardSuspendCurrentVproc()) {
            if (getenv("PSCALI_TOOL_DEBUG")) {
                fprintf(stderr, "[ctrlz] hard-stop wait begin\n");
            }
            vmWaitIfStoppedWithCheckpoint();
            if (getenv("PSCALI_TOOL_DEBUG")) {
                fprintf(stderr, "[ctrlz] hard-stop wait end\n");
            }
            return true;
        }
    }
    if (vm) {
        vm->abort_requested = false;
        vm->exit_requested = true;
        vm->suspend_unwind_requested = true;
    }
    shellRuntimeSetLastStatus(128 + SIGTSTP);
    if (buffer) {
        buffer[0] = '\0';
    }
    return false;
}
#endif

/* Make room for at least `need` bytes in `line`. */
static bool vmLineBufReserve(VmLineBuf *line, size_t need) {
    if (line->data && line->cap >= need) {
        return true;
    }
    size_t cap = line->cap ? line->cap : 128;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            return false;
        }
        cap *= 2;
    }
    char *grown = (char *)realloc(line->data, cap);
    if (!grown) {
        return false;
    }
    line->data = grown;
    line->cap = cap;
    return true;
}

typedef enum {
    VM_READ_NO_SIGNAL,
    VM_READ_RESUMED, /* Stopped and continued: read on. */
    VM_READ_UNWIND   /* The VM's flags are set: give up the read. */
} VmReadSignal;

/* Ctrl-C reached what this thread runs: as a key it read, or on the task it runs under. */
static void vmInterruptHere(VM *vm) {
    if (frontendIsShell()) {
        shellRuntimeNoteInterrupt();
    } else {
        vmInterruptRun(vm);
    }
}

/* Act on a Ctrl-C or Ctrl-Z that reached a blocked read. */
static VmReadSignal vmTakeReadSignal(VM *vm) {
    if (frontendIsShell() && shellRuntimeInterruptPending()) {
        return VM_READ_UNWIND;
    }
#if defined(PSCAL_TARGET_IOS)
    /* If a frontend thread was hard-stopped while blocked in select/poll,
     * convert that stop into a cooperative pending signal so ReadLn can
     * unwind back to the shell prompt. */
    if (vmWaitIfStoppedWithCheckpoint()) {
        return VM_READ_RESUMED;
    }
#endif
    if (pscalRuntimeConsumeSigint()) {
        vmInterruptHere(vm);
        return VM_READ_UNWIND;
    }
    if (pscalRuntimeConsumeSigtstp()) {
#if defined(PSCAL_TARGET_IOS)
        if (!vmShouldUseCooperativeSuspend() && vmRequestHardSuspendCurrentVproc()) {
            vmWaitIfStoppedWithCheckpoint();
            return VM_READ_RESUMED;
        }
#endif
        if (vm) {
            vm->abort_requested = false;
            vm->exit_requested = true;
            vm->suspend_unwind_requested = true;
        }
        shellRuntimeSetLastStatus(128 + SIGTSTP);
        return VM_READ_UNWIND;
    }
#if defined(PSCAL_TARGET_IOS)
    int cur_pid = vprocGetPidShim();
    if (cur_pid <= 0) {
        cur_pid = vprocGetShellSelfPid();
    }
    if (cur_pid > 0) {
        sigset_t watchset;
        sigemptyset(&watchset);
        sigaddset(&watchset, SIGINT);
        sigaddset(&watchset, SIGTSTP);
        /* Without a wait: another thread of the program may take it first. */
        const struct timespec at_once = {0, 0};
        int signo = 0;
        if (vprocSigtimedwait(cur_pid, &watchset, &at_once, &signo) > 0) {
            if (signo == SIGTSTP &&
                !vmShouldUseCooperativeSuspend() &&
                vmRequestHardSuspendCurrentVproc()) {
                vmWaitIfStoppedWithCheckpoint();
                return VM_READ_RESUMED;
            }
            if (signo == SIGINT) {
                vmInterruptHere(vm);
                return VM_READ_UNWIND;
            }
            if (vm) {
                vm->abort_requested = false;
                vm->exit_requested = true;
                vm->suspend_unwind_requested = true;
            }
            shellRuntimeSetLastStatus(128 + SIGTSTP);
            return VM_READ_UNWIND;
        }
    }
#endif
    if (vm && (vm->abort_requested || vm->exit_requested)) {
        return VM_READ_UNWIND;
    }
    return VM_READ_NO_SIGNAL;
}

bool vmWaitMustUnwind(VM *vm) {
    return vmTakeReadSignal(vm) == VM_READ_UNWIND;
}

#if defined(PSCAL_TARGET_IOS)
/* fgetc for the VM's input. A redirected stdin's read does not wait, and the waiting is
 * done here: stdio holds the FILE's lock during a read, and only out here can Ctrl-C and
 * Ctrl-Z unwind the program. Returns EOF with the VM's flags set if the program is to end. */
static int vmInputGetc(VM *vm, FILE *stream) {
    if (stream == gVmVprocStdin.fp && feof(stream)) {
        clearerr(stream);   // The end-of-file key ends one read, not the terminal.
    }
    for (;;) {
        errno = 0;
        int ch = vmReadChar(vm, stream);
        int read_errno = errno;
        if (ch != EOF || !ferror(stream) || (read_errno != EINTR && read_errno != EAGAIN)) {
            return ch;
        }
        clearerr(stream);
        if (vmTakeReadSignal(vm) == VM_READ_UNWIND) {
            return EOF;
        }
        if (read_errno == EAGAIN) {
            usleep(10 * 1000);
        }
    }
}

/* One line of a redirected stdin. No terminal is behind it, so every byte is data,
 * including ^C and the caret notation the session input uses for it. The result is
 * what hosts get from getline in vmReadLineInterruptible. */
static bool vmReadRedirectedLine(VM *vm, FILE *stream, VmLineBuf *line) {
    size_t len = 0;
    int ch;
    while ((ch = vmInputGetc(vm, stream)) != EOF && ch != '\n') {
        if (!vmLineBufReserve(line, len + 2)) {
            return false;
        }
        line->data[len++] = (char)ch;
    }
    line->data[len] = '\0';
    if (ch == EOF && (len == 0 || (vm && (vm->abort_requested || vm->exit_requested)))) {
        line->data[0] = '\0';
        return false;
    }
    if (frontendIsAether()) {
        /* D143: only a CRLF line's `\r` goes; a lone `\r` is data. */
        line->len = len;
        if (len > 0 && line->data[len - 1] == '\r') line->len = len - 1;
    } else {
        line->len = strcspn(line->data, "\r");
    }
    line->data[line->len] = '\0';
    return true;
}
#else
static int vmInputGetc(VM *vm, FILE *stream) {
    return vmReadChar(vm, stream);
}
#endif

/* Read one line from `stream` into `line` (grown as needed, NUL-terminated,
 * line->len set; the caller frees line->data). The line break is not
 * stored. A line has no length limit: the fixed buffers this used to fill
 * (1024 bytes for readln, 1 MiB for read_line) returned a longer line as
 * several lines. */
/* The last vmReadLineInterruptible on this thread ended at end of input: a
 * read that returned 0, as Ctrl-D at the start of a terminal line gives. The
 * read goes past stdio, so feof() on the stream does not show it, and a
 * caller asking feof() alone took Ctrl-D for an I/O error (error 1, which
 * {$I+} makes fatal in Pascal). */
static _Thread_local bool s_vmReadLineHitEof = false;

/* Waits a tenth of a second for input on host descriptor `fd`, or for the pipe that says Ctrl-C came,
 * which may be -1. Returns what select() does. Its set ends at FD_SETSIZE, and the app can have more
 * files open than that; poll() knows no terminals on Apple's systems, so it is asked only then. */
static int vmWaitForInput(int fd, int interrupt_fd, bool *interrupted) {
    int highest = fd > interrupt_fd ? fd : interrupt_fd;
    int ready;
    if (highest < FD_SETSIZE) {
        fd_set asked;
        FD_ZERO(&asked);
        FD_SET(fd, &asked);
        if (interrupt_fd >= 0) FD_SET(interrupt_fd, &asked);
        struct timeval slice = { .tv_sec = 0, .tv_usec = 100 * 1000 };
        ready = select(highest + 1, &asked, NULL, NULL, &slice);
        *interrupted = ready > 0 && interrupt_fd >= 0 && FD_ISSET(interrupt_fd, &asked);
    } else {
        struct pollfd asked[2] = { { .fd = fd, .events = POLLIN }, { .fd = interrupt_fd, .events = POLLIN } };
#if defined(PSCAL_TARGET_IOS)
        ready = vprocHostPoll(asked, 2, 100);
#else
        ready = poll(asked, 2, 100);
#endif
        *interrupted = ready > 0 && asked[1].revents != 0;
    }
    return ready;
}

static bool vmReadLineInterruptible(VM *vm, FILE *stream, VmLineBuf *line) {
    s_vmReadLineHitEof = false;
    if (!stream || !line || !vmLineBufReserve(line, 128)) {
        return false;
    }
    line->len = 0;
    line->data[0] = '\0';
    char *buffer = line->data;
    int fd = fileno(stream);
#if defined(PSCAL_TARGET_IOS)
    bool is_stdin_stream = vmStreamTargetsSharedStdin(stream);
#else
    /* Whether the stream reads standard input matters here only for a
     * stream with no descriptor and for the interruptible read, which is
     * for a terminal: asked only then, as comparing the two files costs two
     * fstat calls, once a line. */
    bool stdin_interactive = pscalRuntimeStdinIsInteractive();
    bool is_stdin_stream = (stream == stdin || fd < 0 || stdin_interactive) && vmStreamTargetsSharedStdin(stream);
#endif
#if defined(PSCAL_TARGET_IOS)
    /* Not the session's input: that is the terminal, and `prog < file` must not wait
     * for the keyboard. */
    if (is_stdin_stream && vprocStdinIsRedirected()) {
        return vmReadRedirectedLine(vm, vmInputStream(stream), line);
    }
    bool is_shared_stdin_stream = is_stdin_stream;
    bool tool_dbg = getenv("PSCALI_TOOL_DEBUG") != NULL;
    if (is_shared_stdin_stream) {
        fd = STDIN_FILENO;
    } else if (fd < 0 && is_stdin_stream) {
        fd = STDIN_FILENO;
    }
#else
    bool tool_dbg = false;
#endif
    /* A stream on a device has no number of its own, and getline below takes it as it is. */
    if (fd < 0 && is_stdin_stream) {
        return false;
    }

    size_t len = 0;
    vmEnsureSigintPipe();
#if defined(PSCAL_TARGET_IOS)
    bool use_interruptible = (is_stdin_stream && pscalRuntimeStdinIsInteractive());
#else
    bool use_interruptible = (is_stdin_stream && stdin_interactive);
#endif
#if defined(PSCAL_TARGET_IOS)
    if (is_stdin_stream) {
        use_interruptible = true;
    }
    bool use_session_read = false;
    VProcSessionStdio *session_stdio = NULL;
    if (is_stdin_stream) {
        session_stdio = vprocSessionStdioCurrent();
        if (session_stdio && vprocSessionStdioIsDefault(session_stdio) &&
            PSCALRuntimeGetCurrentRuntimeStdio) {
            VProcSessionStdio *runtime_stdio = PSCALRuntimeGetCurrentRuntimeStdio();
            if (runtime_stdio && !vprocSessionStdioIsDefault(runtime_stdio)) {
                session_stdio = runtime_stdio;
                vprocSessionStdioActivate(session_stdio);
            }
        }
        if (session_stdio) {
            bool has_host_stdin = (session_stdio->stdin_host_fd >= 0);
            bool has_pscal_stdin = (session_stdio->stdin_pscal_fd != NULL);
            bool session_backed_input = has_host_stdin || has_pscal_stdin;
            /* Shared stdin streams in the iOS runtime should consume input
             * from the per-session buffer when they are attached to a real
             * runtime session, even if isatty(0) is false on the current
             * worker thread. Frontend tools launched from applets like time
             * inherit the runtime context but may not present fd 0 as a tty
             * through the active VProc mapping, which leaves ReadLn blocked in
             * select/poll after the user has already typed a line. */
            if (is_shared_stdin_stream &&
                session_backed_input &&
                (!vprocSessionStdioIsDefault(session_stdio) ||
                 pscalRuntimeStdinIsInteractive())) {
                use_session_read = true;
            } else if (!vprocSessionStdioIsDefault(session_stdio) &&
                       has_host_stdin &&
                       !has_pscal_stdin) {
                use_session_read = true;
            }
        }
    }
    if (tool_dbg && is_stdin_stream) {
        fprintf(stderr,
                "[readln] init fd=%d use_session=%d use_interruptible=%d session=%p host=%d pscal=%p\n",
                fd,
                (int)use_session_read,
                (int)use_interruptible,
                (void *)session_stdio,
                session_stdio ? session_stdio->stdin_host_fd : -1,
                session_stdio ? (void *)session_stdio->stdin_pscal_fd : NULL);
    }
#endif
    if (use_interruptible) {
#if defined(PSCAL_TARGET_IOS)
        vmEnsureSigintPipe();
#endif
#if defined(PSCAL_TARGET_IOS)
        int read_fd = fd;
        VProc *vp = vprocCurrent();
        bool read_is_host = (vp == NULL);
        int host_fd = -1;
        if (vp) {
            host_fd = vprocTranslateFd(vp, fd);
            if (host_fd >= 0) {
                read_fd = host_fd;
                read_is_host = true;
            } else {
                read_is_host = false;
            }
        }
        if (tool_dbg && is_stdin_stream) {
            fprintf(stderr,
                    "[readln] start stdin fd=%d read_fd=%d host=%d host_fd=%d\n",
                    fd, read_fd, (int)read_is_host, host_fd);
        }
#else
        int read_fd = fd;
#endif
        int sigint_fd = g_vm_sigint_pipe[0];
        bool saw_newline = false;
#if defined(PSCAL_TARGET_IOS)
        bool pending_caret_control = false;
#endif
        for (;;) {
            /* Room for the most one pass of this loop can store: one byte,
             * a caret pair, or a pushed-back escape sequence (< 32 bytes). */
            if (!vmLineBufReserve(line, len + 64)) {
                break;
            }
            buffer = line->data;
            {
                VmReadSignal read_signal = vmTakeReadSignal(vm);
                if (read_signal == VM_READ_RESUMED) {
                    /* Continued after a stop: the shell had the terminal meanwhile and gave
                     * it back in its own modes. A program sets its own again on SIGCONT;
                     * this read was in line mode. */
                    if (is_stdin_stream) {
                        vmPrepareCanonicalInput();
                    }
                    continue;
                }
                if (read_signal == VM_READ_UNWIND) {
                    buffer[0] = '\0';
                    return false;
                }
            }
#if defined(PSCAL_TARGET_IOS)
            if (sigint_fd >= 0 && !read_is_host) {
                char drain[8];
                ssize_t drained = vprocHostRead(sigint_fd, drain, sizeof(drain));
                if (drained > 0) {
                    vmInterruptHere(vm);
                    buffer[0] = '\0';
                    return false;
                }
                if (drained < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    if (errno == EBADF) {
                        vmEnsureSigintPipe();
                        sigint_fd = g_vm_sigint_pipe[0];
                        continue;
                    }
                    if (tool_dbg && stream == stdin) {
                        fprintf(stderr, "[readln] sigint drain error=%d (%s)\n",
                                errno, strerror(errno));
                    }
                }
            }
#endif
#if !defined(PSCAL_TARGET_IOS)
            /* The line Eof or Read has read from. It was lost, and `while not eof do
             * readln(s)` at a terminal neither gave the first line nor ended. */
            if (vmInputHasBuffered(stream)) {
                int c = fgetc(stream);
                if (c == '\n' || c == '\r') {
                    saw_newline = true;
                    break;
                }
                buffer[len++] = (char)c;
                continue;
            }
#endif
#if defined(PSCAL_TARGET_IOS)
            if (use_session_read) {
                char ch;
                /* Polling, not parked in the session input's condition wait. Ctrl-C from
                 * the keyboard bar is a signal alone: nothing wakes that wait, and it can
                 * cancel this thread there, leaving the input's mutex held, so the next
                 * key was lost. After Ctrl-Z the stopped program took that key itself. */
                FILE *read_ahead = vmInputStream(stream);
                ssize_t n = 1;
                if (vmInputHasBuffered(read_ahead)) {
                    ch = (char)fgetc(read_ahead);
                } else {
                    n = vprocSessionReadInputShimMode(&ch, 1, true);
                }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    usleep(50 * 1000);
                    continue;
                }
                if (n == 0) {
                    if (tool_dbg && stream == stdin) {
                        fprintf(stderr, "[readln] session read EOF len=%zu\n", len);
                    }
                    s_vmReadLineHitEof = true;
                    break;
                }
                if (n < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                        continue;
                    }
                    if (tool_dbg && stream == stdin) {
                        fprintf(stderr, "[readln] session read error=%d (%s)\n",
                                errno, strerror(errno));
                    }
                    break;
                }
                if (tool_dbg && is_stdin_stream) {
                    fprintf(stderr, "[readln] byte session ch=0x%02x len=%zu\n",
                            (unsigned int)(unsigned char)ch, len);
                }
                if (pending_caret_control) {
                    pending_caret_control = false;
                    if (ch == 'C' || ch == 'c') {
                        vmInterruptHere(vm);
                        buffer[0] = '\0';
                        return false;
                    }
                    if (ch == 'Z' || ch == 'z') {
#if defined(PSCAL_TARGET_IOS)
                        if (vmHandleCtrlZReadRequest(vm, buffer)) {
                            len = 0;
                            continue;
                        }
#else
                        if (vm) {
                            vm->abort_requested = false;
                            vm->exit_requested = true;
                            vm->suspend_unwind_requested = true;
                        }
                        shellRuntimeSetLastStatus(128 + SIGTSTP);
                        buffer[0] = '\0';
#endif
                        return false;
                    }
                    buffer[len++] = '^';
                }
                if (ch == '^') {
                    pending_caret_control = true;
                    continue;
                }
                if (ch == 0x03) { // Ctrl-C
                    if (vm) {
                        vm->abort_requested = true;
                        vm->exit_requested = true;
                    }
                    buffer[0] = '\0';
                    return false;
                }
                if (ch == 0x1a) { // Ctrl-Z
#if defined(PSCAL_TARGET_IOS)
                    if (vmHandleCtrlZReadRequest(vm, buffer)) {
                        len = 0;
                        continue;
                    }
#else
                    if (vm) {
                        vm->abort_requested = false;
                        vm->exit_requested = true;
                        vm->suspend_unwind_requested = true;
                    }
                    shellRuntimeSetLastStatus(128 + SIGTSTP);
                    buffer[0] = '\0';
#endif
                    return false;
                }
                if (ch == '\r') {
                    saw_newline = true;
                    break;
                }
                if (ch == '\n') {
                    saw_newline = true;
                    break;
                }
                buffer[len++] = ch;
                continue;
            }
#endif
            bool interrupted = false;
            int ready;
#if defined(PSCAL_TARGET_IOS)
            if (!read_is_host) {
                struct pollfd asked = { .fd = read_fd, .events = POLLIN };
                ready = vprocPollShim(&asked, 1, 100);
            } else
#endif
            {
                ready = vmWaitForInput(read_fd, sigint_fd, &interrupted);
            }
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EBADF) {
#if defined(PSCAL_TARGET_IOS)
                    if (tool_dbg && stream == stdin) {
                        fprintf(stderr, "[readln] select EBADF read_fd=%d sigint_fd=%d\n",
                                read_fd, sigint_fd);
                    }
#endif
                    return false;
                }
                if (errno == EINTR) {
                    continue;
                }
#if defined(PSCAL_TARGET_IOS)
                if (tool_dbg && stream == stdin) {
                    fprintf(stderr, "[readln] select error=%d (%s) read_fd=%d sigint_fd=%d\n",
                            errno, strerror(errno), read_fd, sigint_fd);
                }
#endif
                break;
            }
            if (ready == 0) {
                continue;
            }
            if (interrupted) {
                vmDrainSigintFd(sigint_fd,
#if defined(PSCAL_TARGET_IOS)
                                true
#else
                                false
#endif
                );
                vmInterruptHere(vm);
                buffer[0] = '\0';
                return false;
            }
            char ch;
#if defined(PSCAL_TARGET_IOS)
            ssize_t n = read_is_host ? vprocHostRead(read_fd, &ch, 1)
                                     : vprocReadShim(read_fd, &ch, 1);
#else
            ssize_t n = read(read_fd, &ch, 1);
#endif
            if (n == 0) {
#if defined(PSCAL_TARGET_IOS)
                if (tool_dbg && stream == stdin) {
                    fprintf(stderr, "[readln] read EOF read_fd=%d host=%d len=%zu\n",
                            read_fd, (int)read_is_host, len);
                }
#endif
                s_vmReadLineHitEof = true;
                break;
            }
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
#if defined(PSCAL_TARGET_IOS)
                if (tool_dbg && stream == stdin) {
                    fprintf(stderr, "[readln] read error=%d (%s) read_fd=%d host=%d\n",
                            errno, strerror(errno), read_fd, (int)read_is_host);
                }
#endif
                break;
            }
            if (tool_dbg && is_stdin_stream) {
                fprintf(stderr, "[readln] byte direct ch=0x%02x len=%zu\n",
                        (unsigned int)(unsigned char)ch, len);
            }
#if defined(PSCAL_TARGET_IOS)
            /* Caret notation ("^C", "^Z" as two characters) stands for a
             * control key only in the iOS app's session input. On a real
             * terminal Ctrl-C arrives as 0x03 or SIGINT, and a "^c" the user
             * typed is text: treating it as Ctrl-C aborted `readln` on input
             * like "^cat". */
            if (pending_caret_control) {
                pending_caret_control = false;
                if (ch == 'C' || ch == 'c') {
                    vmInterruptHere(vm);
                    buffer[0] = '\0';
                    return false;
                }
                if (ch == 'Z' || ch == 'z') {
                    if (vmHandleCtrlZReadRequest(vm, buffer)) {
                        len = 0;
                        continue;
                    }
                    return false;
                }
                buffer[len++] = '^';
            }
            if (ch == '^') {
                pending_caret_control = true;
                continue;
            }
#endif
            if (ch == 0x03) { // Ctrl-C
                vmInterruptHere(vm);
                buffer[0] = '\0';
                return false;
            }
            if (ch == 0x1a) { // Ctrl-Z
#if defined(PSCAL_TARGET_IOS)
                if (vmHandleCtrlZReadRequest(vm, buffer)) {
                    len = 0;
                    continue;
                }
#else
                if (vm) {
                    vm->abort_requested = false;
                    vm->exit_requested = true;
                    vm->suspend_unwind_requested = true;
                }
                shellRuntimeSetLastStatus(128 + SIGTSTP);
                buffer[0] = '\0';
#endif
                return false;
            }

            /*
             * Some terminals (notably iOS/macCatalyst hterm) may return a
             * lingering ANSI cursor-position report (ESC [ rows ; cols R)
             * that was triggered earlier.  If we leave it in the canonical
             * input buffer it shows up in prompts like "^[[25;34R" and the
             * user must backspace it away.  Detect and swallow that sequence
             * before it reaches user-facing buffers.
             */
            if (is_stdin_stream && ch == '\x1B') {
                char seq[32];
                seq[0] = ch;
                size_t seq_len = 1;
                int pending = 0;
#if defined(PSCAL_TARGET_IOS)
                vprocIoctlShim(read_fd, FIONREAD, &pending);
#else
                ioctl(read_fd, FIONREAD, &pending);
#endif
                if (pending > 0) {
                    if (pending > (int)(sizeof(seq) - seq_len - 1)) {
                        pending = (int)(sizeof(seq) - seq_len - 1);
                    }
                    ssize_t extra = 0;
#if defined(PSCAL_TARGET_IOS)
                    extra = read_is_host ? vprocHostRead(read_fd, seq + seq_len, (size_t)pending)
                                         : vprocReadShim(read_fd, seq + seq_len, (size_t)pending);
#else
                    extra = read(read_fd, seq + seq_len, (size_t)pending);
#endif
                    if (extra > 0) {
                        seq_len += (size_t)extra;
                    }
                }
                seq[seq_len] = '\0';
                bool looks_dsr = (seq_len >= 4 && seq[0] == '\x1B' && seq[1] == '[' && seq[seq_len - 1] == 'R');
                bool saw_semi = false;
                if (looks_dsr) {
                    for (size_t k = 2; k + 1 < seq_len; k++) {
                        char c = seq[k];
                        if (c == ';') {
                            if (saw_semi) { looks_dsr = false; break; }
                            saw_semi = true;
                            continue;
                        }
                        if (c < '0' || c > '9') { looks_dsr = false; break; }
                    }
                    if (!saw_semi) looks_dsr = false;
                }
                if (looks_dsr) {
                    // Swallow the entire report and start fresh.
                    len = 0;
                    continue;
                }
                // Not a DSR; push everything we pulled back into the user buffer.
                for (size_t k = 0; k < seq_len; k++) {
                    buffer[len++] = seq[k];
                }
                continue;
            }

            if (is_stdin_stream && len > 0 && vmBufferIsPureDsr(buffer, len)) {
                len = 0;
                continue;
            }

            if (ch == '\r') {
#if defined(PSCAL_TARGET_IOS)
                saw_newline = true;
                break;
#else
                continue;
#endif
            }
            if (ch == '\n') {
                saw_newline = true;
                break;
            }
            buffer[len++] = ch;
        }
        buffer[len] = '\0';
        line->len = len;
#if defined(PSCAL_TARGET_IOS)
        if (tool_dbg && stream == stdin) {
            fprintf(stderr, "[readln] done len=%zu saw_nl=%d eof=%d\n",
                    len, (int)saw_newline, (int)feof(stream));
        }
#endif
        if (saw_newline || len > 0 || feof(stream)) {
            return true;
        }
        return false;
    }

    ssize_t got = -1;
    if (vmWaitBegin(vm)) {
        got = getline(&line->data, &line->cap, stream);
        vmWaitEnd(vm);
    }
    if (got < 0) {
        vmReadBrokenOff(vm, stream);
        if (line->data) line->data[0] = '\0';
        return false;
    }
    if (frontendIsAether()) {
        /* D143: Aether drops only the line's end, `\n` or `\r\n`. A lone `\r`
         * cut the rest of the line off: `10%\r100%\n` read as `10%`. */
        size_t n = (size_t)got;
        if (n > 0 && line->data[n - 1] == '\n') n--;
        if (n > 0 && line->data[n - 1] == '\r') n--;
        line->len = n;
    } else {
        line->len = strcspn(line->data, "\r\n");
    }
    line->data[line->len] = '\0';
    return true;
}

/* Free Pascal's I/O routines do nothing while an I/O error waits in
 * IOResult ({$I-} code that has not read it yet), so IOResult gives the
 * first error; Eof and Eoln answer True, FilePos and FileSize 0. */
#define PASCAL_IO_PENDING() (last_io_error != 0 && frontendIsPascal())

/* Free Pascal's number for an OS error (its unix RTL's PosixToRunError):
 * "Access denied" (5) for a permission, a directory or a name that is in the
 * way, "File not found" (2), and so on. Other front ends keep errno. */
static int pascalIoFromErrno(int e) {
    if (e == 0) return 1;
    if (!frontendIsPascal()) return e;
    switch (e) {
        case ENOENT: return 2;
        case ENAMETOOLONG: return 3;
        case ENFILE: case EMFILE: return 4;
        case EPERM: case EACCES: case EROFS: case EEXIST: case ENOTEMPTY:
        case EISDIR: case ENOTDIR: case EBUSY: case ETXTBSY: return 5;
        case EBADF: return 6;
        case EXDEV: return 17;
        case EPIPE: case EINTR: case EIO: case EAGAIN: case ENOSPC: return 101;
        case ENOMEM: case EFAULT: return 217;
        case EINVAL: return 218;
        default: return e;
    }
}

/* Whether fv is Pascal's standard text file `name` ("output" or "input"):
 * the cell of that global, which the program's own variable is. */
static bool pascalIsStdTextVar(VM* vm, const Value* fv, const char* name) {
    if (!vm || !fv || !frontendIsPascal() || !vm->vmGlobalSymbols) return false;
    Symbol* sym = hashTableLookup(vm->vmGlobalSymbols, name);
    return sym && sym->value == fv;
}

/* Rewrite(Output), Append(Output) or Reset(Input): the file is open again
 * after a Close. One not assigned a file name (or assigned '') is the
 * standard stream again: true, nothing left to do. One assigned a file
 * (Assign(Input, 'data.txt')) opens that the usual way. */
static bool pascalReopenStdText(VM* vm, Value* fv, bool for_reading) {
    if (!pascalIsStdTextVar(vm, fv, for_reading ? "input" : "output")) return false;
    if (for_reading) vm->pas_input_closed = false; else vm->pas_output_closed = false;
    const char* name = FILE_FILENAME(*fv);
    if (name && *name) return false;
    AS_FILE(*fv) = for_reading ? stdin : stdout;
    last_io_error = 0;
    return true;
}

static void vmCommitLastIoError(int value) {
    last_io_error = value; // thread-local; no lock needed
}

static bool vmBufferIsPureDsr(const char *buf, size_t len) {
    size_t i = 0;
    while (i < len && (buf[i] == '\r' || buf[i] == '\n')) i++;
    if (i >= len || buf[i] != '\x1B') return false;
    i++;
    if (i >= len || buf[i] != '[') return false;
    i++;
    size_t digits = 0;
    while (i < len && buf[i] >= '0' && buf[i] <= '9') { digits++; i++; }
    if (digits == 0 || i >= len || buf[i] != ';') return false;
    i++;
    digits = 0;
    while (i < len && buf[i] >= '0' && buf[i] <= '9') { digits++; i++; }
    if (digits == 0 || i >= len || buf[i] != 'R') return false;
    i++;
    while (i < len && (buf[i] == '\r' || buf[i] == '\n')) i++;
    return i == len;
}

// Attempts to get the current cursor position using ANSI DSR query.
// Returns 0 on success, -1 on failure.
// Stores results in *row and *col.
static int getCursorPosition(int *row, int *col) {
    struct termios oldt, newt;
    char buf[32];       // Buffer for response: ESC[<row>;<col>R
    int i = 0;
    char ch;
    int ret_status = -1; // Default to critical failure
    int read_errno = 0; // Store errno from read() operation
    bool termiosApplied = false;
    int stdin_flags = -1;
    bool restore_blocking = false;
    bool query_sent = false;

    // Default row/col in case of non-critical failure
    *row = 1;
    *col = 1;

    // --- Check if Input is a Terminal ---
    if (!pscalRuntimeStdinIsInteractive()) {
        ret_status = 0; // Non-interactive: fall back to default 1,1 silently.
        goto cleanup;
    }

    // Some callers may have left stdin in non-blocking mode; temporarily
    // make it blocking so VTIME/VMIN can take effect.
    stdin_flags = vmStdinFcntl(F_GETFL, 0);
    if (stdin_flags != -1 && (stdin_flags & O_NONBLOCK)) {
        if (vmStdinFcntl(F_SETFL, stdin_flags & ~O_NONBLOCK) == 0) {
            restore_blocking = true;
        }
    }

    // --- Save Current Terminal Settings ---
    if (vmTcgetattr(STDIN_FILENO, &oldt) < 0) {
        perror("getCursorPosition: tcgetattr failed");
        goto cleanup; // Critical failure
    }

    // --- Prepare and Set Raw Mode ---
    newt = oldt;
    newt.c_lflag &= ~(ICANON | ECHO); // Disable canonical mode and echo
    newt.c_cc[VMIN] = 0;              // Non-blocking; we'll poll below
    newt.c_cc[VTIME] = 0;

    if (vmTcsetattr(STDIN_FILENO, TCSANOW, &newt) < 0) {
        int setup_errno = errno;
        perror("getCursorPosition: tcsetattr (set raw) failed");
        // Attempt to restore original settings even if setting new ones failed
        vmTcsetattr(STDIN_FILENO, TCSANOW, &oldt); // Best effort restore
        errno = setup_errno; // Restore errno for accurate reporting
        goto cleanup; // Critical failure
    }
    termiosApplied = true;

    // --- Write DSR Query ---
    static const char dsr_query[] = "\x1B[6n"; // ANSI Device Status Report for cursor position
    fflush(stdout); // the terminal answers for what it has got: a GotoXY may still wait here
    if (write(STDOUT_FILENO, dsr_query, sizeof(dsr_query) - 1) == -1) {
        int write_errno = errno;
        perror("getCursorPosition: write DSR query failed");
        errno = write_errno;
        goto cleanup; // Critical failure
    }
    query_sent = true;

    // --- Read Response ---
    memset(buf, 0, sizeof(buf));
    i = 0;
    int elapsed_ms = 0;
    const int poll_step_ms = 10;
    const int max_wait_ms = 150; // keep cursor probe lightweight
#if defined(PSCAL_TARGET_IOS)
    while (i < (int)sizeof(buf) - 1 && elapsed_ms <= max_wait_ms) {
        errno = 0;
        ssize_t bytes_read = vprocSessionReadInputShimMode(&ch, 1, true);
        read_errno = errno;
        if (bytes_read == 1) {
            buf[i++] = ch;
            if (ch == 'R') {
                break;
            }
            elapsed_ms = 0; // reset timer on progress
            continue;
        }
        if (bytes_read == 0) {
            break;
        }
        /* EINTR comes at once, and each time, while Ctrl-C waits for the VM to see it. */
        if (bytes_read < 0 && (read_errno == EAGAIN || read_errno == EWOULDBLOCK || read_errno == EINTR)) {
            usleep((useconds_t)poll_step_ms * 1000);
            elapsed_ms += poll_step_ms;
            continue;
        }
        break;
    }
#else
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    while (i < (int)sizeof(buf) - 1 && elapsed_ms <= max_wait_ms) {
        int pr = poll(&pfd, 1, poll_step_ms);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            errno = 0;
            ssize_t bytes_read = read(STDIN_FILENO, &ch, 1);
            read_errno = errno;
            if (bytes_read == 1) {
                buf[i++] = ch;
                if (ch == 'R') {
                    break;
                }
                elapsed_ms = 0; // reset timer on progress
                continue;
            }
            if (bytes_read < 0 && (read_errno == EAGAIN || read_errno == EWOULDBLOCK)) {
                continue;
            }
            break;
        }
        elapsed_ms += poll_step_ms;
    }
#endif
    // Give a brief grace period for late-arriving bytes so they don't leak into
    // subsequent user input (observed on iOS terminals).
    if (i < (int)sizeof(buf) - 1 && buf[i != 0 ? i - 1 : 0] != 'R') {
        int grace_ms = 100;
#if defined(PSCAL_TARGET_IOS)
        while (grace_ms > 0 && i < (int)sizeof(buf) - 1) {
            errno = 0;
            ssize_t bytes_read = vprocSessionReadInputShimMode(&ch, 1, true);
            read_errno = errno;
            if (bytes_read == 1) {
                buf[i++] = ch;
                if (ch == 'R') {
                    break;
                }
                continue;
            }
            if (bytes_read == 0) {
                break;
            }
            if (bytes_read < 0 && (read_errno == EAGAIN || read_errno == EWOULDBLOCK || read_errno == EINTR)) {
                usleep(10 * 1000);
            } else {
                break;
            }
            grace_ms -= 10;
        }
#else
        while (grace_ms > 0 && i < (int)sizeof(buf) - 1) {
            int pr = poll(&pfd, 1, 10);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                errno = 0;
                ssize_t bytes_read = read(STDIN_FILENO, &ch, 1);
                read_errno = errno;
                if (bytes_read == 1) {
                    buf[i++] = ch;
                    if (ch == 'R') {
                        break;
                    }
                    continue;
                }
                if (bytes_read < 0 && (read_errno == EAGAIN || read_errno == EWOULDBLOCK)) {
                    // keep waiting within grace window
                } else {
                    break;
                }
            }
            grace_ms -= 10;
        }
#endif
    }
    buf[i] = '\0'; // Null-terminate the buffer

    // --- Parse Response ---
    // Expected format: \x1B[<row>;<col>R
    int parsed_row = 0, parsed_col = 0;
    if (i > 0 && buf[0] == '\x1B' && buf[1] == '[' && buf[i-1] == 'R') {
        // Attempt to parse using sscanf
        if (sscanf(buf, "\x1B[%d;%dR", &parsed_row, &parsed_col) == 2) {
            *row = parsed_row;
            *col = parsed_col;
            ret_status = 0; // Success!
#ifdef DEBUG
            if (dumpExec) fprintf(stderr, "[DEBUG] getCursorPosition: Parsed Row=%d, Col=%d from response '%s'\n", *row, *col, buf);
#endif
        } else {
#ifdef DEBUG
             if (dumpExec) fprintf(stderr, "Warning: Failed to parse cursor position response values: '%s'\n", buf);
#endif
             ret_status = 0; // Non-critical failure, return default 1,1
        }
    } else {
#ifdef DEBUG
         if (dumpExec) fprintf(stderr, "Warning: Invalid or incomplete cursor position response format: '%s'\n", buf);
#endif
         ret_status = 0; // Non-critical failure, return default 1,1
    }

cleanup:
    if (query_sent && !(i > 0 && buf[i - 1] == 'R')) {
        atomic_store(&g_vm_dsr_reply_pending, true);
    }
    /* Flush any pending input so delayed DSR replies don't echo later. */
    tcflush(STDIN_FILENO, TCIFLUSH);
    /* Drain any residual DSR bytes so later reads (e.g., ReadKey) are not
     * satisfied by a leftover ESC[ row ; col R response. */
    {
#if defined(PSCAL_TARGET_IOS)
        char discard[64];
        while (true) {
            errno = 0;
            ssize_t drained = vprocSessionReadInputShimMode(discard, sizeof(discard), true);
            if (drained > 0) {
                continue;
            }
            if (drained == 0) {
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == EBADF) {
                break;
            }
            break;
        }
#else
        int cur_flags = fcntl(STDIN_FILENO, F_GETFL);
        if (cur_flags != -1 && (cur_flags & O_NONBLOCK) == 0) {
            if (fcntl(STDIN_FILENO, F_SETFL, cur_flags | O_NONBLOCK) == 0) {
                char discard[64];
                while (read(STDIN_FILENO, discard, sizeof(discard)) > 0) {
                }
                fcntl(STDIN_FILENO, F_SETFL, cur_flags);
            }
        }
#endif
    }

    // --- Restore Original Terminal Settings ---
    if (termiosApplied) {
        if (vmTcsetattr(STDIN_FILENO, TCSANOW, &oldt) < 0) {
            perror("getCursorPosition: tcsetattr (restore) failed - Terminal state may be unstable!");
            // Continue processing, but be aware terminal might be left in raw mode
        }
    }
    if (restore_blocking && stdin_flags != -1) {
        vmStdinFcntl(F_SETFL, stdin_flags);
    }
    return ret_status; // 0 for success or non-critical error, -1 for critical error
}

Value vmBuiltinKeypressed(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "KeyPressed expects 0 arguments.");
        return makeBoolean(false);
    }
    fflush(stdout);
    vmEnableRawMode();

    int bytes_available = 0;
#if defined(PSCAL_TARGET_IOS)
    vprocIoctlShim(STDIN_FILENO, FIONREAD, &bytes_available);
#else
    ioctl(STDIN_FILENO, FIONREAD, &bytes_available);
#endif
    return makeBoolean(bytes_available > 0);
}

Value vmBuiltinPollkeyany(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "PollKeyAny expects 0 arguments.");
        return makeInt(0);
    }

#ifdef SDL
    SDL_Keycode sdl_code;
    if (sdlPollNextKey(&sdl_code)) {
        return makeInt((int)sdl_code);
    }
#endif

    vmEnableRawMode();
    int bytes_available = 0;
#if defined(PSCAL_TARGET_IOS)
    vprocIoctlShim(STDIN_FILENO, FIONREAD, &bytes_available);
#else
    ioctl(STDIN_FILENO, FIONREAD, &bytes_available);
#endif
    if (bytes_available > 0) {
        unsigned char ch_byte = 0;
#if defined(PSCAL_TARGET_IOS)
        if (vprocReadShim(STDIN_FILENO, &ch_byte, 1) == 1) {
#else
        if (read(STDIN_FILENO, &ch_byte, 1) == 1) {
#endif
            return makeInt((int)ch_byte);
        }
    }

    return makeInt(0);
}

Value vmBuiltinReadkey(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0 && arg_count != 1) {
        runtimeError(vm, "ReadKey expects 0 or 1 argument.");
        return makeChar('\0');
    }

    fflush(stdout);
    int c = 0;
    for (;;) {
        bool no_more = false;
        /* Ctrl-C is left for the VM's own interrupt check, which ends the program as it does
         * anywhere else, or for the shell's. */
        if (pscalRuntimeSigintPending() ||
            (frontendIsShell() ? shellRuntimeInterruptPending() : vprocInterruptPending() || vmIsEnding(vm))) {
            c = 0;
            break;
        }
#if defined(PSCAL_TARGET_IOS)
        if (pscalRuntimeConsumeSigtstp()) {
            char scratch[1] = {'\0'};
            if (vmHandleCtrlZReadRequest(vm, scratch)) {
                continue;
            }
            c = 0;
            break;
        }
#endif
#ifdef SDL
        if (sdlIsGraphicsActive()) {
            c = sdlFetchReadKeyChar(vm);
            if (c < 0) {
                c = 0;
            }
        } else
#endif
        {
            vmEnableRawMode();
            c = readKeyFetchConsoleByte(vm, &no_more);
        }

        if (no_more) {
            break;  // #0, as Free Pascal's Crt gives; this waited for ever, at full speed
        }
        if (c == 0) {
            struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
            (void)poll(&pfd, 1, 10);
            continue;
        }

#if defined(PSCAL_TARGET_IOS)
        /* Caret notation ("^C" typed as two characters) means a control key
         * only in the iOS app's session input; on a terminal "^" is a key
         * like any other, and the "c" after it aborted the program. */
        if (gReadKeyPendingCaretControl) {
            gReadKeyPendingCaretControl = false;
            if (c == 'C' || c == 'c') {
                vmInterruptHere(vm);
                c = 0;
                break;
            }
            if (c == 'Z' || c == 'z') {
                char scratch[1] = {'\0'};
                if (vmHandleCtrlZReadRequest(vm, scratch)) {
                    continue;
                }
                c = 0;
                break;
            }
        }

        if (c == '^') {
            gReadKeyPendingCaretControl = true;
            break;
        }
#endif
        if (c == 0x03) { // Ctrl-C
            /* The key as a byte (isig off) is the same interrupt. */
            vmInterruptHere(vm);
            c = 0;
            break;
        }
        if (c == 0x1a) { // Ctrl-Z
#if defined(PSCAL_TARGET_IOS)
            char scratch[1] = {'\0'};
            if (vmHandleCtrlZReadRequest(vm, scratch)) {
                continue;
            }
            c = 0;
            break;
#else
            if (vm) {
                vm->abort_requested = false;
                vm->exit_requested = true;
                vm->suspend_unwind_requested = true;
            }
            shellRuntimeSetLastStatus(128 + SIGTSTP);
            c = 0;
            break;
#endif
        }
        break;
    }

    if (arg_count == 1) {
        if (VALUE_TYPE(args[0]) != TYPE_POINTER || AS_POINTER(args[0]) == NULL) {
            runtimeError(vm, "ReadKey argument must be a VAR char.");
        } else {
            Value* dst = (Value*)AS_POINTER(args[0]);
                if (VALUE_TYPE(*dst) == TYPE_CHAR) {
                    SET_CHAR_VALUE(dst, c);
                    SET_INT_VALUE(dst, AS_CHAR(*dst));
                } else {
                    runtimeError(vm, "ReadKey argument must be of type CHAR.");
                }
        }
    }

    return makeChar(c);
}

Value vmBuiltinQuitrequested(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "QuitRequested expects 0 arguments.");
        // Return a default value in case of error
        return makeBoolean(false);
    }
    // Access the global flag and return it as a Pscal boolean
    return makeBoolean(atomic_load(&break_requested) != 0);
}

static Value crtGotoxy(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "GotoXY expects 2 integer arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    long long x = AS_INTEGER(args[0]);
    long long y = AS_INTEGER(args[1]);
    long long absX = gWindowLeft + x - 1;
    long long absY = gWindowTop + y - 1;
    if (gCrtScreen) {
        /* As in Free Pascal, a place outside the window is none. */
        if (gWindowRight > 0 && frontendIsPascal() &&
            (x < 1 || y < 1 || absX > gWindowRight || absY > gWindowBottom)) return makeVoid();
        gCrtScreen->row = absY < 1 ? 1 : absY > gCrtScreen->rows ? gCrtScreen->rows : (int)absY;
        gCrtScreen->col = absX < 1 ? 1 : absX > gCrtScreen->cols ? gCrtScreen->cols : (int)absX;
        gCrtScreen->known = true;
    }
    printf("\x1B[%lld;%lldH", absY, absX);
    return makeVoid();
}

Value vmBuiltinGotoxy(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtGotoxy, vm, arg_count, args);
}

/* The value of TextAttr in a program that uses crt, or NULL. */
static Value* crtTextAttr(VM* vm) {
    int slot = vm && vm->chunk ? vm->chunk->global_text_attr_slot : -1;
    if (slot < 0) return NULL;
    Value* attr = vm->chunk->global_slots[slot].symbol->value;
    return IS_INTLIKE(*attr) ? attr : NULL;
}

/* A program assigns TextAttr as any other variable. What it holds is in force from the next text on, and is what
 * the next change of a colour starts from. */
static void takeTextAttr(VM* vm) {
    Value* attr = crtTextAttr(vm);
    if (!attr) return;
    uint8_t wanted = (uint8_t)VAL_INT(*attr);
    if (wanted != computeCurrentTextAttr()) setCurrentTextAttrFromByte(wanted);
}

/* The colours have changed: TextAttr says so. */
static void giveTextAttr(VM* vm) {
    markTextAttrDirty();
    Value* attr = crtTextAttr(vm);
    if (attr) SET_INT_VALUE(attr, computeCurrentTextAttr());
}

Value vmBuiltinTextcolor(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "TextColor expects 1 integer argument.");
        return makeVoid();
    }
    takeTextAttr(vm);
    long long colorCode = AS_INTEGER(args[0]);
    // Reduced into 0..15 also for a negative code (C's % keeps the sign,
    // and TextColor(-100) indexed the colour table at -4).
    gCurrentTextColor = (int)(((colorCode % 16) + 16) % 16);
    gCurrentTextBold = (colorCode >= 8 && colorCode <= 15);
    gCurrentColorIsExt = false;

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinTextbackground(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "TextBackground expects 1 integer argument.");
        return makeVoid();
    }
    takeTextAttr(vm);
    gCurrentTextBackground = (int)(((AS_INTEGER(args[0]) % 8) + 8) % 8);
    gCurrentBgIsExt = false;

    giveTextAttr(vm);
    return makeVoid();
}
Value vmBuiltinTextcolore(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "TextColorE expects an integer argument.");
        return makeVoid();
    }
    takeTextAttr(vm);
    gCurrentTextColor = (int)AS_INTEGER(args[0]);
    gCurrentTextBold = false;
    gCurrentColorIsExt = true;

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinTextbackgrounde(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "TextBackgroundE expects 1 integer argument.");
        return makeVoid();
    }
    takeTextAttr(vm);
    gCurrentTextBackground = (int)AS_INTEGER(args[0]);
    gCurrentBgIsExt = true;

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinBoldtext(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "BoldText expects no arguments.");
        return makeVoid();
    }
    takeTextAttr(vm);
    gCurrentTextBold = true;

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinUnderlinetext(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "UnderlineText expects no arguments.");
        return makeVoid();
    }
    gCurrentTextUnderline = true;
    markTextAttrDirty();
    return makeVoid();
}

Value vmBuiltinBlinktext(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "BlinkText expects no arguments.");
        return makeVoid();
    }
    takeTextAttr(vm);
    gCurrentTextBlink = true;

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinLowvideo(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "LowVideo expects no arguments.");
        return makeVoid();
    }
    takeTextAttr(vm);
    gCurrentTextBold = false;
    gCurrentTextColor &= 0x07;

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinNormvideo(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "NormVideo expects no arguments.");
        return makeVoid();
    }
    gCurrentTextColor = 7;
    gCurrentTextBackground = 0;
    gCurrentTextBold = false;
    gCurrentColorIsExt = false;
    gCurrentBgIsExt = false;
    gCurrentTextUnderline = false;
    gCurrentTextBlink = false;
    if (!vmShouldBypassTerminalControl()) {
        printf("\x1B[0m");
        fflush(stdout);
    }

    giveTextAttr(vm);
    return makeVoid();
}

static Value crtClrscr(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "ClrScr expects no arguments.");
        return makeVoid();
    }

    if (!pscalRuntimeStdoutIsInteractive()) {
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }

    /* The terminal fills what it clears with the background in force. */
    takeTextAttr(vm);
    const bool coloured = frontendIsPascal() && applyCurrentTextAttributes(stdout);
    if (!gCrtScreen && vmProgramHasWindows(vm)) {
        int rows = 24, cols = 80;
        getTerminalSize(&rows, &cols);
        crtScreenStart(rows, cols);
    }
    if (gCrtScreen) {
        CrtScreen *s = gCrtScreen;
        const bool window = gWindowRight > 0;
        char look[64] = "";
        if (coloured) crtCurrentLook(look);
        const uint16_t blank = crtLook(s, look);
        s->row = gWindowTop;
        s->col = gWindowLeft;
        s->known = true;
        for (int row = gWindowTop; row <= (window ? gWindowBottom : s->rows) && row <= s->rows; row++) {
            crtBlank(s, row, gWindowLeft, window && gWindowRight < s->cols ? gWindowRight : s->cols, blank);
        }
    }
    if (gWindowRight > 0) {
        for (int row = gWindowTop; row <= gWindowBottom; ++row) {
            printf("\x1B[%d;%dH\x1B[%dX", row, gWindowLeft, gWindowRight - gWindowLeft + 1);
        }
        printf("\x1B[%d;%dH", gWindowTop, gWindowLeft);
    } else {
        /* Prefer the portable clear-screen sequence that embedded terminals reliably honor. */
        fputs("\x1B[2J\x1B[H", stdout);
    }
    if (coloured) resetTextAttributes(stdout);
    fflush(stdout);

    return makeVoid();
}

Value vmBuiltinClrscr(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtClrscr, vm, arg_count, args);
}

static Value crtClreol(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "ClrEol expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    /* Only a window makes it necessary to ask where the cursor is: some embedded terminals don't take that well. */
    int row = 0, column = 0;
    takeTextAttr(vm);
    const bool coloured = frontendIsPascal() && applyCurrentTextAttributes(stdout);
    if (gCrtScreen) {
        CrtScreen *s = gCrtScreen;
        char look[64] = "";
        if (coloured) crtCurrentLook(look);
        crtFindCursor(s);
        const CrtArea a = crtArea(s);
        const int from = s->col > a.right ? a.right : s->col;
        crtBlank(s, s->row, from, a.right, crtLook(s, look));
        if (a.right < s->cols) printf("\x1B[%dX", a.right - from + 1);
        else printf("\x1B[K");
    } else if (gWindowRight > 0 && pscalRuntimeStdinIsInteractive() && pscalRuntimeStdoutIsInteractive() &&
        getCursorPosition(&row, &column) == 0 && column <= gWindowRight) {
        printf("\x1B[%dX", gWindowRight - column + 1);
    } else {
        printf("\x1B[K");
    }
    if (coloured) resetTextAttributes(stdout);
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinClreol(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtClreol, vm, arg_count, args);
}

Value vmBuiltinHidecursor(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "HideCursor expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    printf("\x1B[?25l");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinShowcursor(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "ShowCursor expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    printf("\x1B[?25h");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinCursoroff(VM* vm, int arg_count, Value* args) {
    return vmBuiltinHidecursor(vm, arg_count, args);
}

Value vmBuiltinCursoron(VM* vm, int arg_count, Value* args) {
    return vmBuiltinShowcursor(vm, arg_count, args);
}

static Value crtDeline(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "DelLine expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    takeTextAttr(vm);
    if (gCrtScreen) crtLineAtCursor(gCrtScreen, 1);
    else printf("\x1B[M");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinDeline(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtDeline, vm, arg_count, args);
}

static Value crtInsline(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "InsLine expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    takeTextAttr(vm);
    if (gCrtScreen) crtLineAtCursor(gCrtScreen, -1);
    else printf("\x1B[L");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinInsline(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtInsline, vm, arg_count, args);
}

Value vmBuiltinInvertcolors(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "InvertColors expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    printf("\x1B[7m");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinNormalcolors(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "NormalColors expects no arguments.");
        return makeVoid();
    }
    gCurrentTextColor = 7;
    gCurrentTextBackground = 0;
    gCurrentTextBold = false;
    gCurrentColorIsExt = false;
    gCurrentBgIsExt = false;
    gCurrentTextUnderline = false;
    gCurrentTextBlink = false;
    if (!vmShouldBypassTerminalControl()) {
        printf("\x1B[0m");
        fflush(stdout);
    }

    giveTextAttr(vm);
    return makeVoid();
}

Value vmBuiltinBeep(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "Beep expects no arguments.");
        return makeVoid();
    }
    fputc('\a', stdout);
    fflush(stdout);
    return makeVoid();
}

static Value crtSavecursor(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "SaveCursor expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    if (gCrtScreen) {
        crtFindCursor(gCrtScreen);
        gCrtScreen->kept_row = gCrtScreen->row;
        gCrtScreen->kept_col = gCrtScreen->col > gCrtScreen->cols ? gCrtScreen->cols : gCrtScreen->col;
    }
    printf("\x1B[s");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinSavecursor(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtSavecursor, vm, arg_count, args);
}

static Value crtRestorecursor(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "RestoreCursor expects no arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    if (gCrtScreen) {
        gCrtScreen->row = gCrtScreen->kept_row;
        gCrtScreen->col = gCrtScreen->kept_col;
        gCrtScreen->known = true;
    }
    printf("\x1B[u");
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinRestorecursor(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtRestorecursor, vm, arg_count, args);
}

static Value crtPushscreen(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "PushScreen expects no arguments.");
        return makeVoid();
    }
    if (pscalRuntimeStdoutIsInteractive()) {
        if (vm_color_stack_depth == 0) {
            vmPushColorState(); // the base colours, restored at exit
        }
        vmPushColorState();
        if (vm_alt_screen_depth == 0) {
            const char enter_alt[] = "\x1B[?1049h";
            if (write(STDOUT_FILENO, enter_alt, sizeof(enter_alt) - 1) != (ssize_t)(sizeof(enter_alt) - 1)) {
                perror("vmBuiltinPushscreen: write enter_alt");
            }
            CrtScreen *s = gCrtScreen;
            CrtCell *fresh = s && !s->under ? crtCells(s->rows, s->cols) : NULL;
            if (fresh) {
                s->under = s->cells;
                s->under_row = s->row;
                s->under_col = s->col;
                s->cells = fresh;
            }
        }
        vm_alt_screen_depth++;
        vmRestoreColorState();
        fflush(stdout);
    }
    return makeVoid();
}

Value vmBuiltinPushscreen(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtPushscreen, vm, arg_count, args);
}

static Value crtPopscreen(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0) {
        runtimeError(vm, "PopScreen expects no arguments.");
        return makeVoid();
    }
    if (vm_alt_screen_depth > 0) {
        vm_alt_screen_depth--;
        vmPopColorState();
        if (pscalRuntimeStdoutIsInteractive()) {
            if (vm_alt_screen_depth == 0) {
                const char exit_alt[] = "\x1B[?1049l";
                if (write(STDOUT_FILENO, exit_alt, sizeof(exit_alt) - 1) != (ssize_t)(sizeof(exit_alt) - 1)) {
                    perror("vmBuiltinPopscreen: write exit_alt");
                }
                CrtScreen *s = gCrtScreen;
                if (s && s->under) {
                    free(s->cells);
                    s->cells = s->under;
                    s->under = NULL;
                    s->row = s->under_row;
                    s->col = s->under_col;
                    s->known = true;
                }
            }
            vmRestoreColorState();
            fflush(stdout);
        }
    }
    return makeVoid();
}

Value vmBuiltinPopscreen(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtPopscreen, vm, arg_count, args);
}

Value vmBuiltinHighvideo(VM* vm, int arg_count, Value* args) {
    return vmBuiltinBoldtext(vm, arg_count, args);
}

static Value crtWindow(VM* vm, int arg_count, Value* args) {
    if (arg_count != 4 ||
        !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[1]) ||
        !IS_INTLIKE(args[2]) || !IS_INTLIKE(args[3])) {
        runtimeError(vm, "Window expects 4 integer arguments.");
        return makeVoid();
    }
    if (vmShouldBypassTerminalControl()) {
        return makeVoid();
    }
    int screen_rows = 24, screen_cols = 80;
    getTerminalSize(&screen_rows, &screen_cols);
    crtScreenStart(screen_rows, screen_cols);

    gWindowLeft = (int)AS_INTEGER(args[0]);
    gWindowTop = (int)AS_INTEGER(args[1]);
    gWindowRight = (int)AS_INTEGER(args[2]);
    gWindowBottom = (int)AS_INTEGER(args[3]);

    if (gWindowLeft > screen_cols) gWindowLeft = screen_cols;
    if (gWindowTop > screen_rows) gWindowTop = screen_rows;
    if (gWindowLeft < 1) gWindowLeft = 1;
    if (gWindowTop < 1) gWindowTop = 1;
    if (gWindowRight < gWindowLeft) gWindowRight = gWindowLeft;
    if (gWindowBottom < gWindowTop) gWindowBottom = gWindowTop;
    if (gWindowRight > screen_cols) gWindowRight = screen_cols;
    if (gWindowBottom > screen_rows) gWindowBottom = screen_rows;

    /* The whole screen is no window. A terminal can't scroll a single row. */
    if (gWindowLeft == 1 && gWindowTop == 1 && gWindowRight == screen_cols && gWindowBottom == screen_rows) {
        gWindowRight = gWindowBottom = 0;
    }
    gTerminalScrollsRows = gWindowBottom > gWindowTop;
    if (gTerminalScrollsRows) {
        printf("\x1B[%d;%dr", gWindowTop, gWindowBottom);
    } else {
        printf("\x1B[r");
    }
    printf("\x1B[%d;%dH", gWindowTop, gWindowLeft);
    if (gCrtScreen) {
        gCrtScreen->row = gWindowTop;
        gCrtScreen->col = gWindowLeft;
        gCrtScreen->known = true;
    }
    fflush(stdout);
    return makeVoid();
}

Value vmBuiltinWindow(VM* vm, int arg_count, Value* args) {
    return crtHoldingScreen(crtWindow, vm, arg_count, args);
}

/* Assign(F, '') names the standard streams, as in Free Pascal: a text file
 * so assigned reads standard input after Reset and writes standard output
 * after Rewrite or Append. Returns true when that applied. */
static bool vmOpenStandardTextFile(Value *fileVarLValue, bool for_reading) {
    const char *name = FILE_FILENAME(*fileVarLValue);
    if (!name || name[0] != '\0' || FILE_ELEMENT_TYPE(*fileVarLValue) != TYPE_VOID ||
        FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue)) {
        return false;
    }
    AS_FILE(*fileVarLValue) = for_reading ? stdin : stdout;
    last_io_error = 0;
    return true;
}

/* Opens the file that a file variable names, or, where it may not be written, in MODE_IF_READ_ONLY if that
 * isn't NULL. A FIFO's other end may be for another thread to open, so nobody waits for the run's lock. */
static void vmOpenFileValue(VM *vm, Value *file_value, const char *mode, const char *mode_if_read_only) {
    char *path = strdup(FILE_FILENAME(*file_value));
    const int locks = vmRunLockRelease(vm);
    FILE *file = path ? vmOpenFile(vm, path, mode) : NULL;
    if (path && !file && mode_if_read_only && (errno == EACCES || errno == EROFS || errno == EPERM)) {
        file = vmOpenFile(vm, path, mode_if_read_only);
    }
    int error = errno;
    struct stat st;
    if (file && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {   // fopen(folder, "r") works, and then nothing is read
        fclose(file);
        file = NULL;
        error = EISDIR;
    }
    free(path);
    vmRunLockRetake(vm, locks);
    while (AS_FILE(*file_value)) {
        vmMaybeCloseFileValue(vm, file_value);  // another thread has opened it meanwhile
    }
    AS_FILE(*file_value) = file;
    last_io_error = file ? 0 : pascalIoFromErrno(error);
}

Value vmBuiltinRewrite(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "Rewrite requires 1 or 2 arguments.");
        return makeVoid();
    }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "Rewrite: Argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(args[0]); // Dereference the pointer

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) { runtimeError(vm, "Argument to Rewrite must be a file variable."); return makeVoid(); }
    if (arg_count == 1 && pascalReopenStdText(vm, fileVarLValue, false)) return makeVoid();
    if (FILE_FILENAME(*fileVarLValue) == NULL && frontendIsPascal()) { last_io_error = 102; return makeVoid(); }
    if (FILE_FILENAME(*fileVarLValue) == NULL) { runtimeError(vm, "File variable not assigned a name before Rewrite."); return makeVoid(); }
    vmMaybeCloseFileValue(vm, fileVarLValue);
    if (arg_count == 1 && vmOpenStandardTextFile(fileVarLValue, false)) return makeVoid();

    bool has_record_size_arg = (arg_count == 2);
    int new_record_size = FILE_RECORD_SIZE(*fileVarLValue);
    if (has_record_size_arg) {
        if (!IS_INTLIKE(args[1])) {
            runtimeError(vm, "Rewrite: Record size must be an integer value.");
            return makeVoid();
        }
        long long size_val = AS_INTEGER(args[1]);
        if (size_val <= 0 || size_val > INT_MAX) {
            runtimeError(vm, "Rewrite: Record size must be between 1 and %d.", INT_MAX);
            return makeVoid();
        }
        new_record_size = (int)size_val;
        FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue) = true;
    } else if (new_record_size <= 0 || FILE_ELEMENT_TYPE(*fileVarLValue) == TYPE_UNKNOWN) {
        /* An untyped file opened with no record size has 128-byte records
         * again, whatever an earlier Reset(F, n) set. */
        new_record_size = PSCAL_DEFAULT_FILE_RECORD_SIZE;
        FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue) = false;
    }
    FILE_RECORD_SIZE(*fileVarLValue) = new_record_size;

    bool use_binary_mode = has_record_size_arg || FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue) ||
                           FILE_ELEMENT_TYPE(*fileVarLValue) != TYPE_VOID;
    /* A typed or untyped file is open for reading and writing, as Free
     * Pascal's default FileMode (2) opens it. */
    vmOpenFileValue(vm, fileVarLValue, use_binary_mode ? "w+b" : "w", NULL);
    return makeVoid();
}

Value vmBuiltinSqrt(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "sqrt expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    long double x = IS_INTLIKE(arg) ? (long double)AS_INTEGER(arg) : AS_REAL(arg);
    if (x < 0) { runtimeError(vm, "sqrt expects a non-negative argument."); return makeReal(0.0); }
    if (VALUE_TYPE(arg) == TYPE_LONG_DOUBLE) {
        return makeLongDouble(sqrtl(x));
    }
    return makeReal(sqrt((double)x));
}

Value vmBuiltinExp(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "exp expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(exp(x));
}

Value vmBuiltinLn(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "ln expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    if (x <= 0) { runtimeError(vm, "ln expects a positive argument."); return makeReal(0.0); }
    return makeReal(log(x));
}

Value vmBuiltinCos(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "cos expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(cos(x));
}

Value vmBuiltinSin(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "sin expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(sin(x));
}

Value vmBuiltinTan(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "tan expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(tan(x));
}

Value vmBuiltinAtan2(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) {
        runtimeError(vm, "atan2 expects 2 arguments.");
        return makeReal(0.0);
    }

    Value yArg = args[0];
    Value xArg = args[1];
    double y = IS_INTLIKE(yArg) ? (double)AS_INTEGER(yArg) : (double)AS_REAL(yArg);
    double x = IS_INTLIKE(xArg) ? (double)AS_INTEGER(xArg) : (double)AS_REAL(xArg);
    return makeReal(atan2(y, x));
}

Value vmBuiltinArctan(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "arctan expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(atan(x));
}

Value vmBuiltinArcsin(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "arcsin expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(asin(x));
}

Value vmBuiltinArccos(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "arccos expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    return makeReal(acos(x));
}

Value vmBuiltinCotan(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "cotan expects 1 argument."); return makeReal(0.0); }
    Value arg = args[0];
    double x = IS_INTLIKE(arg) ? (double)AS_INTEGER(arg) : (double)AS_REAL(arg);
    double t = tan(x);
    return makeReal(1.0 / t);
}

Value vmBuiltinPower(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) {
        runtimeError(vm, "power expects 2 arguments.");
        return makeReal(0.0);
    }

    bool base_is_int = IS_INTLIKE(args[0]);
    bool exp_is_int  = IS_INTLIKE(args[1]);

    /* Pascal's Power is Real whatever its arguments, as Free Pascal's
     * Math.Power (the type pass already types the call Real). */
    if (base_is_int && exp_is_int && !frontendIsPascal()) {
        long long base = AS_INTEGER(args[0]);
        long long exp  = AS_INTEGER(args[1]);
        if (exp >= 0) {
            long long result = 1;
            long long b = base;
            long long e = exp;
            bool overflow = false;
            while (e > 0 && !overflow) {
                if (e & 1) {
                    overflow |= __builtin_mul_overflow(result, b, &result);
                }
                e >>= 1;
                if (e)
                    overflow |= __builtin_mul_overflow(b, b, &b);
            }
            if (!overflow) {
                return pscalIntResultLike2(args[0], args[1], result);
            }
            // fall through to real computation on overflow
        }
        // negative exponent falls through to real computation
    }

    double base = base_is_int ? (double)AS_INTEGER(args[0]) : (double)AS_REAL(args[0]);
    double exponent = exp_is_int ? (double)AS_INTEGER(args[1]) : (double)AS_REAL(args[1]);
    return makeReal(pow(base, exponent));
}

Value vmBuiltinLog10(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "log10 expects 1 argument."); return makeReal(0.0); }
    double x = IS_INTLIKE(args[0]) ? (double)AS_INTEGER(args[0]) : (double)AS_REAL(args[0]);
    return makeReal(log10(x));
}

Value vmBuiltinSinh(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "sinh expects 1 argument."); return makeReal(0.0); }
    double x = IS_INTLIKE(args[0]) ? (double)AS_INTEGER(args[0]) : (double)AS_REAL(args[0]);
    return makeReal(sinh(x));
}

Value vmBuiltinCosh(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "cosh expects 1 argument."); return makeReal(0.0); }
    double x = IS_INTLIKE(args[0]) ? (double)AS_INTEGER(args[0]) : (double)AS_REAL(args[0]);
    return makeReal(cosh(x));
}

Value vmBuiltinTanh(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "tanh expects 1 argument."); return makeReal(0.0); }
    double x = IS_INTLIKE(args[0]) ? (double)AS_INTEGER(args[0]) : (double)AS_REAL(args[0]);
    return makeReal(tanh(x));
}

Value vmBuiltinMax(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) { runtimeError(vm, "max expects 2 arguments."); return makeInt(0); }
    /* Aether (D145): max of two Bools is a Bool; it printed 1 or 0. */
    if (frontendIsAether() && VALUE_TYPE(args[0]) == TYPE_BOOLEAN && VALUE_TYPE(args[1]) == TYPE_BOOLEAN)
        return makeBoolean(AS_BOOLEAN(args[0]) || AS_BOOLEAN(args[1]));

    bool aInt = IS_INTLIKE(args[0]);
    bool bInt = IS_INTLIKE(args[1]);

    if (aInt && bInt) {
        long long a = AS_INTEGER(args[0]);
        long long b = AS_INTEGER(args[1]);
        return pscalIntResultLike2(args[0], args[1], (a > b) ? a : b);
    } else {
        double a = aInt ? (double)AS_INTEGER(args[0]) : AS_REAL(args[0]);
        double b = bInt ? (double)AS_INTEGER(args[1]) : AS_REAL(args[1]);
        return makeReal((a > b) ? a : b);
    }
}

Value vmBuiltinMin(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) { runtimeError(vm, "min expects 2 arguments."); return makeInt(0); }
    /* Aether (D145): min of two Bools is a Bool; it printed 1 or 0. */
    if (frontendIsAether() && VALUE_TYPE(args[0]) == TYPE_BOOLEAN && VALUE_TYPE(args[1]) == TYPE_BOOLEAN)
        return makeBoolean(AS_BOOLEAN(args[0]) && AS_BOOLEAN(args[1]));

    bool aInt = IS_INTLIKE(args[0]);
    bool bInt = IS_INTLIKE(args[1]);

    if (aInt && bInt) {
        long long a = AS_INTEGER(args[0]);
        long long b = AS_INTEGER(args[1]);
        return pscalIntResultLike2(args[0], args[1], (a < b) ? a : b);
    } else {
        double a = aInt ? (double)AS_INTEGER(args[0]) : AS_REAL(args[0]);
        double b = bInt ? (double)AS_INTEGER(args[1]) : AS_REAL(args[1]);
        return makeReal((a < b) ? a : b);
    }
}

Value vmBuiltinClamp(VM* vm, int arg_count, Value* args) {
    if (arg_count != 3) { runtimeError(vm, "clamp expects 3 arguments (value, lo, hi)."); return makeInt(0); }
    /* Aether (D145): clamp of three Bools is a Bool; it printed 1 or 0. */
    if (frontendIsAether() && VALUE_TYPE(args[0]) == TYPE_BOOLEAN && VALUE_TYPE(args[1]) == TYPE_BOOLEAN &&
        VALUE_TYPE(args[2]) == TYPE_BOOLEAN) {
        int x = AS_BOOLEAN(args[0]), lo = AS_BOOLEAN(args[1]), hi = AS_BOOLEAN(args[2]);
        return makeBoolean((x < lo) ? lo : (x > hi) ? hi : x);
    }
    if (IS_INTLIKE(args[0]) && IS_INTLIKE(args[1]) && IS_INTLIKE(args[2])) {
        long long x = AS_INTEGER(args[0]);
        long long lo = AS_INTEGER(args[1]);
        long long hi = AS_INTEGER(args[2]);
        bool anyUInt64 = VALUE_TYPE(args[0]) == TYPE_UINT64 || VALUE_TYPE(args[1]) == TYPE_UINT64 || VALUE_TYPE(args[2]) == TYPE_UINT64;
        bool anyInt64 = VALUE_TYPE(args[0]) == TYPE_INT64 || VALUE_TYPE(args[1]) == TYPE_INT64 || VALUE_TYPE(args[2]) == TYPE_INT64;
        long long result = (x < lo) ? lo : (x > hi) ? hi : x;
        if (anyUInt64) return makeUInt64((unsigned long long)result);
        if (anyInt64) return makeInt64(result);
        return makeInt(result);
    }
    double x = IS_INTLIKE(args[0]) ? (double)AS_INTEGER(args[0]) : AS_REAL(args[0]);
    double lo = IS_INTLIKE(args[1]) ? (double)AS_INTEGER(args[1]) : AS_REAL(args[1]);
    double hi = IS_INTLIKE(args[2]) ? (double)AS_INTEGER(args[2]) : AS_REAL(args[2]);
    if (x < lo) return makeReal(lo);
    if (x > hi) return makeReal(hi);
    return makeReal(x);
}

Value vmBuiltinFloor(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "floor expects 1 argument."); return makeInt(0); }
    if (IS_INTLIKE(args[0])) return pscalIntResultLike1(args[0], AS_INTEGER(args[0]));
    return vmRealToIntResult(vm, "floor", floorl(AS_REAL(args[0])));
}

Value vmBuiltinCeil(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "ceil expects 1 argument."); return makeInt(0); }
    if (IS_INTLIKE(args[0])) return pscalIntResultLike1(args[0], AS_INTEGER(args[0]));
    return vmRealToIntResult(vm, "ceil", ceill(AS_REAL(args[0])));
}

Value vmBuiltinTrunc(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "trunc expects 1 argument."); return makeInt(0); }
    Value arg = args[0];
    if (IS_INTLIKE(arg)) return pscalIntResultLike1(arg, AS_INTEGER(arg));
    if (VALUE_TYPE(arg) == TYPE_CURRENCY) return makeInt64((int64_t)arg.bits / 10000);
    if (isRealType(VALUE_TYPE(arg))) return vmRealToIntResult(vm, "trunc", truncl(AS_REAL(arg)));
    runtimeError(vm, "trunc expects a numeric argument.");
    return makeInt(0);
}

static inline bool isOrdinalDelta(const Value* v) {
    return isIntlikeType(VALUE_TYPE(*v)) || VALUE_TYPE(*v) == TYPE_CHAR /* || v->type == TYPE_BOOLEAN */;
}

static inline long long coerceDeltaToI64(const Value* v) {
    switch (VALUE_TYPE(*v)) {
        case TYPE_CHAR:
            return AS_CHAR(*v);
        default:
            /* isOrdinalDelta() (the caller's gate) already restricts this
             * to intlike types or TYPE_CHAR -- AS_INTEGER's generic
             * dispatch covers every intlike width (INT8/16/32/64,
             * UINT8/16/32/64, WORD, BYTE, BOOLEAN), unlike the old
             * hand-picked switch here, which silently returned 0 (a
             * no-op delta) for any width it didn't explicitly list, e.g.
             * TYPE_INT16 ("SmallInt"). */
            return isIntlikeType(VALUE_TYPE(*v)) ? AS_INTEGER(*v) : 0;
    }
}

Value vmBuiltinOrd(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "ord expects 1 argument."); return makeInt(0); }
    Value arg = args[0];
    if (VALUE_TYPE(arg) == TYPE_CHAR || VALUE_TYPE(arg) == TYPE_WIDECHAR) return makeInt(AS_CHAR(arg));
    if (isPascalStringType(VALUE_TYPE(arg)) && AS_STRING(arg)) {
        size_t len = strlen(AS_STRING(arg));
        uint32_t codepoint = 0;
        size_t advance = 0;
        /* `len > 0` (not `len > 1`): a single-byte ASCII string (the common
         * case, e.g. ord("a")) is exactly 1 byte long and decodes in one
         * step (decodeUtf8Codepoint sets advance=1 for any byte <= 0x7F).
         * The old `len > 1` bound excluded every single-character ASCII
         * string from this branch entirely, so ord() fell through to the
         * "not an ordinal type" error for the most common input shape. */
        if (len > 0 && decodeUtf8Codepoint(AS_STRING(arg), len, &codepoint, &advance) && advance == len) {
            return makeInt((long long)codepoint);
        }
    }
    if (VALUE_TYPE(arg) == TYPE_BOOLEAN) return makeInt(VAL_INT(arg));
    if (VALUE_TYPE(arg) == TYPE_ENUM) return makeInt(AS_ENUM(arg).ordinal);
    if (IS_INTLIKE(arg)) return pscalIntResultLike1(arg, AS_INTEGER(arg));
    runtimeError(vm, "ord expects an ordinal type argument.");
    return makeInt(0);
}

/* __pas_format_field(value, width, precision): Write's `value:width:precision`
 * when the width or the precision is not a constant (`x:0:n`). A precision
 * below zero means none was given; a width below zero counts as zero. */
Value vmBuiltinPascalFormatField(VM* vm, int arg_count, Value* args) {
    if (arg_count != 3 || !IS_INTLIKE(args[1]) || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "Write field width and decimals must be integers.");
        return makeString("");
    }
    long long width = AS_INTEGER(args[1]);
    long long precision = AS_INTEGER(args[2]);
    if (width < 0) width = 0;
    if (width > 65534) width = 65534;
    if (precision > 65534) precision = 65534;
    char* buf = vmFormatWriteField(args[0], (int)width, precision < 0 ? -1 : (int)precision);
    if (!buf) {
        runtimeError(vm, "VM Error: Out of memory formatting a value for output.");
        return makeString("");
    }
    Value result = makeString(buf);
    free(buf);
    return result;
}

/* Inc(p)/Dec(p) on a typed pointer into an array, as Free Pascal steps it one
 * element at a time. An array's elements are a contiguous run of Value cells
 * (or bytes, for a packed byte array), so one element is one cell (or byte).
 * A pointer to a string's character or to a New'd variable has no run of
 * elements to step through and is refused. */
/* Bytes one Inc/Dec step moves a pointer over a string's characters or a
 * byte array: its cast type's size (PWord(@s[i]) moves 2), else 1. */
static long long pascalPointerStepBytes(const PointerObj* po) {
    switch ((VarType)po->view_type) {
        case TYPE_WORD: case TYPE_UINT16: case TYPE_INT16: return 2;
        case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT: return 4;
        case TYPE_INT64: case TYPE_UINT64: case TYPE_DOUBLE: return 8;
        default: return 1;
    }
}

static bool pascalStepPointer(VM* vm, Value* target, long long delta, const char* op) {
    PointerObj* po = PSCAL_VALUE_PTR(*target, PointerObj);
    if (!po || !po->address) {
        runtimeError(vm, "Cannot %s a nil pointer.", op);
        return false;
    }
    uint8_t view = po->view_type;
    if (po->base_type_node == BYTE_ARRAY_PTR_SENTINEL ||
        (po->base_type_node == STRING_CHAR_PTR_SENTINEL && po->retained_string && !po->string_index_is_codepoint)) {
        delta *= pascalPointerStepBytes(po);
    }
    if (po->base_type_node == STRING_CHAR_PTR_SENTINEL && po->retained_string &&
        !po->string_index_is_codepoint) {
        /* A PChar into a string: the next (or an earlier) character, as far
         * as the #0 after the last one. */
        const char* buf = po->retained_string->buffer;
        long long len = buf ? (long long)strlen(buf) : 0;
        long long pos = (long long)(ptrdiff_t)po->string_index + delta;
        /* Free Pascal lets a PChar step before or past its string (Dec(p)
         * from the first character, then p[1]); a read or write through it
         * is what is checked. Far outside is surely a bug. */
        if (pos < -len - 1 || pos > 2 * len + 1) {
            runtimeError(vm, "Cannot %s this PChar to position %lld: it is far outside its string (%lld characters and the #0 after them).",
                         op, pos, len);
            return false;
        }
        Value stepped = makeStringObjCharPointer(po->retained_string, (size_t)(ptrdiff_t)pos);
        PSCAL_VALUE_PTR(stepped, PointerObj)->view_type = view;
        freeValue(target);
        *target = stepped;
        return true;
    }
    if (po->base_type_node == STRING_CHAR_PTR_SENTINEL || po->retained_string ||
        po->base_type_node == OWNED_POINTER_SENTINEL ||
        po->base_type_node == SHELL_FUNCTION_PTR_SENTINEL) {
        runtimeError(vm, "Cannot %s this pointer: it does not point into an array.", op);
        return false;
    }
    Value stepped = makeCopyOfValue(target);
    PointerObj* npo = PSCAL_VALUE_PTR(stepped, PointerObj);
    if (po->base_type_node == BYTE_ARRAY_PTR_SENTINEL) {
        npo->address = (Value*)((uint8_t*)po->address + delta);
    } else {
        npo->address = po->address + delta;
    }
    npo->extent -= delta;
    freeValue(target);
    *target = stepped;
    return true;
}

/* Inc/Dec of an element of a packed byte array (`Inc(Bytes[k])`, `Inc(p^[i])`):
 * the argument is the address of a raw byte, not of a Value. */
static bool pascalStepByteElement(VM* vm, const Value* arg, long long delta, const char* verb) {
    if (PTR_BASE_TYPE_NODE(*arg) == STRING_CHAR_PTR_SENTINEL) {
        /* Inc(s[i]): the character of a string, by byte position. */
        PointerObj* po = PSCAL_VALUE_PTR(*arg, PointerObj);
        char* at = po ? (char*)po->address : NULL;
        if (po && po->retained_string) {
            if (po->string_index_is_codepoint) {
                runtimeError(vm, "Cannot %s a character of a UnicodeString in place.",
                             delta >= 0 ? "Inc" : "Dec");
                return true;
            }
            char* buf = po->retained_string->buffer;
            long long pos = (long long)(ptrdiff_t)po->string_index;
            at = (buf && pos >= 0 && !memchr(buf, '\0', (size_t)pos + 1)) ? buf + pos : NULL;
        }
        if (!at) {
            runtimeError(vm, "Runtime Error: String index out of range: the string was shortened after the character was addressed.");
            return true;
        }
        long long next = (long long)(unsigned char)*at + delta;
        if (next < 0 || next > PASCAL_CHAR_MAX) {
            runtimeWarning(vm, "Warning: Range check error %s CHAR to %lld.", verb, next);
        }
        *at = (char)(next & 0xFF);
        return true;
    }
    if (PTR_BASE_TYPE_NODE(*arg) != BYTE_ARRAY_PTR_SENTINEL) {
        return false;
    }
    uint8_t* b = (uint8_t*)AS_POINTER(*arg);
    long long next = (long long)*b + delta;
    if (next < 0 || next > 255) {
        runtimeWarning(vm, "Warning: Range check error %s BYTE to %lld.", verb, next);
    }
    *b = (uint8_t)(next & 0xFF);
    return true;
}

// The common Inc/Dec, for CALL_BUILTIN_PROC's shortcut: an Integer, Cardinal,
// Int64 or UInt64 variable and an ordinal amount, done exactly as the builtins
// below do it. Returns false, having changed nothing, for anything else (a
// byte or character address, another type, an error to report), and the
// builtin then runs as usual.
bool vmBuiltinIncDecFast(int arg_count, Value* args, bool is_dec) {
    if (arg_count < 1 || arg_count > 2) return false;
    if (VALUE_TYPE(args[0]) != TYPE_POINTER || AS_POINTER(args[0]) == NULL) return false;
    AST* base = PTR_BASE_TYPE_NODE(args[0]);
    if (base == STRING_CHAR_PTR_SENTINEL || base == BYTE_ARRAY_PTR_SENTINEL) return false;
    PointerObj* po = PSCAL_VALUE_PTR(args[0], PointerObj);
    if (po && po->retained_array && po->retained_array->is_packed) return false;
    return vmIncDecValueFast((Value*)AS_POINTER(args[0]), arg_count == 2 ? &args[1] : NULL, is_dec);
}

// The same on a variable's own storage, the amount NULL for 1.
bool vmIncDecValueFast(Value* target, const Value* amount, bool is_dec) {
    switch (VALUE_TYPE(*target)) {
        case TYPE_INTEGER:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
            break;
        default:
            return false;
    }
    long long delta = 1;
    if (amount) {
        if (!isOrdinalDelta(amount)) return false;
        delta = coerceDeltaToI64(amount);
    }
    SET_INT_VALUE(target, is_dec ? VAL_INT(*target) - delta : VAL_INT(*target) + delta);
    return true;
}

Value vmBuiltinInc(VM* vm, int arg_count, Value* args) {
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "Inc expects 1 or 2 arguments.");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) != TYPE_POINTER || AS_POINTER(args[0]) == NULL) {
        runtimeError(vm, "First argument to Inc must be a variable (pointer).");
        return makeVoid();
    }

    Value* target = (Value*)AS_POINTER(args[0]);

    long long delta = 1;
    if (arg_count == 2) {
        if (!isOrdinalDelta(&args[1])) {
            runtimeError(vm, "Inc amount must be an ordinal (integer/byte/word/char).");
            return makeVoid();
        }
        delta = coerceDeltaToI64(&args[1]);
    }

    if (pascalStepByteElement(vm, &args[0], delta, "incrementing")) {
        return makeVoid();
    }

    switch (VALUE_TYPE(*target)) {
        case TYPE_INT8: {
            long long next = VAL_INT(*target) + delta;
            if (next < INT8_MIN || next > INT8_MAX) {
                runtimeWarning(vm, "Warning: Range check error incrementing INT8 to %lld.", next);
            }
            SET_INT_VALUE(target, (int8_t)next);
            break;
        }

        case TYPE_UINT8: {
            long long next = VAL_INT(*target) + delta;
            if (next < 0 || next > UINT8_MAX) {
                runtimeWarning(vm, "Warning: Range check error incrementing UINT8 to %lld.", next);
            }
            SET_INT_VALUE(target, (uint8_t)next);
            break;
        }

        case TYPE_INT16: {
            long long next = VAL_INT(*target) + delta;
            if (next < INT16_MIN || next > INT16_MAX) {
                runtimeWarning(vm, "Warning: Range check error incrementing INT16 to %lld.", next);
            }
            SET_INT_VALUE(target, (int16_t)next);
            break;
        }

        case TYPE_UINT16: {
            long long next = VAL_INT(*target) + delta;
            if (next < 0 || next > UINT16_MAX) {
                runtimeWarning(vm, "Warning: Range check error incrementing UINT16 to %lld.", next);
            }
            SET_INT_VALUE(target, (uint16_t)next);
            break;
        }

        case TYPE_INTEGER:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
            SET_INT_VALUE(target, VAL_INT(*target) + delta);
            break;

        case TYPE_BYTE: {
            long long next = VAL_INT(*target) + delta;
            if (next < 0 || next > 255) {
                runtimeWarning(vm, "Warning: Range check error incrementing BYTE to %lld.", next);
            }
            SET_INT_VALUE(target, next & 0xFF);
            break;
        }

        case TYPE_WORD: {
            long long next = VAL_INT(*target) + delta;
            if (next < 0 || next > 65535) {
                runtimeWarning(vm, "Warning: Range check error incrementing WORD to %lld.", next);
            }
            SET_INT_VALUE(target, next & 0xFFFF);
            break;
        }

        case TYPE_CHAR: {
            long long next = AS_CHAR(*target) + delta;
            if (next < 0 || next > PASCAL_CHAR_MAX) {
                runtimeWarning(vm, "Warning: Range check error incrementing CHAR to %lld.", next);
            }
            SET_CHAR_VALUE(target, (int)next);
            SET_INT_VALUE(target, AS_CHAR(*target));
            break;
        }

        case TYPE_ENUM:
            // The EnumObj may be shared by reference count with copies of
            // the variable (a by-value parameter): unshare before the
            // in-place write.
            valueEnsureUnique(target);
            AS_ENUM(*target).ordinal += (int)delta;
            break;

        case TYPE_POINTER:
            pascalStepPointer(vm, target, delta, "Inc");
            break;

        case TYPE_BOOLEAN: {
            /* Boolean is an ordinal, False = 0, True = 1 (Free Pascal). */
            long long next = (AS_BOOLEAN(*target) ? 1 : 0) + delta;
            if (next < 0 || next > 1) {
                runtimeWarning(vm, "Warning: Range check error incrementing BOOLEAN to %lld.", next);
            }
            SET_INT_VALUE(target, (next & 0xFF) != 0);
            break;
        }

        default:
            runtimeError(vm, "Cannot Inc a non-ordinal type.");
            break;
    }

    return makeVoid(); // procedure
}

Value vmBuiltinDec(VM* vm, int arg_count, Value* args) {
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "Dec expects 1 or 2 arguments.");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) != TYPE_POINTER || AS_POINTER(args[0]) == NULL) {
        runtimeError(vm, "First argument to Dec must be a variable (pointer).");
        return makeVoid();
    }

    Value* target = (Value*)AS_POINTER(args[0]);

    long long delta = 1;
    if (arg_count == 2) {
        if (!isOrdinalDelta(&args[1])) {
            runtimeError(vm, "Dec amount must be an ordinal (integer/byte/word/char).");
            return makeVoid();
        }
        delta = coerceDeltaToI64(&args[1]);
    }

    if (pascalStepByteElement(vm, &args[0], -delta, "decrementing")) {
        return makeVoid();
    }

    switch (VALUE_TYPE(*target)) {
        case TYPE_INT8: {
            long long next = VAL_INT(*target) - delta;
            if (next < INT8_MIN || next > INT8_MAX) {
                runtimeWarning(vm, "Warning: Range check error decrementing INT8 to %lld.", next);
            }
            SET_INT_VALUE(target, (int8_t)next);
            break;
        }

        case TYPE_UINT8: {
            long long next = VAL_INT(*target) - delta;
            if (next < 0 || next > UINT8_MAX) {
                runtimeWarning(vm, "Warning: Range check error decrementing UINT8 to %lld.", next);
            }
            SET_INT_VALUE(target, (uint8_t)next);
            break;
        }

        case TYPE_INT16: {
            long long next = VAL_INT(*target) - delta;
            if (next < INT16_MIN || next > INT16_MAX) {
                runtimeWarning(vm, "Warning: Range check error decrementing INT16 to %lld.", next);
            }
            SET_INT_VALUE(target, (int16_t)next);
            break;
        }

        case TYPE_UINT16: {
            long long next = VAL_INT(*target) - delta;
            if (next < 0 || next > UINT16_MAX) {
                runtimeWarning(vm, "Warning: Range check error decrementing UINT16 to %lld.", next);
            }
            SET_INT_VALUE(target, (uint16_t)next);
            break;
        }

        case TYPE_INTEGER:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
            SET_INT_VALUE(target, VAL_INT(*target) - delta);
            break;

        case TYPE_BYTE: {
            long long next = VAL_INT(*target) - delta;
            if (next < 0 || next > 255) {
                runtimeWarning(vm, "Warning: Range check error decrementing BYTE to %lld.", next);
            }
            SET_INT_VALUE(target, next & 0xFF);
            break;
        }

        case TYPE_WORD: {
            long long next = VAL_INT(*target) - delta;
            if (next < 0 || next > 65535) {
                runtimeWarning(vm, "Warning: Range check error decrementing WORD to %lld.", next);
            }
            SET_INT_VALUE(target, next & 0xFFFF);
            break;
        }

        case TYPE_CHAR: {
            long long next = AS_CHAR(*target) - delta;
            if (next < 0 || next > PASCAL_CHAR_MAX) {
                runtimeWarning(vm, "Warning: Range check error decrementing CHAR to %lld.", next);
            }
            SET_CHAR_VALUE(target, (int)next);
            SET_INT_VALUE(target, AS_CHAR(*target));
            break;
        }

        case TYPE_ENUM:
            valueEnsureUnique(target); // shared EnumObj: see Inc
            AS_ENUM(*target).ordinal -= (int)delta;
            break;

        case TYPE_POINTER:
            pascalStepPointer(vm, target, -delta, "Dec");
            break;

        case TYPE_BOOLEAN: {
            /* Boolean is an ordinal, False = 0, True = 1 (Free Pascal). */
            long long next = (AS_BOOLEAN(*target) ? 1 : 0) - delta;
            if (next < 0 || next > 1) {
                runtimeWarning(vm, "Warning: Range check error decrementing BOOLEAN to %lld.", next);
            }
            SET_INT_VALUE(target, (next & 0xFF) != 0);
            break;
        }

        default:
            runtimeError(vm, "Cannot Dec a non-ordinal type.");
            break;
    }

    return makeVoid(); // procedure
}

typedef struct {
    bool hasBounds;
    bool hitNilPointer;
    int lower;
    int upper;
} ArrayBoundsResult;

static ArrayBoundsResult resolveFirstDimBounds(Value* arg) {
    ArrayBoundsResult result;
    result.hasBounds = false;
    result.hitNilPointer = false;
    result.lower = 0;
    result.upper = -1;

    Value* current = arg;
    for (int depth = 0; depth < 8 && current; ++depth) {
        if (VALUE_TYPE(*current) == TYPE_ARRAY) {
            int lower = 0;
            int upper = -1;
            // `current` here can be a direct alias into a shared global's
            // live Value cell (e.g. Length(sharedDyn) resolving through a
            // GET_GSLOT_ADDRESS-passed pointer), not a private copy. For a
            // dynamic array, resizeDynamicArrayValue's SetLength publish
            // step frees the old ArrayObj (including its lower_bounds/
            // upper_bounds arrays) under dynamic_array_refcount_mutex.
            // Peeking at ARRAY_IS_DYNAMIC(*current) here first (before any
            // lock) would itself race the publish step -- it dereferences
            // *current's live bits pointer same as the bounds read below.
            // copyDynamicArraySnapshotValue() takes the whole-struct copy,
            // the is_dynamic check, and the retain all under one critical
            // section (matching this exact race's existing fix in
            // vm.c's LOAD_ELEMENT_VALUE), so call it unconditionally and
            // only decide dynamic-vs-static from the now-safe local copy.
            Value snapshot = copyDynamicArraySnapshotValue(current);
            bool dynamic_array = ARRAY_IS_DYNAMIC(snapshot);
            Value* bounds_src = dynamic_array ? &snapshot : current;
            if (ARRAY_DIMENSIONS(*bounds_src) > 0 && ARRAY_LOWER_BOUNDS(*bounds_src) && ARRAY_UPPER_BOUNDS(*bounds_src)) {
                lower = ARRAY_LOWER_BOUNDS(*bounds_src)[0];
                upper = ARRAY_UPPER_BOUNDS(*bounds_src)[0];
            } else {
                lower = ARRAY_LOWER_BOUND(*bounds_src);
                upper = ARRAY_UPPER_BOUND(*bounds_src);
            }
            if (dynamic_array) freeValue(&snapshot);
            result.hasBounds = true;
            result.lower = lower;
            result.upper = upper;
            return result;
        }

        if (VALUE_TYPE(*current) != TYPE_POINTER) {
            break;
        }

        if (!AS_POINTER(*current)) {
            result.hitNilPointer = true;
            return result;
        }

        Value* next = (Value*)AS_POINTER(*current);
        if (next == current) {
            break;
        }
        current = next;
    }

    return result;
}

/* The integer type a Low()/High() type-name argument names: a Pascal name
 * (longint, cardinal, shortint, smallint, int64, qword, longword, ...) or
 * the VarType spelling the compiler passes for a variable's type (INT8,
 * UINT16, INT64, UINT64, ...). TYPE_VOID if it names no integer type. */
static VarType lowHighIntegerTypeFromName(const char* name) {
    VarType t = lookupBuiltinPascalTypeName(name);
    if (isIntlikeType(t)) {
        return t;
    }
    static const VarType kIntTypes[] = {
        TYPE_INT8, TYPE_UINT8, TYPE_INT16, TYPE_UINT16, TYPE_INT32,
        TYPE_UINT32, TYPE_INT64, TYPE_UINT64, TYPE_BYTE, TYPE_WORD
    };
    for (size_t i = 0; i < sizeof(kIntTypes) / sizeof(kIntTypes[0]); ++i) {
        if (strcasecmp(name, varTypeToString(kIntTypes[i])) == 0) {
            return kIntTypes[i];
        }
    }
    if (strcasecmp(name, "longword") == 0 || strcasecmp(name, "dword") == 0) return TYPE_UINT32;
    if (strcasecmp(name, "int32") == 0) return TYPE_INT32;
    return TYPE_VOID;
}

/* Low()/High() of the sized integer types; false for any other type. Only
 * Integer, Byte and Word were handled, so High(QWord), Low(Int64),
 * Low(ShortInt) and the like were "not supported". */
static bool lowHighIntegerBound(VarType t, bool high, Value* out) {
    switch (t) {
        case TYPE_INT8:   *out = makeInt(high ? INT8_MAX : INT8_MIN); return true;
        case TYPE_UINT8:  *out = makeInt(high ? UINT8_MAX : 0); return true;
        case TYPE_INT16:  *out = makeInt(high ? INT16_MAX : INT16_MIN); return true;
        case TYPE_UINT16: *out = makeInt(high ? UINT16_MAX : 0); return true;
        case TYPE_UINT32: *out = high ? makeInt64((long long)UINT32_MAX) : makeInt(0); return true;
        case TYPE_INT64:  *out = makeInt64(high ? LLONG_MAX : LLONG_MIN); return true;
        case TYPE_UINT64: *out = makeUInt64(high ? ULLONG_MAX : 0ULL); return true;
        default:          return false;
    }
}

Value vmBuiltinLow(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Low() expects a single array or type identifier argument.");
        return makeInt(0);
    }

    Value arg = args[0];
    const char* typeName = NULL;
    AST* typeDef = NULL;
    VarType t = TYPE_UNKNOWN;

    ArrayBoundsResult bounds = resolveFirstDimBounds(&arg);
    if (bounds.hasBounds) {
        return makeInt(bounds.lower);
    }
    if (bounds.hitNilPointer) {
        runtimeError(vm, "Low() cannot dereference a nil array reference.");
        return makeInt(0);
    }

    // Extract type name or type information from the argument
    if (isPascalStringType(VALUE_TYPE(arg))) {
        typeName = AS_STRING(arg);
    } else if (VALUE_TYPE(arg) == TYPE_ENUM) {
        typeName = AS_ENUM(arg).enum_name;
        t = TYPE_ENUM;
    } else {
        t = VALUE_TYPE(arg);
    }

    // Map the provided name to a VarType if we haven't yet
    if (t == TYPE_UNKNOWN && typeName) {
        if (strcasecmp(typeName, "integer") == 0)      t = TYPE_INTEGER;
        else if (strcasecmp(typeName, "char") == 0)    t = TYPE_CHAR;
        else if (strcasecmp(typeName, "boolean") == 0) t = TYPE_BOOLEAN;
        else if (strcasecmp(typeName, "byte") == 0)    t = TYPE_BYTE;
        else if (strcasecmp(typeName, "word") == 0)    t = TYPE_WORD;
        else if (lowHighIntegerTypeFromName(typeName) != TYPE_VOID) t = lowHighIntegerTypeFromName(typeName);
        else {
            typeDef = lookupType(typeName);
            if (typeDef) t = typeDef->var_type;
        }
    } else if (t == TYPE_ENUM && typeName) {
        typeDef = lookupType(typeName);
    }

    switch (t) {
        case TYPE_INTEGER: return makeInt(-2147483648);
        case TYPE_CHAR:    return makeChar(0);
        case TYPE_BOOLEAN: return makeBoolean(false);
        case TYPE_BYTE:    return makeInt(0);
        case TYPE_WORD:    return makeInt(0);
        case TYPE_ENUM: {
            if (typeDef && typeDef->var_type == TYPE_ENUM && typeName) {
                return makeEnum(typeName, 0);
            }
            break;
        }
        default: {
            Value bound;
            if (lowHighIntegerBound(t, false, &bound)) {
                return bound;
            }
            break;
        }
    }

    if (typeName)
        runtimeError(vm, "Low() not supported for type '%s'.", typeName);
    else
        runtimeError(vm, "Low() not supported for provided type.");
    return makeInt(0);
}

Value vmBuiltinHigh(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "High() expects a single array or type identifier argument.");
        return makeInt(0);
    }

    Value arg = args[0];
    const char* typeName = NULL;
    AST* typeDef = NULL;
    VarType t = TYPE_UNKNOWN;

    ArrayBoundsResult bounds = resolveFirstDimBounds(&arg);
    if (bounds.hasBounds) {
        return makeInt(bounds.upper);
    }
    if (bounds.hitNilPointer) {
        runtimeError(vm, "High() cannot dereference a nil array reference.");
        return makeInt(0);
    }

    if (isPascalStringType(VALUE_TYPE(arg))) {
        typeName = AS_STRING(arg);
    } else if (VALUE_TYPE(arg) == TYPE_ENUM) {
        typeName = AS_ENUM(arg).enum_name;
        t = TYPE_ENUM;
    } else {
        t = VALUE_TYPE(arg);
    }

    if (t == TYPE_UNKNOWN && typeName) {
        if (strcasecmp(typeName, "integer") == 0)      t = TYPE_INTEGER;
        else if (strcasecmp(typeName, "char") == 0)    t = TYPE_CHAR;
        else if (strcasecmp(typeName, "boolean") == 0) t = TYPE_BOOLEAN;
        else if (strcasecmp(typeName, "byte") == 0)    t = TYPE_BYTE;
        else if (strcasecmp(typeName, "word") == 0)    t = TYPE_WORD;
        else if (lowHighIntegerTypeFromName(typeName) != TYPE_VOID) t = lowHighIntegerTypeFromName(typeName);
        else {
            typeDef = lookupType(typeName);
            if (typeDef) t = typeDef->var_type;
        }
    } else if (t == TYPE_ENUM && typeName) {
        typeDef = lookupType(typeName);
    }

    switch (t) {
        case TYPE_INTEGER: return makeInt(2147483647);
        case TYPE_CHAR:    return makeChar(PASCAL_CHAR_MAX);
        case TYPE_BOOLEAN: return makeBoolean(true);
        case TYPE_BYTE:    return makeInt(255);
        case TYPE_WORD:    return makeInt(65535);
        case TYPE_ENUM: {
            if (typeDef && typeDef->var_type == TYPE_ENUM && typeName) {
                return makeEnum(typeName, typeDef->child_count - 1);
            }
            break;
        }
        default: {
            Value bound;
            if (lowHighIntegerBound(t, true, &bound)) {
                return bound;
            }
            break;
        }
    }

    if (typeName)
        runtimeError(vm, "High() not supported for type '%s'.", typeName);
    else
        runtimeError(vm, "High() not supported for provided type.");
    return makeInt(0);
}

static AST* gNewIntegerBaseNode = NULL;
static pthread_once_t gNewIntegerBaseOnce = PTHREAD_ONCE_INIT;

static void newIntegerBaseInit(void) {
    Token* baseTok = newToken(TOKEN_IDENTIFIER, "integer", 0, 0);
    AST* baseNode = newASTNode(AST_VARIABLE, baseTok);
    setTypeAST(baseNode, TYPE_INT32);
    freeToken(baseTok);
    gNewIntegerBaseNode = baseNode;
}

// new(p): the program's own type a base type's name stands for, as the last
// call with that very name found it after the builtin names did not match.
// Kept until a type or symbol table changes (pscalTypeTablesGeneration); the
// name is matched by its address and its text.
#define VM_NEW_TYPE_CACHE 8
typedef struct {
    const char* key;
    uint64_t generation;
    AST* result;
    char name[32];
} VmNewTypeEntry;
static _Thread_local VmNewTypeEntry t_vmNewType[VM_NEW_TYPE_CACHE];

static VmNewTypeEntry* vmNewUserTypeSlot(const char* name) {
    uintptr_t h = (uintptr_t)name;
    h ^= h >> 4;
    h ^= h >> 9;
    return &t_vmNewType[h & (VM_NEW_TYPE_CACHE - 1)];
}

static AST* vmNewUserTypeKnown(const char* name) {
    if (!name) return NULL;
    VmNewTypeEntry* e = vmNewUserTypeSlot(name);
    if (e->key != name || e->generation != pscalTypeTablesGeneration() || strcmp(e->name, name) != 0) return NULL;
    return e->result;
}

static void vmNewUserTypeRemember(const char* name, AST* result) {
    size_t len = strlen(name);
    VmNewTypeEntry* e = vmNewUserTypeSlot(name);
    if (len >= sizeof(e->name)) return;
    memcpy(e->name, name, len + 1);
    e->key = name;
    e->generation = pscalTypeTablesGeneration();
    e->result = result;
}

/* A pointer variable that last held the address of a byte or a character lost its declared type to that address's
 * marker: it gets a type again, from how it reads those bytes, before something new is allocated for it. */
static void pointerForgetRawBytes(Value *pointer) {
    AST *base = PTR_BASE_TYPE_NODE(*pointer);
    if (!pointsToRawBytes(pointer)) return;
    PointerObj *po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    const char *name = base == BYTE_ARRAY_PTR_SENTINEL ? "byte" : "char";
    switch (po ? (VarType)po->view_type : TYPE_UNKNOWN) {
        case TYPE_WORD: case TYPE_UINT16: name = "word"; break;
        case TYPE_INT16: name = "smallint"; break;
        case TYPE_INT32: name = "longint"; break;
        case TYPE_UINT32: name = "cardinal"; break;
        case TYPE_INT64: name = "int64"; break;
        case TYPE_UINT64: name = "qword"; break;
        case TYPE_FLOAT: name = "single"; break;
        case TYPE_DOUBLE: name = "double"; break;
        default: break;
    }
    PTR_BASE_TYPE_NODE(*pointer) = vmBuiltinPointerBaseNode(name);
    if (po) po->view_type = 0;
}

/* Whether a pointer is into an array or a string that it keeps: what GetMem gives for more than one value. */
static bool pointerInBlock(const Value *pointer) {
    const PointerObj *po = VALUE_TYPE(*pointer) == TYPE_POINTER ? PSCAL_VALUE_PTR(*pointer, PointerObj) : NULL;
    return po && po->address && (po->retained_array || po->retained_string);
}

/* p := nil: what p kept is let go, and with the last pointer into it goes the block. */
static void pointerSetNil(Value *pointer) {
    pointerForgetRawBytes(pointer);
    pscalPointerDropOwners(PSCAL_VALUE_PTR(*pointer, PointerObj));
    AS_POINTER(*pointer) = NULL;
}

/* The type of what a pointer variable points to. False after a runtime error. */
static bool pointerBaseType(VM *vm, Value *pointer, VarType *type, AST **def) {
    pointerForgetRawBytes(pointer);
    AST *baseTypeNode = PTR_BASE_TYPE_NODE(*pointer);
    // Determine base type. Default to INTEGER if metadata is unavailable.
    VarType baseVarType = baseTypeNode ? TYPE_VOID : TYPE_INT32;
    AST* actualBaseTypeDef = baseTypeNode;

    if (actualBaseTypeDef && actualBaseTypeDef->type == AST_VARIABLE && actualBaseTypeDef->token) {
        const char* typeName = actualBaseTypeDef->token->value;
        AST* knownUserType = vmNewUserTypeKnown(typeName);
        if (knownUserType) { actualBaseTypeDef = knownUserType; baseVarType = knownUserType->var_type; }
        else if (strcasecmp(typeName, "integer")==0) { baseVarType=TYPE_INTEGER; actualBaseTypeDef = NULL; }
        else if (strcasecmp(typeName, "real")==0 || strcasecmp(typeName, "double")==0) { baseVarType=TYPE_DOUBLE; actualBaseTypeDef = NULL; }
        else if (strcasecmp(typeName, "float")==0) { baseVarType=TYPE_FLOAT; actualBaseTypeDef = NULL; }
        else if (strcasecmp(typeName, "str")==0 || strcasecmp(typeName, "ansistring")==0) { baseVarType=TYPE_STRING; actualBaseTypeDef = NULL; }
        else if (strcasecmp(typeName, "unicodestring")==0) { baseVarType=TYPE_UNICODE_STRING; actualBaseTypeDef = NULL; }
        else if (strcasecmp(typeName, "string")==0 || strcasecmp(typeName, "shortstring")==0) {
            /* A Pascal string[N], or a ShortString with its 255 characters: the type says so. */
            baseVarType = TYPE_STRING;
            if (!actualBaseTypeDef->right) actualBaseTypeDef = NULL;
        }
        else if (strcasecmp(typeName, "boolean")==0 || strcasecmp(typeName, "bool")==0) { baseVarType=TYPE_BOOLEAN; actualBaseTypeDef = NULL; }
        else if (strcasecmp(typeName, "int")==0) { baseVarType=TYPE_INT32; actualBaseTypeDef = NULL; }
        else {
            baseVarType = lookupBuiltinPascalTypeName(typeName);
            if (baseVarType != TYPE_VOID) {
                actualBaseTypeDef = NULL;
            } else {
                AST* lookedUpType = lookupType(typeName);
                if (!lookedUpType) { runtimeError(vm, "Cannot resolve base type '%s' in new().", typeName); return false; }
                actualBaseTypeDef = lookedUpType;
                baseVarType = actualBaseTypeDef->var_type;
                vmNewUserTypeRemember(typeName, lookedUpType);
            }
        }
    } else if (actualBaseTypeDef) {
         baseVarType = actualBaseTypeDef->var_type;
    }

    if (baseVarType == TYPE_VOID) {
        // Final fallback: allocate as INTEGER
        baseVarType = TYPE_INT32;
        actualBaseTypeDef = NULL;
    }
    *type = baseVarType;
    *def = actualBaseTypeDef;
    return true;
}

Value vmBuiltinNew(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "new() expects a single pointer variable argument.");
        return makeVoid();
    }
    
    // The argument on the stack is a pointer TO the pointer variable's Value struct
    Value* pointerVarValuePtr = (Value*)AS_POINTER(args[0]);
    if (!pointerVarValuePtr) {
        runtimeError(vm, "VM internal error: new() received a null LValue pointer.");
        return makeVoid();
    }
    if (VALUE_TYPE(*pointerVarValuePtr) != TYPE_POINTER) {
        runtimeError(vm, "Argument to new() must be of pointer type. Got %s.", varTypeToString(VALUE_TYPE(*pointerVarValuePtr)));
        return makeVoid();
    }

    VarType baseVarType;
    AST* actualBaseTypeDef;
    if (!pointerBaseType(vm, pointerVarValuePtr, &baseVarType, &actualBaseTypeDef)) return makeVoid();

    Value* allocated_memory = malloc(sizeof(Value));
    if (!allocated_memory) { runtimeError(vm, "Memory allocation failed in new()."); return makeVoid(); }
    
    *(allocated_memory) = makeValueForType(baseVarType, actualBaseTypeDef, NULL);
    // (debug logging removed)

    // Update the pointer variable that was passed by reference. It is
    // already TYPE_POINTER (checked above), so it keeps its PointerObj: a
    // SET_VALUE_TYPE here reset .bits to a nil placeholder, which orphaned
    // that PointerObj -- and with it the base type -- so every new() leaked
    // one and then fell into the "no base type" fallback below.
    pscalPointerEnsureObj(pointerVarValuePtr);
    // It no longer points into an array or string it kept alive.
    pscalPointerDropOwners(PSCAL_VALUE_PTR(*pointerVarValuePtr, PointerObj));
    AS_POINTER(*pointerVarValuePtr) = allocated_memory;

    // Safety: if base type metadata is unknown, treat as integer for subsequent
    // dereferences. One shared node, built once: it was a fresh AST per call.
    if (!PTR_BASE_TYPE_NODE(*pointerVarValuePtr)) {
        pthread_once(&gNewIntegerBaseOnce, newIntegerBaseInit);
        PTR_BASE_TYPE_NODE(*pointerVarValuePtr) = gNewIntegerBaseNode;
    }
    // (debug logging removed)

    return makeVoid();
}

// newobj(typeName: string): pointer
Value vmBuiltinNewObj(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !isPascalStringType(VALUE_TYPE(args[0])) || !AS_STRING(args[0])) {
        runtimeError(vm, "newobj expects 1 string type name.");
        return makeNil();
    }
    const char* typeName = AS_STRING(args[0]);
    AST* typeDef = lookupType(typeName);
    if (!typeDef) {
        runtimeError(vm, "newobj: unknown type '%s'", typeName ? typeName : "");
        return makeNil();
    }
    VarType vt = typeDef->var_type;
    Value* allocated = (Value*)malloc(sizeof(Value));
    if (!allocated) { runtimeError(vm, "newobj: allocation failed"); return makeNil(); }
    *allocated = makeValueForType(vt, typeDef, NULL);
    Value ret = makeVoid();
    SET_VALUE_TYPE(&ret, TYPE_POINTER);
    pscalPointerEnsureObj(&ret);
    AS_POINTER(ret) = allocated;
    PTR_BASE_TYPE_NODE(ret) = typeDef;
    return ret;
}

Value vmBuiltinExit(VM* vm, int arg_count, Value* args) {
    if (arg_count > 1 || (arg_count == 1 && !IS_INTLIKE(args[0]))) {
        runtimeError(vm, "exit expects 0 or 1 integer argument.");
        return makeVoid();
    }
    // Signal the VM to unwind the current call frame on return from the builtin
    vm->exit_requested = true;
    return makeVoid();
}

Value vmBuiltinDispose(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "dispose() expects a single pointer variable argument.");
        return makeVoid();
    }
    
    Value* pointerVarValuePtr = (Value*)AS_POINTER(args[0]);
    if (!pointerVarValuePtr) {
        runtimeError(vm, "VM internal error: dispose() received a null LValue pointer.");
        return makeVoid();
    }
    if (VALUE_TYPE(*pointerVarValuePtr) != TYPE_POINTER) {
        runtimeError(vm, "Argument to dispose() must be a pointer.");
        return makeVoid();
    }

    Value* valueToDispose = AS_POINTER(*pointerVarValuePtr);
    if (valueToDispose == NULL) {
        // Disposing a nil pointer is a safe no-op.
        return makeVoid();
    }
    if (vmValueIsDisposed(valueToDispose)) {
        runtimeError(vm, "dispose(): the pointer's target was already disposed.");
        return makeVoid();
    }
    
    if (pointerInBlock(pointerVarValuePtr)) {
        pointerSetNil(pointerVarValuePtr);
        return makeVoid();
    }

    // Get the address value BEFORE freeing the memory
    uintptr_t disposedAddrValue = (uintptr_t)valueToDispose;
    
    // Free what the cell holds; the cell itself becomes a quarantined
    // tombstone so copies of the pointer that vmNullifyAliases cannot reach
    // (record fields, array elements) fail cleanly instead of using freed
    // memory.
    vmDisposeValueCell(valueToDispose);
    
    // Set the original pointer variable to nil
    AS_POINTER(*pointerVarValuePtr) = NULL;
    
    // Call the new helper to find and nullify any dangling aliases
    vmNullifyAliases(vm, disposedAddrValue);
    
    return makeVoid();
}

Value vmBuiltinAssign(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) {
        runtimeError(vm, "Assign requires 2 arguments.");
        return makeVoid();
    }

    // --- FIX: Arguments are in reverse order from the stack ---
    // For assign(f, filename), filename is at args[1] and a pointer to f is at args[0].
    Value fileVarPtr  = args[0];
    bool named = vmArgIsText(&args[1]);
    Value fileNameVal = args[1];

    if (VALUE_TYPE(fileVarPtr) != TYPE_POINTER || !AS_POINTER(fileVarPtr)) {
        runtimeError(vm, "Assign: First argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(fileVarPtr);

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) {
        runtimeError(vm, "First arg to Assign must be a file variable.");
        return makeVoid();
    }
    if (!named) {
        runtimeError(vm, "Second arg to Assign must be a string. Got type %s.", varTypeToString(VALUE_TYPE(fileNameVal)));
        return makeVoid();
    }

    if (FILE_FILENAME(*fileVarLValue)) {
        free(FILE_FILENAME(*fileVarLValue));
    }

    // Use strdup to create a persistent copy of the filename
    FILE_FILENAME(*fileVarLValue) = AS_STRING(fileNameVal) ? strdup(AS_STRING(fileNameVal)) : NULL;
    if (AS_STRING(fileNameVal) && !FILE_FILENAME(*fileVarLValue)) {
        runtimeError(vm, "Memory allocation failed for filename in assign.");
    }

    return makeVoid();
}

Value vmBuiltinReset(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "Reset requires 1 or 2 arguments.");
        return makeVoid();
    }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "Reset: Argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(args[0]); // Dereference the pointer

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) { runtimeError(vm, "Argument to Reset must be a file variable."); return makeVoid(); }
    if (arg_count == 1 && pascalReopenStdText(vm, fileVarLValue, true)) return makeVoid();
    /* Free Pascal's 102, "File not assigned". */
    if (FILE_FILENAME(*fileVarLValue) == NULL && frontendIsPascal()) { last_io_error = 102; return makeVoid(); }
    if (FILE_FILENAME(*fileVarLValue) == NULL) { runtimeError(vm, "File variable not assigned a name before Reset."); return makeVoid(); }
    vmMaybeCloseFileValue(vm, fileVarLValue);
    if (arg_count == 1 && vmOpenStandardTextFile(fileVarLValue, true)) return makeVoid();

    bool has_record_size_arg = (arg_count == 2);
    int new_record_size = FILE_RECORD_SIZE(*fileVarLValue);
    if (has_record_size_arg) {
        if (!IS_INTLIKE(args[1])) {
            runtimeError(vm, "Reset: Record size must be an integer value.");
            return makeVoid();
        }
        long long size_val = AS_INTEGER(args[1]);
        if (size_val <= 0 || size_val > INT_MAX) {
            runtimeError(vm, "Reset: Record size must be between 1 and %d.", INT_MAX);
            return makeVoid();
        }
        new_record_size = (int)size_val;
        FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue) = true;
    } else if (new_record_size <= 0 || FILE_ELEMENT_TYPE(*fileVarLValue) == TYPE_UNKNOWN) {
        /* An untyped file opened with no record size has 128-byte records
         * again, whatever an earlier Reset(F, n) set. */
        new_record_size = PSCAL_DEFAULT_FILE_RECORD_SIZE;
        FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue) = false;
    }
    FILE_RECORD_SIZE(*fileVarLValue) = new_record_size;

    bool use_binary_mode = has_record_size_arg || FILE_RECORD_SIZE_EXPLICIT(*fileVarLValue) ||
                           FILE_ELEMENT_TYPE(*fileVarLValue) != TYPE_VOID;
    /* A typed or untyped file is open for reading and writing, as Free
     * Pascal's default FileMode (2) opens it; read-only when the file may
     * not be written. */
    vmOpenFileValue(vm, fileVarLValue, use_binary_mode ? "r+b" : "r", use_binary_mode ? "rb" : NULL);
    return makeVoid();
}

Value vmBuiltinAppend(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count != 1) { runtimeError(vm, "Append requires 1 argument."); return makeVoid(); }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "Append: Argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(args[0]);

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) { runtimeError(vm, "Argument to Append must be a file variable."); return makeVoid(); }
    if (arg_count == 1 && pascalReopenStdText(vm, fileVarLValue, false)) return makeVoid();
    /* Free Pascal's 102, "File not assigned". */
    if (FILE_FILENAME(*fileVarLValue) == NULL && frontendIsPascal()) { last_io_error = 102; return makeVoid(); }
    if (FILE_FILENAME(*fileVarLValue) == NULL) { runtimeError(vm, "File variable not assigned a name before Append."); return makeVoid(); }
    vmMaybeCloseFileValue(vm, fileVarLValue);
    if (arg_count == 1 && vmOpenStandardTextFile(fileVarLValue, false)) return makeVoid();

    vmOpenFileValue(vm, fileVarLValue, "a", NULL);
    return makeVoid();
}

Value vmBuiltinClose(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count != 1) { runtimeError(vm, "Close requires 1 argument."); return makeVoid(); }
    
    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "Close: Argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(args[0]); // Dereference the pointer

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) { runtimeError(vm, "Argument to Close must be a file variable."); return makeVoid(); }
    if (frontendIsPascal() && !AS_FILE(*fileVarLValue)) {
        /* Closing a file that is not open is I/O error 103, "File not
         * open", as in Free Pascal (an exception under {$I+} with SysUtils). */
        last_io_error = 103;
        return makeVoid();
    }
    /* Close(Output) / Close(Input): writing (reading) without a file is
     * then error 103 until Rewrite (Reset) opens it again, as in Free
     * Pascal. The process's own stream stays open. */
    if (pascalIsStdTextVar(vm, fileVarLValue, "output")) vm->pas_output_closed = true;
    else if (pascalIsStdTextVar(vm, fileVarLValue, "input")) vm->pas_input_closed = true;
    vmMaybeCloseFileValue(vm, fileVarLValue);
    // Standard Pascal does not de-assign the filename on Close.
    return makeVoid();
}

Value vmBuiltinRename(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count != 2) { runtimeError(vm, "Rename requires 2 arguments."); return makeVoid(); }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "Rename: First argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(args[0]);

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) { runtimeError(vm, "First argument to Rename must be a file variable."); return makeVoid(); }
    if (FILE_FILENAME(*fileVarLValue) == NULL) { runtimeError(vm, "File variable not assigned a name before Rename."); return makeVoid(); }
    if (!vmArgIsText(&args[1])) { runtimeError(vm, "Second argument to Rename must be a string."); return makeVoid(); }
    vmMaybeCloseFileValue(vm, fileVarLValue);

    int res = rename(FILE_FILENAME(*fileVarLValue), AS_STRING(args[1]));
    if (res != 0) {
        last_io_error = pascalIoFromErrno(errno);
    } else {
        last_io_error = 0;
        free(FILE_FILENAME(*fileVarLValue));
        FILE_FILENAME(*fileVarLValue) = AS_STRING(args[1]) ? strdup(AS_STRING(args[1])) : NULL;
        if (AS_STRING(args[1]) && !FILE_FILENAME(*fileVarLValue)) {
            runtimeError(vm, "Memory allocation failed for filename in Rename.");
        }
    }
    return makeVoid();
}

/* C's remove(path) and rename(from, to): 0, or -1 and then ioresult() says why. */
static Value removeOrRename(VM* vm, const char* name, int wanted, int arg_count, Value* args) {
    char one[2][5];
    const char* path[2] = {NULL, NULL};
    bool good = arg_count == wanted;
    for (int i = 0; good && i < wanted; i++) {
        path[i] = valueText(&args[i], one[i]);
        good = path[i] != NULL;
    }
    if (!good) {
        runtimeError(vm, wanted == 1 ? "%s expects a path." : "%s expects two paths.", name);
        return makeVoid();
    }
    int result = wanted == 1 ? remove(path[0]) : rename(path[0], path[1]);
    last_io_error = result ? pascalIoFromErrno(errno) : 0;
    return makeInt(result ? -1 : 0);
}

Value vmBuiltinRemovePath(VM* vm, int arg_count, Value* args) {
    return removeOrRename(vm, "remove", 1, arg_count, args);
}

Value vmBuiltinRenamePath(VM* vm, int arg_count, Value* args) {
    return removeOrRename(vm, "rename", 2, arg_count, args);
}

Value vmBuiltinErase(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count != 1) { runtimeError(vm, "Erase requires 1 argument."); return makeVoid(); }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "Erase: Argument must be a VAR file parameter.");
        return makeVoid();
    }
    Value* fileVarLValue = (Value*)AS_POINTER(args[0]);

    if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) { runtimeError(vm, "Argument to Erase must be a file variable."); return makeVoid(); }
    if (FILE_FILENAME(*fileVarLValue) == NULL) { runtimeError(vm, "File variable not assigned a name before Erase."); return makeVoid(); }
    vmMaybeCloseFileValue(vm, fileVarLValue);

    int res = remove(FILE_FILENAME(*fileVarLValue));
    if (res != 0) {
        last_io_error = pascalIoFromErrno(errno);
    } else {
        last_io_error = 0;
    }
    return makeVoid();
}

/* Seek(F, N) and FilePos(F): a typed or untyped file's position in
 * elements (records of FILE_RECORD_SIZE bytes), counting from 0. */
static Value* seekFileArg(VM* vm, int arg_count, Value* args, int want, const char* name) {
    if (arg_count != want) {
        runtimeError(vm, "%s expects %d argument(s).", name, want);
        return NULL;
    }
    Value* f = NULL;
    if (VALUE_TYPE(args[0]) == TYPE_POINTER && AS_POINTER(args[0])) f = (Value*)AS_POINTER(args[0]);
    else if (VALUE_TYPE(args[0]) == TYPE_FILE) f = &args[0];
    if (!f || VALUE_TYPE(*f) != TYPE_FILE) {
        runtimeError(vm, "%s expects a file variable.", name);
        return NULL;
    }
    if (!AS_FILE(*f)) {
        last_io_error = 103; /* File not open */
        runtimeError(vm, "%s: file not open.", name);
        return NULL;
    }
    return f;
}

static long long seekRecordBytes(Value* f) {
    long long n = typedFileElementBytes(f);
    if (n <= 0) n = FILE_RECORD_SIZE(*f);
    if (n <= 0) n = 1;
    return n;
}

Value vmBuiltinSeek(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    Value* f = seekFileArg(vm, arg_count, args, 2, "Seek");
    if (!f) return makeVoid();
    if (!IS_INTLIKE(args[1]) || AS_INTEGER(args[1]) < 0) {
        runtimeError(vm, "Seek expects a position of 0 or more.");
        return makeVoid();
    }
    long long pos = AS_INTEGER(args[1]) * seekRecordBytes(f);
    fflush(AS_FILE(*f));
    last_io_error = (fseeko(AS_FILE(*f), (off_t)pos, SEEK_SET) == 0) ? 0 : (errno ? errno : 1);
    return makeVoid();
}

Value vmBuiltinFilePos(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeInt64(0);
    Value* f = seekFileArg(vm, arg_count, args, 1, "FilePos");
    if (!f) return makeInt64(0);
    off_t at = ftello(AS_FILE(*f));
    if (at < 0) {
        last_io_error = pascalIoFromErrno(errno);
        return makeInt64(0);
    }
    last_io_error = 0;
    return makeInt64((long long)at / seekRecordBytes(f));
}

Value vmBuiltinFilesize(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeInt64(0);
    if (arg_count != 1) {
        runtimeError(vm, "FileSize requires exactly 1 argument.");
        last_io_error = 1;
        return makeInt(0);
    }

    Value *fileValue = NULL;
    if (VALUE_TYPE(args[0]) == TYPE_POINTER && AS_POINTER(args[0])) {
        fileValue = (Value*)AS_POINTER(args[0]);
    } else if (VALUE_TYPE(args[0]) == TYPE_FILE) {
        fileValue = (Value*)&args[0];
    }

    if (!fileValue || VALUE_TYPE(*fileValue) != TYPE_FILE) {
        runtimeError(vm, "FileSize argument must be a file variable.");
        last_io_error = 1;
        return makeInt(0);
    }

    long long sizeBytes = -1;

    if (AS_FILE(*fileValue)) {
        /* Writes still in the stdio buffer count (FileSize was 0 after a
         * BlockWrite until the file was closed). A seek to where the file
         * is flushes them, and is safe on a file open only for reading. */
        {
            off_t here = ftello(AS_FILE(*fileValue));
            if (here >= (off_t)0) fseeko(AS_FILE(*fileValue), here, SEEK_SET);
        }
        int fd = fileno(AS_FILE(*fileValue));
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0) {
                sizeBytes = (long long)st.st_size;
            }
        }

        if (sizeBytes < 0) {
            errno = 0;
#ifdef _WIN32
            long current = ftell(AS_FILE(*fileValue));
            if (current >= 0L) {
                if (fseek(AS_FILE(*fileValue), 0L, SEEK_END) == 0) {
                    long end = ftell(AS_FILE(*fileValue));
                    if (end >= 0L) {
                        sizeBytes = (long long)end;
                    }
                }
                fseek(AS_FILE(*fileValue), current, SEEK_SET);
            }
#else
            off_t current = ftello(AS_FILE(*fileValue));
            if (current >= (off_t)0) {
                if (fseeko(AS_FILE(*fileValue), 0, SEEK_END) == 0) {
                    off_t end = ftello(AS_FILE(*fileValue));
                    if (end >= (off_t)0) {
                        sizeBytes = (long long)end;
                    }
                }
                fseeko(AS_FILE(*fileValue), current, SEEK_SET);
            }
#endif
        }
    } else if (FILE_FILENAME(*fileValue)) {
        struct stat st;
        if (stat(FILE_FILENAME(*fileValue), &st) == 0) {
            sizeBytes = (long long)st.st_size;
        }
    }

    if (sizeBytes < 0) {
        last_io_error = pascalIoFromErrno(errno);
        return makeInt(0);
    }

    last_io_error = 0;

    long long result = sizeBytes;
    typedFileElementBytes(fileValue);
    int recordSize = FILE_RECORD_SIZE(*fileValue);
    if (recordSize > 0 && (FILE_RECORD_SIZE_EXPLICIT(*fileValue) || FILE_ELEMENT_TYPE(*fileValue) != TYPE_VOID)) {
        result = sizeBytes / recordSize;
    }

    if (result < 0) {
        result = 0;
    }
    if (result > INT_MAX) {
        result = INT_MAX;
    }

    return makeInt(result);
}

/* Pascal's Input: Read, Readln, Eof and Eoln with no file use it, so
 * `assign(input, f); reset(input)` makes them read f, as in Free Pascal.
 * Returns stdin for the other front ends or when there is no Input, and
 * NULL when Input is closed. */
static FILE* pascalDefaultInputStream(VM* vm) {
    if (!frontendIsPascal() || !vm || !vm->vmGlobalSymbols) return stdin;
    Symbol* inputSym = hashTableLookup(vm->vmGlobalSymbols, "input");
    if (!inputSym || !inputSym->value || VALUE_TYPE(*inputSym->value) != TYPE_FILE) return stdin;
    return AS_FILE(*inputSym->value);
}

Value vmBuiltinEof(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeBoolean(true);
    FILE* stream = NULL;

    if (arg_count == 0) {
        /* What Read and Readln read from. Only Pascal has a variable Input: it
         * alone was looked up here, so `while (!eof())` in CLike and Rea ended
         * before the first line. */
        stream = pascalDefaultInputStream(vm);
        if (!stream) {
            // After Close(Input): the end, and I/O error 103, as in Free Pascal.
            if (vm->pas_input_closed && frontendIsPascal()) last_io_error = 103;
            return makeBoolean(true);
        }
    } else if (arg_count == 1) {
        if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
            runtimeError(vm, "Eof: Argument must be a VAR file parameter.");
            return makeBoolean(true);
        }
        Value* fileVarLValue = (Value*)AS_POINTER(args[0]); // Dereference the pointer
        if (VALUE_TYPE(*fileVarLValue) != TYPE_FILE) {
            runtimeError(vm, "Argument to Eof must be a file variable.");
            return makeBoolean(true);
        }
        if (!AS_FILE(*fileVarLValue)) {
            /* A file that is not open: True, and I/O error 103 in Pascal, as
             * in Free Pascal. */
            if (frontendIsPascal()) last_io_error = 103;
            return makeBoolean(true);
        }
        stream = AS_FILE(*fileVarLValue);
    } else {
        runtimeError(vm, "Eof expects 0 or 1 arguments.");
        return makeBoolean(true);
    }

    stream = vmInputStream(stream);
#if defined(PSCAL_TARGET_IOS)
    if (stream == gVmVprocStdin.fp) {
        /* As Read and Readln: the end-of-file key is a key only in line mode, and the
         * terminal can be out of it, after a Readln among others. */
        vmPrepareCanonicalInput();
    }
#else
    if (stream == stdin && !vmInputHasBuffered(stream) && pscalRuntimeStdinIsInteractive()) {
        vmPrepareCanonicalInput();   // the end-of-file key, as above
    }
#endif
    /* Eof holds the run's lock, and this read can wait as long as its input likes. */
    const int locks = vmRunLockRelease(vm);
    int c = vmInputGetc(vm, stream);
    vmRunLockRetake(vm, locks);
    if (c == EOF) {
        return makeBoolean(true);
    }
    ungetc(c, stream); // Push character back
    return makeBoolean(false);
}

/* The text file Eoln/SeekEof/SeekEoln look at: their one VAR file argument,
 * or Input (standard input) without one. NULL after a runtime error. */
static FILE* pascalTextQueryStream(VM* vm, int arg_count, Value* args, const char* name, bool* closed) {
    *closed = false;
    FILE* stream = NULL;
    if (arg_count == 0) {
        stream = pascalDefaultInputStream(vm);
        if (!stream) { *closed = true; if (frontendIsPascal()) last_io_error = 103; return NULL; }
    } else if (arg_count == 1 && VALUE_TYPE(args[0]) == TYPE_POINTER && AS_POINTER(args[0]) &&
               VALUE_TYPE(*(Value*)AS_POINTER(args[0])) == TYPE_FILE) {
        stream = AS_FILE(*(Value*)AS_POINTER(args[0]));
        /* Not open: I/O error 103 in Pascal, as in Free Pascal. */
        if (!stream) { *closed = true; if (frontendIsPascal()) last_io_error = 103; return NULL; }
    } else {
        runtimeError(vm, "%s expects no argument or one file variable.", name);
        return NULL;
    }
    stream = vmInputStream(stream);
    if (stream == stdin) vmPrepareCanonicalInput();
    return stream;
}

/* Eoln([f]): the next character ends the line (or the file has ended). */
Value vmBuiltinPascalEoln(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeBoolean(true);
    bool closed = false;
    FILE* stream = pascalTextQueryStream(vm, arg_count, args, "Eoln", &closed);
    if (!stream) return makeBoolean(true);
    int c = vmInputGetc(vm, stream);
    if (c == EOF) return makeBoolean(true);
    ungetc(c, stream);
    return makeBoolean(c == '\n' || c == '\r');
}

/* SeekEof([f]) and SeekEoln([f]): skip blanks and tabs (SeekEof also line
 * ends) first, then answer as Eof and Eoln. */
static Value pascalSeekQuery(VM* vm, int arg_count, Value* args, bool to_eof) {
    bool closed = false;
    FILE* stream = pascalTextQueryStream(vm, arg_count, args, to_eof ? "SeekEof" : "SeekEoln", &closed);
    if (!stream) return makeBoolean(true);
    for (;;) {
        int c = vmInputGetc(vm, stream);
        if (c == EOF) return makeBoolean(true);
        if (c == ' ' || c == '\t' || (to_eof && (c == '\n' || c == '\r'))) continue;
        ungetc(c, stream);
        return makeBoolean(to_eof ? false : (c == '\n' || c == '\r'));
    }
}

Value vmBuiltinPascalSeekEof(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeBoolean(true);
    return pascalSeekQuery(vm, arg_count, args, true);
}

Value vmBuiltinPascalSeekEoln(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeBoolean(true);
    return pascalSeekQuery(vm, arg_count, args, false);
}

/* The most bytes BlockRead/BlockWrite may move through a raw buffer pointer
 * (`s[1]`, `buf[0]`): the rest of the string or packed byte array it points
 * into, rounded down to whole records. The pointer used to carry no bound,
 * so BlockRead(f, s[1], 4096) on an 8-character string overran the heap and
 * BlockWrite read past it into the file. A string's extent is its current
 * length, as in Turbo Pascal (SetLength first to make room); an array
 * element pointer records its extent when the VM creates it. */
/* BlockRead/BlockWrite's buffer as untyped memory, as Free Pascal treats it:
 * the cells of an array whose elements are not bytes (the array itself, or
 * an element's address `buf[0]` with the elements left after it, see
 * PointerObj.extent), or one variable of a scalar, record or other type
 * with fixed bytes. Each cell takes Free Pascal's bytes for its type
 * (pscalOverlayEncode, records padded as SizeOf has them). False for a
 * buffer the byte paths take, or a type with no fixed bytes. */
static bool blockIoTypedCells(const Value* ptrArg, Value* target, Value** cells, size_t* count,
                              AST** cellType, long long* cellBytes) {
    if (!target) return false;
    Value* first;
    AST* type_def;
    size_t n;
    if (VALUE_TYPE(*target) == TYPE_ARRAY && PSCAL_VALUE_PTR(*target, ArrayObj) &&
        PSCAL_VALUE_PTR(*target, ArrayObj)->is_bitpacked && !ARRAY_IS_PACKED(*target)) {
        /* A bitpacked array's elements share bytes: the array is one cell. */
        first = target;
        type_def = NULL;
        n = 1;
    } else if (VALUE_TYPE(*target) == TYPE_ARRAY) {
        const ArrayObj* a = PSCAL_VALUE_PTR(*target, ArrayObj);
        if (!a || ARRAY_IS_PACKED(*target) || !AS_ARRAY(*target)) return false;
        int total = calculateArrayTotalSize(target);
        if (total <= 0) return false;
        first = AS_ARRAY(*target);
        if (valueIsByteCompatible(&first[0])) return false; // the byte array path
        type_def = a->element_type_def;
        n = (size_t)total;
    } else if (VALUE_TYPE(*target) == TYPE_FILE || VALUE_TYPE(*target) == TYPE_POINTER) {
        return false;
    } else {
        const PointerObj* po = PSCAL_VALUE_PTR(*ptrArg, PointerObj);
        first = target;
        type_def = po ? po->base_type_node : NULL;
        if (isPointerSentinel(type_def)) type_def = NULL;
        long long extent = po ? pscalPointerExtent(po) : -1;
        n = extent < 0 ? 1 : (size_t)extent;
    }
    long long size = 0, align = 1;
    if (!pscalOverlayEncodable(first, type_def, 0) ||
        !pascalValueLayout(first, type_def, 0, &size, &align) || size <= 0) {
        return false;
    }
    *cells = first;
    *count = n;
    *cellType = type_def;
    *cellBytes = size;
    return true;
}

/* A cell overlayEncodeAt and overlayDecodeAt treat as a plain integer
 * (their last case), and a size those two read and write whole: the usual
 * buffer of a binary file, moved without the per-cell type dispatch. */
static inline bool blockIoPlainIntCell(const Value* v) {
    VarType t = VALUE_TYPE(*v);
    return t != TYPE_THREAD && t != TYPE_CURRENCY && t != TYPE_ENUM && isIntlikeType(t);
}

static inline bool blockIoPlainIntSize(long long cellBytes) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return cellBytes == 1 || cellBytes == 2 || cellBytes == 4 || cellBytes == 8;
#else
    (void)cellBytes;
    return false;
#endif
}

/* One plain integer cell's bytes, little-endian (overlayPutUInt and
 * overlayGetUInt), with a size the compiler sees as constant. */
static inline __attribute__((always_inline)) void blockIoPutInt(uint8_t* dst, uint64_t bits, long long n) {
    switch (n) {
        case 1: dst[0] = (uint8_t)bits; break;
        case 2: { uint16_t x = (uint16_t)bits; memcpy(dst, &x, 2); break; }
        case 4: { uint32_t x = (uint32_t)bits; memcpy(dst, &x, 4); break; }
        default: memcpy(dst, &bits, 8); break;
    }
}

static inline __attribute__((always_inline)) uint64_t blockIoGetInt(const uint8_t* src, long long n) {
    switch (n) {
        case 1: return src[0];
        case 2: { uint16_t x; memcpy(&x, src, 2); return x; }
        case 4: { uint32_t x; memcpy(&x, src, 4); return x; }
        default: { uint64_t x; memcpy(&x, src, 8); return x; }
    }
}

/* Writes (or reads) the cells blockIoTypedCells found for `records` records
 * of `recordSize` bytes; the records processed, or -1 after a runtime error.
 * A count that ends inside a cell is refused; one past the buffer stops at
 * its end (Free Pascal would run on into other memory). A short read at the
 * end of the file is a smaller count, as for a byte buffer. */
static long long blockIoTypedTransfer(VM* vm, const char* who, FILE* stream, Value* cells, size_t count,
                                      AST* cellType, long long cellBytes, long long records, int recordSize,
                                      bool writing, int* ioError) {
    unsigned long long bytes = (unsigned long long)records * (unsigned long long)recordSize;
    *ioError = 0;
    if (bytes % (unsigned long long)cellBytes != 0) {
        runtimeError(vm, "%s: the count is not a whole number of the buffer's %lld-byte elements.", who, cellBytes);
        return -1;
    }
    unsigned long long want = bytes / (unsigned long long)cellBytes;
    if (want > count) want = count;
    if (want == 0) return 0;
    size_t total = (size_t)(want * (unsigned long long)cellBytes);
    uint8_t* buf = (uint8_t*)calloc(total, 1);
    if (!buf) {
        runtimeError(vm, "%s: memory allocation failed.", who);
        return -1;
    }
    size_t moved;
    if (writing) {
        bool plain = blockIoPlainIntSize(cellBytes);
        for (unsigned long long k = 0; k < want; k++) {
            uint8_t* dst = buf + k * (size_t)cellBytes;
            if (plain && blockIoPlainIntCell(&cells[k])) {
                blockIoPutInt(dst, (uint64_t)AS_INTEGER(cells[k]), cellBytes);
            } else {
                pscalOverlayEncode(&cells[k], cellType, dst, cellBytes);
            }
        }
        moved = fwrite(buf, 1, total, stream);
        if (moved < total) *ioError = errno ? errno : 1;
    } else {
        moved = vmReadFile(vm, buf, 1, total, stream);
        if (moved < total && ferror(stream)) *ioError = errno ? errno : 1;
        size_t whole = moved / (size_t)cellBytes;
        bool plain = blockIoPlainIntSize(cellBytes);
        int shift = (int)(64 - 8 * cellBytes);
        for (size_t k = 0; k < whole; k++) {
            const uint8_t* src = buf + k * (size_t)cellBytes;
            if (plain && blockIoPlainIntCell(&cells[k])) {
                uint64_t bits = blockIoGetInt(src, cellBytes);
                long long val = (long long)bits;
                if (overlaySignedType(VALUE_TYPE(cells[k])) && cellBytes < 8) {
                    val = (long long)((int64_t)(bits << shift) >> shift);
                }
                SET_INT_VALUE(&cells[k], val);
            } else {
                pscalOverlayDecode(&cells[k], cellType, src, cellBytes);
            }
        }
    }
    free(buf);
    return (long long)(moved / (size_t)recordSize);
}

static bool pointsToRawBytes(const Value* v) {
    AST* base = PTR_BASE_TYPE_NODE(*v);
    return base == STRING_CHAR_PTR_SENTINEL || base == SERIALIZED_CHAR_PTR_SENTINEL || base == BYTE_ARRAY_PTR_SENTINEL;
}

/* The buffer of BlockRead or BlockWrite: the pointer to raw bytes (a string's characters, a byte array's elements)
 * in *raw, or the variable in *cell. False, with the error raised, for no buffer and for a pointer that was moved out
 * of its array, unless there is nothing to move. */
static bool blockIoBuffer(VM* vm, const char* who, const Value* arg, long long records, const Value** raw, Value** cell) {
    if (VALUE_TYPE(*arg) != TYPE_POINTER || !AS_POINTER(*arg)) {
        runtimeError(vm, "%s: buffer must be passed by reference.", who);
        return false;
    }
    if (records > 0 && pscalPointerExtent(PSCAL_VALUE_PTR(*arg, PointerObj)) == 0) {
        runtimeError(vm, "%s: the buffer's pointer is outside its array.", who);
        return false;
    }
    if (pointsToRawBytes(arg)) {
        *raw = arg;
        return true;
    }
    *cell = (Value*)AS_POINTER(*arg);
    if (VALUE_TYPE(**cell) == TYPE_POINTER && pointsToRawBytes(*cell)) *raw = *cell;
    return true;
}

static size_t blockIoRawPointerLimit(const Value* pointerValue, const unsigned char* rawPointer,
                                     size_t requestedBytes, int recordSize) {
    if (!pointerValue || !rawPointer) {
        return requestedBytes;
    }
    size_t limit = SIZE_MAX;
    AST* base = PTR_BASE_TYPE_NODE(*pointerValue);
    PointerObj* po = PSCAL_VALUE_PTR(*pointerValue, PointerObj);
    if (base == BYTE_ARRAY_PTR_SENTINEL) {
        long long extent = po ? pscalPointerExtent(po) : -1;
        if (extent >= 0) limit = (size_t)extent;
    } else if (base == STRING_CHAR_PTR_SENTINEL || base == SERIALIZED_CHAR_PTR_SENTINEL) {
        limit = strlen((const char*)rawPointer);
    }
    if (limit != SIZE_MAX && recordSize > 1) {
        limit -= limit % (size_t)recordSize;
    }
    return requestedBytes < limit ? requestedBytes : limit;
}

/* A PSCAL pointer addresses a value, not bytes. GetMem(p, size) gives p's type as many values as `size` bytes have
 * room for: one as New(p) does, or a block of them, an array that the pointers into it keep, so p[i], p + i and the
 * routines for a PChar work. A pointer to an array type gets an array with the elements there is room for, whatever
 * bound the type declares (^array[0..0] of T). Everything starts zeroed, as AllocMem's memory does. */

/* The array that `size` bytes hold for a pointer to the array type `def`; false when that is what New makes. */
static bool getMemArray(AST *def, long long size, Value *out) {
    AST *type = def;
    for (int guard = 0; type && type->type != AST_ARRAY_TYPE && guard < 16; guard++) {
        if (type->type == AST_TYPE_DECL) type = type->left;
        else type = type->token ? lookupType(type->token->value) : NULL;
    }
    if (!type || type->type != AST_ARRAY_TYPE || type->child_count != 1 || !type->children[0] ||
        type->children[0]->type != AST_SUBRANGE) return false;
    Value low = evaluateCompileTimeValue(type->children[0]->left);
    Value high = evaluateCompileTimeValue(type->children[0]->right);
    bool known = (IS_INTLIKE(low) || VALUE_TYPE(low) == TYPE_CHAR) && (IS_INTLIKE(high) || VALUE_TYPE(high) == TYPE_CHAR);
    long long first = known ? AS_INTEGER(low) : 0, last = known ? AS_INTEGER(high) : 0;
    freeValue(&low);
    freeValue(&high);
    if (!known) return false;
    /* One element says how large they are: the whole type may be larger than any memory. */
    AST one = *type, range = *type->children[0], *ranges[1] = { &range };
    range.right = range.left;
    one.children = ranges;
    Value sample = makeValueForType(TYPE_ARRAY, &one, NULL);
    ArrayObj *a = VALUE_TYPE(sample) == TYPE_ARRAY ? PSCAL_VALUE_PTR(sample, ArrayObj) : NULL;
    long long each = a && !a->is_bitpacked ? pascalMoveElementSize(a, 0, 1) : 0;
    long long count = each > 0 ? size / each : 0;
    bool own = count > 0 && count != last - first + 1 && first >= INT_MIN && first + count - 1 <= INT_MAX;
    if (own) {
        int lower = (int)first, upper = (int)(first + count - 1);
        *out = makeArrayND(1, &lower, &upper, a->element_type, a->element_type_def);
    }
    freeValue(&sample);
    return own;
}

/* `count` elements of the type that `pointer` points at: one value as New makes it, or an array it points into. */
static bool getMemBlock(VM *vm, Value *pointer, VarType type, AST *def, long long count, long long size, const char *who) {
    if (count < 2 && type != TYPE_CHAR) {
        Value target = makePointer(pointer, NULL);
        vmBuiltinNew(vm, 1, &target);
        freeValue(&target);
        return true;
    }
    if (count < 1) count = 1;
    if (count > INT_MAX / 2) {
        runtimeError(vm, "%s: %lld bytes are more than there is memory for.", who, size);
        return false;
    }
    int lower = 0, upper = (int)count - 1;
    Value block = makeArrayND(1, &lower, &upper, type, def ? def : PTR_BASE_TYPE_NODE(*pointer));
    ArrayObj *a = PSCAL_VALUE_PTR(block, ArrayObj);
    if (!a || !(a->is_packed ? (void *)a->raw : (void *)a->elements)) {
        freeValue(&block);
        runtimeError(vm, "%s: out of memory.", who);
        return false;
    }
    for (long long i = 0; type == TYPE_CHAR && i < count; i++) SET_INT_VALUE(&a->elements[i], 0);
    pscalPointerRetainArray(a);
    pscalPointerEnsureObj(pointer);
    PointerObj *po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    pscalPointerDropOwners(po);
    po->address = a->is_packed ? (Value *)a->raw : a->elements;
    if (a->is_packed) po->base_type_node = BYTE_ARRAY_PTR_SENTINEL;
    po->retained_array = a;
    freeValue(&block);
    return true;
}

static bool getMemInto(VM *vm, Value *pointer, long long size, const char *who) {
    VarType type;
    AST *def;
    Value block;
    if (!pointerBaseType(vm, pointer, &type, &def)) return false;
    if (type == TYPE_ARRAY && getMemArray(def, size, &block)) {
        Value *cell = (Value *)malloc(sizeof(Value));
        if (!cell) {
            freeValue(&block);
            runtimeError(vm, "%s: out of memory.", who);
            return false;
        }
        *cell = block;
        pscalPointerEnsureObj(pointer);
        pscalPointerDropOwners(PSCAL_VALUE_PTR(*pointer, PointerObj));
        AS_POINTER(*pointer) = cell;
        return true;
    }
    long long each = 0, align = 1;
    if (type != TYPE_ARRAY && PTR_BASE_TYPE_NODE(*pointer)) {
        Value sample = makeValueForType(type, def, NULL);
        if (!pascalValueLayout(&sample, NULL, 0, &each, &align)) each = 0;
        freeValue(&sample);
    }
    return getMemBlock(vm, pointer, type, def, each > 0 ? size / each : 0, size, who);
}

/* GetMem(var p; size), AllocMem, and `p := GetMem(size)`, which the parser turns into the first. With the size alone,
 * a pointer to a fresh cell, for a pointer that has no type. */
Value vmBuiltinPascalGetMem(VM* vm, int arg_count, Value* args) {
    if (arg_count == 2 && VALUE_TYPE(args[0]) == TYPE_POINTER && AS_POINTER(args[0]) && IS_INTLIKE(args[1]) &&
        VALUE_TYPE(*(Value*)AS_POINTER(args[0])) == TYPE_POINTER) {
        getMemInto(vm, (Value*)AS_POINTER(args[0]), AS_INTEGER(args[1]), "GetMem");
        return makeVoid();
    }
    if (arg_count == 1 && IS_INTLIKE(args[0])) {
        Value* cell = malloc(sizeof(Value));
        if (!cell) { runtimeError(vm, "GetMem: out of memory."); return makeNil(); }
        *cell = makeInt(0);
        return makePointer(cell, NULL);
    }
    runtimeError(vm, "GetMem expects (var pointer, size) or (size).");
    return makeVoid();
}

static void freeMemCell(VM *vm, Value *cell) {
    uintptr_t addr = (uintptr_t)cell;
    vmDisposeValueCell(cell);
    vmNullifyAliases(vm, addr);
}

/* FreeMem(p [, size]): Dispose without setting p to nil. A block goes with the last pointer into it. */
Value vmBuiltinPascalFreeMem(VM* vm, int arg_count, Value* args) {
    if ((arg_count != 1 && arg_count != 2) ||
        (VALUE_TYPE(args[0]) != TYPE_POINTER && VALUE_TYPE(args[0]) != TYPE_NIL)) {
        runtimeError(vm, "FreeMem expects a pointer.");
        return makeVoid();
    }
    Value* target = VALUE_TYPE(args[0]) == TYPE_POINTER ? (Value*)AS_POINTER(args[0]) : NULL;
    if (!target || pointerInBlock(&args[0])) return makeVoid();
    if (vmValueIsDisposed(target)) {
        runtimeError(vm, "FreeMem: the pointer's target was already freed.");
        return makeVoid();
    }
    freeMemCell(vm, target);
    return makeVoid();
}

/* What fits of the memory at `old` goes to the new memory at `pointer`, and the old one is freed. */
static void moveMemOver(VM *vm, const Value *old, Value *pointer) {
    Value *cell = (Value *)AS_POINTER(*old);
    bool block = pointerInBlock(old);
    /* Each side as the run of values it is: a block's elements, an array's, or the one value. */
    PascalMoveSide from, to;
    Value *into = (Value *)AS_POINTER(*pointer);
    bool from_block = block && pascalMoveThrough(vm, old, 0, &from, "old block") > 0;
    bool to_block = pointerInBlock(pointer) && pascalMoveThrough(vm, pointer, 0, &to, "new block") > 0;
    ArrayObj *a = from_block ? from.arr : !block && VALUE_TYPE(*cell) == TYPE_ARRAY ? PSCAL_VALUE_PTR(*cell, ArrayObj) : NULL;
    ArrayObj *b = to_block ? to.arr : !to_block && !pointerInBlock(pointer) && VALUE_TYPE(*into) == TYPE_ARRAY
                                          ? PSCAL_VALUE_PTR(*into, ArrayObj) : NULL;
    long long have = from_block ? from.avail : a ? calculateArrayTotalSize(cell) : 1;
    long long room = to_block ? to.avail : b ? calculateArrayTotalSize(into) : 1;
    long long n = have < room ? have : room, skip = from_block ? from.start : 0;
    if (a && b && a->is_packed && b->is_packed) {
        memcpy(b->raw, a->raw + skip, (size_t)n);
    } else if (!(a && a->is_packed) && !(b && b->is_packed)) {
        for (long long i = 0; i < n; i++) {
            vmAssignCell(vm, b ? &b->elements[i] : into, a ? &a->elements[skip + i] : cell);
        }
    } else if (a && a->is_packed && !b) {
        assignByteToValue(into, a->raw[skip]);
    } else if (b && b->is_packed && !a) {
        b->raw[0] = (uint8_t)AS_INTEGER(*cell);
    }
    if (!block) freeMemCell(vm, cell);
}

/* ReallocMem(var p; size): a block of the new size with what fits of the old one; size 0 frees it. The result is p. */
Value vmBuiltinPascalReallocMem(VM* vm, int arg_count, Value* args) {
    Value *pointer = arg_count == 2 && VALUE_TYPE(args[0]) == TYPE_POINTER ? (Value *)AS_POINTER(args[0]) : NULL;
    if (!pointer || VALUE_TYPE(*pointer) != TYPE_POINTER || !IS_INTLIKE(args[1])) {
        runtimeError(vm, "ReallocMem expects (var pointer, size).");
        return makeNil();
    }
    Value *cell = (Value *)AS_POINTER(*pointer);
    bool block = pointerInBlock(pointer);
    if (cell && !block && vmValueIsDisposed(cell)) {
        runtimeError(vm, "ReallocMem: the pointer's target was already freed.");
        return makeNil();
    }
    if (AS_INTEGER(args[1]) <= 0) {
        if (cell && !block) freeMemCell(vm, cell);
        if (cell) pointerSetNil(pointer);
        return makeNil();
    }
    Value old = makeCopyOfValue(pointer);
    if (getMemInto(vm, pointer, AS_INTEGER(args[1]), "ReallocMem") && cell) moveMemOver(vm, &old, pointer);
    freeValue(&old);
    return makeCopyOfValue(pointer);
}

/* SetTextBuf(var f; var buf [; size]): the VM buffers text files itself, so
 * the buffer is not needed; accepted so Free Pascal programs run. */
Value vmBuiltinPascalSetTextBuf(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count < 2 || arg_count > 3) {
        runtimeError(vm, "SetTextBuf expects (file, buffer [, size]).");
    }
    return makeVoid();
}

/* FileRead(handle, var buf, count): SysUtils' read from a file handle into an
 * array of bytes or chars; returns the bytes read, -1 on an error. */
Value vmBuiltinPascalFileRead(VM* vm, int arg_count, Value* args) {
    if (arg_count != 3 || !IS_INTLIKE(args[0]) || !IS_INTLIKE(args[2]) ||
        VALUE_TYPE(args[1]) != TYPE_POINTER || !AS_POINTER(args[1])) {
        runtimeError(vm, "FileRead expects (handle, var buffer, count).");
        return makeInt(-1);
    }
    long long handle = AS_INTEGER(args[0]);
    long long count = AS_INTEGER(args[2]);
    Value* buf = (Value*)AS_POINTER(args[1]);
    if (count <= 0) return makeInt(0);
    if (VALUE_TYPE(*buf) != TYPE_ARRAY || ARRAY_DIMENSIONS(*buf) > 1) {
        runtimeError(vm, "FileRead: the buffer must be an array of bytes or chars.");
        return makeInt(-1);
    }
    int total = calculateArrayTotalSize(buf);
    if (total < 0) total = 0;
    if (count > total) count = total;
    unsigned char* tmp = malloc((size_t)count);
    if (!tmp) { runtimeError(vm, "FileRead: out of memory."); return makeInt(-1); }
    long long got;
    if (handle == 0) {
        /* Standard input goes through its stdio stream, which Read and
         * Readln share. */
        FILE* in = vmInputStream(stdin);
        got = (long long)vmReadFile(vm, tmp, 1, (size_t)count, in);
        if (got == 0 && ferror(in)) got = -1;
    } else {
        ssize_t r = -1;
        while (vmWaitBegin(vm)) {
            r = read((int)handle, tmp, (size_t)count);
            vmWaitEnd(vm);
            if (r >= 0 || errno != EINTR || vmCallInterrupted(vm)) break;
        }
        got = r;
    }
    if (got > 0) {
        vmOwnCellForWrite(vm, buf);
        if (ARRAY_IS_PACKED(*buf) && ARRAY_ELEMENT_TYPE(*buf) == TYPE_BYTE) {
            if (AS_ARRAY_RAW(*buf)) memcpy(AS_ARRAY_RAW(*buf), tmp, (size_t)got);
        } else {
            for (long long i = 0; i < got && AS_ARRAY(*buf); ++i) {
                assignByteToValue(&AS_ARRAY(*buf)[i], tmp[i]);
            }
        }
    }
    free(tmp);
    return makeInt(got);
}

/* MD5 (RFC 1321), for Free Pascal's md5 unit (lib/pascal/md5.pl). */
typedef struct {
    uint32_t a, b, c, d;
    uint64_t length;            /* bytes hashed so far */
    unsigned char block[64];
    size_t used;                /* bytes waiting in block */
} PscalMd5;

static uint32_t md5Rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void md5Block(PscalMd5* m, const unsigned char* p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    static const int R[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    uint32_t w[16];
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
               ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);
    }
    uint32_t a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f; int g;
        if (i < 16)      { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;          g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);       g = (7 * i) & 15; }
        uint32_t t = d;
        d = c;
        c = b;
        b = b + md5Rotl(a + f + K[i] + w[g], R[i]);
        a = t;
    }
    m->a += a; m->b += b; m->c += c; m->d += d;
}

static void md5Init(PscalMd5* m) {
    m->a = 0x67452301; m->b = 0xefcdab89; m->c = 0x98badcfe; m->d = 0x10325476;
    m->length = 0; m->used = 0;
}

static void md5Update(PscalMd5* m, const unsigned char* p, size_t n) {
    m->length += n;
    while (n > 0) {
        size_t take = 64 - m->used;
        if (take > n) take = n;
        memcpy(m->block + m->used, p, take);
        m->used += take; p += take; n -= take;
        if (m->used == 64) { md5Block(m, m->block); m->used = 0; }
    }
}

static void md5Final(PscalMd5* m, unsigned char out[16]) {
    uint64_t bits = m->length * 8;
    unsigned char pad = 0x80;
    md5Update(m, &pad, 1);
    pad = 0;
    while (m->used != 56) md5Update(m, &pad, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; i++) len[i] = (unsigned char)(bits >> (8 * i));
    md5Update(m, len, 8);
    uint32_t v[4] = { m->a, m->b, m->c, m->d };
    for (int i = 0; i < 16; i++) out[i] = (unsigned char)(v[i / 4] >> (8 * (i % 4)));
}

/* __pas_md5_into(source: string; var digest: array[0..15] of Byte;
 * fromFile: Boolean): Boolean. Hashes the string, or the file it names;
 * False when the file cannot be read. */
Value vmBuiltinPascalMd5Into(VM* vm, int arg_count, Value* args) {
    if (arg_count != 3 || VALUE_TYPE(args[1]) != TYPE_POINTER || !AS_POINTER(args[1])) {
        runtimeError(vm, "__pas_md5_into expects (string, var digest, fromFile).");
        return makeBoolean(false);
    }
    Value* digest = (Value*)AS_POINTER(args[1]);
    if (VALUE_TYPE(*digest) != TYPE_ARRAY || calculateArrayTotalSize(digest) < 16) {
        runtimeError(vm, "MD5: the digest must be an array of 16 bytes.");
        return makeBoolean(false);
    }
    bool fromFile = VALUE_TYPE(args[2]) == TYPE_BOOLEAN ? AS_BOOLEAN(args[2]) : (asI64(args[2]) != 0);
    const char* text = "";
    size_t text_len = 0;
    char chbuf[2] = { 0, 0 };
    if (VALUE_TYPE(args[0]) == TYPE_CHAR) {
        chbuf[0] = (char)AS_CHAR(args[0]);
        text = chbuf;
        text_len = 1;
    } else if (vmArgIsText(&args[0]) && AS_STRING(args[0])) {
        text = AS_STRING(args[0]);
        text_len = strlen(text);
    }
    PscalMd5 m;
    md5Init(&m);
    if (fromFile) {
        FILE* fp = vmOpenFile(vm, text, "rb");
        if (!fp) return makeBoolean(false);
        unsigned char buf[65536];
        size_t n;
        while ((n = vmReadFile(vm, buf, 1, sizeof(buf), fp)) > 0) md5Update(&m, buf, n);
        bool bad = ferror(fp) != 0;
        fclose(fp);
        if (bad) return makeBoolean(false);
    } else {
        md5Update(&m, (const unsigned char*)text, text_len);
    }
    unsigned char out[16];
    md5Final(&m, out);
    vmOwnCellForWrite(vm, digest);
    if (ARRAY_IS_PACKED(*digest) && ARRAY_ELEMENT_TYPE(*digest) == TYPE_BYTE) {
        if (AS_ARRAY_RAW(*digest)) memcpy(AS_ARRAY_RAW(*digest), out, 16);
    } else {
        for (int i = 0; i < 16 && AS_ARRAY(*digest); i++) assignByteToValue(&AS_ARRAY(*digest)[i], out[i]);
    }
    return makeBoolean(true);
}

Value vmBuiltinBlockread(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) {
        /* The record count it reports is 0, as Free Pascal's. */
        if (arg_count == 4 && VALUE_TYPE(args[3]) == TYPE_POINTER && AS_POINTER(args[3])) {
            Value* result = (Value*)AS_POINTER(args[3]);
            Value zero = makeInt(0);
            if (IS_INTLIKE(*result)) { SET_INT_VALUE(result, 0); } else { freeValue(result); *result = zero; }
        }
        return makeVoid();
    }
    unsigned char* tempBuffer = NULL;
    Value* resultSlot = NULL;
    Value* fileValue = NULL;
    Value* bufferValue = NULL;
    unsigned char* rawPointer = NULL;
    const Value* rawPointerValue = NULL;
    FILE* stream = NULL;
    bool parameterError = false;
    bool performedIO = false;
    bool bufferIsRawPointer = false;
    size_t bytesProcessed = 0;
    long long recordsProcessed = 0;

    last_io_error = 0;

    if (arg_count < 3 || arg_count > 4) {
        runtimeError(vm, "BlockRead requires 3 or 4 arguments.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "BlockRead: first argument must be a VAR file parameter.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    fileValue = (Value*)AS_POINTER(args[0]);
    if (!fileValue || VALUE_TYPE(*fileValue) != TYPE_FILE) {
        runtimeError(vm, "BlockRead: first argument must reference a file variable.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    if (!AS_FILE(*fileValue)) {
        if (frontendIsPascal()) { last_io_error = 103; return makeVoid(); } /* "File not open" */
        runtimeError(vm, "BlockRead: file is not open.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    stream = AS_FILE(*fileValue);

    if (!IS_INTLIKE(args[2])) {
        runtimeError(vm, "BlockRead: count must be an integer value.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    long long requestedRecords = AS_INTEGER(args[2]);
    if (requestedRecords < 0) {
        requestedRecords = 0;
    }

    if (arg_count == 4) {
        if (VALUE_TYPE(args[3]) != TYPE_POINTER || !AS_POINTER(args[3])) {
            runtimeError(vm, "BlockRead: result argument must be a VAR parameter.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
        resultSlot = (Value*)AS_POINTER(args[3]);
    }

    if (!blockIoBuffer(vm, "BlockRead", &args[1], requestedRecords, &rawPointerValue, &bufferValue)) {
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    if (rawPointerValue) {
        bufferIsRawPointer = true;
        rawPointer = (unsigned char*)AS_POINTER(*rawPointerValue);
    }

    if (!bufferIsRawPointer) {
        Value* cells = NULL;
        size_t cellCount = 0;
        AST* cellType = NULL;
        long long cellBytes = 0;
        if (blockIoTypedCells(&args[1], bufferValue, &cells, &cellCount, &cellType, &cellBytes)) {
            int typedRecordSize = FILE_RECORD_SIZE(*fileValue) > 0 ? FILE_RECORD_SIZE(*fileValue)
                                                                   : PSCAL_DEFAULT_FILE_RECORD_SIZE;
            if (typedRecordSize <= 0) typedRecordSize = 1;
            int ioError = 0;
            errno = 0;
            long long n = blockIoTypedTransfer(vm, "BlockRead", stream, cells, cellCount, cellType, cellBytes,
                                               requestedRecords,
                                               typedRecordSize, false, &ioError);
            if (n < 0) {
                last_io_error = 1;
                parameterError = true;
                goto cleanup;
            }
            performedIO = true;
            recordsProcessed = n;
            if (ioError) last_io_error = ioError;
            goto cleanup;
        }
    }
    if (!bufferIsRawPointer) {
        if (!bufferValue || VALUE_TYPE(*bufferValue) != TYPE_ARRAY) {
            runtimeError(vm, "BlockRead: buffer must be an array of byte-sized elements or a character pointer.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
    }

    int recordSize = FILE_RECORD_SIZE(*fileValue) > 0 ? FILE_RECORD_SIZE(*fileValue) : PSCAL_DEFAULT_FILE_RECORD_SIZE;
    if (recordSize <= 0) {
        recordSize = 1;
    }

    unsigned long long requestedRecordsULL = (unsigned long long)requestedRecords;
    unsigned long long requestedBytesULL = requestedRecordsULL * (unsigned long long)recordSize;
    size_t requestedBytes = (requestedBytesULL > SIZE_MAX) ? SIZE_MAX : (size_t)requestedBytesULL;

    if (bufferIsRawPointer) {
        if (!rawPointer && requestedBytes > 0) {
            runtimeError(vm, "BlockRead: buffer pointer is NULL.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
        requestedBytes = blockIoRawPointerLimit(rawPointerValue, rawPointer, requestedBytes, recordSize);
        errno = 0;
        performedIO = true;
        bytesProcessed = (requestedBytes > 0) ? vmReadFile(vm, rawPointer, 1, requestedBytes, stream) : 0;
        if (bytesProcessed < requestedBytes && ferror(stream)) {
            last_io_error = pascalIoFromErrno(errno);
        }
    } else {
        size_t available = 0;
        if (ARRAY_DIMENSIONS(*bufferValue) > 1) {
            runtimeError(vm, "BlockRead: multidimensional arrays are not supported.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
        int totalElements = calculateArrayTotalSize(bufferValue);
        if (totalElements > 0) {
            available = (size_t)totalElements;
        }
        size_t requestedRecordsSize = (requestedRecordsULL > (unsigned long long)SIZE_MAX) ? SIZE_MAX : (size_t)requestedRecordsULL;
        /* Count records of recordSize bytes each, as many whole records as
         * the byte array holds. */
        size_t bytesToRead = requestedRecordsSize;
        if (recordSize > 1) {
            bytesToRead = (requestedRecordsSize > SIZE_MAX / (size_t)recordSize)
                ? SIZE_MAX : requestedRecordsSize * (size_t)recordSize;
        }
        if (bytesToRead > available) {
            bytesToRead = available;
        }
        if (recordSize > 1) {
            bytesToRead -= bytesToRead % (size_t)recordSize;
        }
        if (bytesToRead > 0) {
            bool elementByteCompatible =
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_BYTE ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_UINT8 ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_INT8 ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_CHAR ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_BOOLEAN;
            if (!elementByteCompatible && AS_ARRAY(*bufferValue) && available > 0) {
                elementByteCompatible = valueIsByteCompatible(&AS_ARRAY(*bufferValue)[0]);
            }
            if (!elementByteCompatible) {
                runtimeError(vm, "BlockRead: buffer array must contain byte-sized elements.");
                last_io_error = 1;
                parameterError = true;
                goto cleanup;
            }
            // The elements are overwritten in place: unshare a static array
            // that copies still share by reference count (dynamic arrays are
            // reference types and stay shared).
            vmOwnCellForWrite(vm, bufferValue);
            if (ARRAY_IS_PACKED(*bufferValue) && ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_BYTE) {
                if (!AS_ARRAY_RAW(*bufferValue) && bytesToRead > 0) {
                    runtimeError(vm, "BlockRead: packed byte buffer is NULL.");
                    last_io_error = 1;
                    parameterError = true;
                    goto cleanup;
                }
                errno = 0;
                performedIO = true;
                bytesProcessed = vmReadFile(vm, AS_ARRAY_RAW(*bufferValue), 1, bytesToRead, stream);
                if (bytesProcessed < bytesToRead && ferror(stream)) {
                    last_io_error = pascalIoFromErrno(errno);
                }
            } else {
                tempBuffer = (unsigned char*)malloc(bytesToRead);
                if (!tempBuffer) {
                    runtimeError(vm, "BlockRead: memory allocation failed.");
                    last_io_error = 1;
                    parameterError = true;
                    goto cleanup;
                }
                errno = 0;
                performedIO = true;
                bytesProcessed = vmReadFile(vm, tempBuffer, 1, bytesToRead, stream);
                if (bytesProcessed < bytesToRead && ferror(stream)) {
                    last_io_error = pascalIoFromErrno(errno);
                }
                for (size_t i = 0; i < bytesProcessed && AS_ARRAY(*bufferValue); ++i) {
                    assignByteToValue(&AS_ARRAY(*bufferValue)[i], tempBuffer[i]);
                }
            }
        } else {
            performedIO = true;
            bytesProcessed = 0;
        }
    }

    if (recordSize > 0) {
        recordsProcessed = (long long)(bytesProcessed / (size_t)recordSize);
    } else {
        recordsProcessed = (long long)bytesProcessed;
    }

cleanup:
    if (tempBuffer) {
        free(tempBuffer);
        tempBuffer = NULL;
    }

    if (!parameterError) {
        if (!last_io_error && stream && ferror(stream)) {
            last_io_error = pascalIoFromErrno(errno);
        } else if (last_io_error != 1) {
            last_io_error = 0;
        }
        if (resultSlot && performedIO) {
            assignCountToResult(resultSlot, recordsProcessed);
        }
    }

    return makeVoid();
}

Value vmBuiltinBlockwrite(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) {
        /* The record count it reports is 0, as Free Pascal's. */
        if (arg_count == 4 && VALUE_TYPE(args[3]) == TYPE_POINTER && AS_POINTER(args[3])) {
            Value* result = (Value*)AS_POINTER(args[3]);
            Value zero = makeInt(0);
            if (IS_INTLIKE(*result)) { SET_INT_VALUE(result, 0); } else { freeValue(result); *result = zero; }
        }
        return makeVoid();
    }
    unsigned char* tempBuffer = NULL;
    Value* fileValue = NULL;
    Value* bufferValue = NULL;
    Value* resultSlot = NULL;
    unsigned char* rawPointer = NULL;
    const Value* rawPointerValue = NULL;
    FILE* stream = NULL;
    bool parameterError = false;
    bool performedIO = false;
    bool bufferIsRawPointer = false;
    size_t bytesProcessed = 0;
    long long recordsProcessed = 0;

    last_io_error = 0;

    if (arg_count < 3 || arg_count > 4) {
        runtimeError(vm, "BlockWrite requires 3 or 4 arguments.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }

    if (VALUE_TYPE(args[0]) != TYPE_POINTER || !AS_POINTER(args[0])) {
        runtimeError(vm, "BlockWrite: first argument must be a VAR file parameter.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    fileValue = (Value*)AS_POINTER(args[0]);
    if (!fileValue || VALUE_TYPE(*fileValue) != TYPE_FILE) {
        runtimeError(vm, "BlockWrite: first argument must reference a file variable.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    if (!AS_FILE(*fileValue)) {
        if (frontendIsPascal()) { last_io_error = 103; return makeVoid(); } /* "File not open" */
        runtimeError(vm, "BlockWrite: file is not open.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    stream = AS_FILE(*fileValue);

    if (!IS_INTLIKE(args[2])) {
        runtimeError(vm, "BlockWrite: count must be an integer value.");
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    long long requestedRecords = AS_INTEGER(args[2]);
    if (requestedRecords < 0) {
        requestedRecords = 0;
    }

    if (arg_count == 4) {
        if (VALUE_TYPE(args[3]) != TYPE_POINTER || !AS_POINTER(args[3])) {
            runtimeError(vm, "BlockWrite: result argument must be a VAR parameter.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
        resultSlot = (Value*)AS_POINTER(args[3]);
    }

    if (!blockIoBuffer(vm, "BlockWrite", &args[1], requestedRecords, &rawPointerValue, &bufferValue)) {
        last_io_error = 1;
        parameterError = true;
        goto cleanup;
    }
    if (rawPointerValue) {
        bufferIsRawPointer = true;
        rawPointer = (unsigned char*)AS_POINTER(*rawPointerValue);
    }

    if (!bufferIsRawPointer) {
        Value* cells = NULL;
        size_t cellCount = 0;
        AST* cellType = NULL;
        long long cellBytes = 0;
        if (blockIoTypedCells(&args[1], bufferValue, &cells, &cellCount, &cellType, &cellBytes)) {
            int typedRecordSize = FILE_RECORD_SIZE(*fileValue) > 0 ? FILE_RECORD_SIZE(*fileValue)
                                                                   : PSCAL_DEFAULT_FILE_RECORD_SIZE;
            if (typedRecordSize <= 0) typedRecordSize = 1;
            int ioError = 0;
            errno = 0;
            long long n = blockIoTypedTransfer(vm, "BlockWrite", stream, cells, cellCount, cellType, cellBytes,
                                               requestedRecords,
                                               typedRecordSize, true, &ioError);
            if (n < 0) {
                last_io_error = 1;
                parameterError = true;
                goto cleanup;
            }
            performedIO = true;
            recordsProcessed = n;
            if (ioError) last_io_error = ioError;
            goto cleanup;
        }
    }
    if (!bufferIsRawPointer) {
        if (!bufferValue || VALUE_TYPE(*bufferValue) != TYPE_ARRAY) {
            runtimeError(vm, "BlockWrite: buffer must be an array of byte-sized elements or a character pointer.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
    }

    int recordSize = FILE_RECORD_SIZE(*fileValue) > 0 ? FILE_RECORD_SIZE(*fileValue) : PSCAL_DEFAULT_FILE_RECORD_SIZE;
    if (recordSize <= 0) {
        recordSize = 1;
    }

    unsigned long long requestedRecordsULL = (unsigned long long)requestedRecords;
    unsigned long long requestedBytesULL = requestedRecordsULL * (unsigned long long)recordSize;
    size_t requestedBytes = (requestedBytesULL > SIZE_MAX) ? SIZE_MAX : (size_t)requestedBytesULL;

    if (bufferIsRawPointer) {
        if (!rawPointer && requestedBytes > 0) {
            runtimeError(vm, "BlockWrite: buffer pointer is NULL.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
        requestedBytes = blockIoRawPointerLimit(rawPointerValue, rawPointer, requestedBytes, recordSize);
        errno = 0;
        performedIO = true;
        bytesProcessed = (requestedBytes > 0) ? fwrite(rawPointer, 1, requestedBytes, stream) : 0;
        if (bytesProcessed < requestedBytes && ferror(stream)) {
            last_io_error = pascalIoFromErrno(errno);
        }
    } else {
        size_t available = 0;
        if (ARRAY_DIMENSIONS(*bufferValue) > 1) {
            runtimeError(vm, "BlockWrite: multidimensional arrays are not supported.");
            last_io_error = 1;
            parameterError = true;
            goto cleanup;
        }
        int totalElements = calculateArrayTotalSize(bufferValue);
        if (totalElements > 0) {
            available = (size_t)totalElements;
        }
        size_t requestedRecordsSize = (requestedRecordsULL > (unsigned long long)SIZE_MAX) ? SIZE_MAX : (size_t)requestedRecordsULL;
        /* Count records of recordSize bytes each, as many whole records as
         * the byte array holds. */
        size_t bytesToWrite = requestedRecordsSize;
        if (recordSize > 1) {
            bytesToWrite = (requestedRecordsSize > SIZE_MAX / (size_t)recordSize)
                ? SIZE_MAX : requestedRecordsSize * (size_t)recordSize;
        }
        if (bytesToWrite > available) {
            bytesToWrite = available;
        }
        if (recordSize > 1) {
            bytesToWrite -= bytesToWrite % (size_t)recordSize;
        }
        if (bytesToWrite > 0) {
            bool elementByteCompatible =
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_BYTE ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_UINT8 ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_INT8 ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_CHAR ||
                ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_BOOLEAN;
            if (!elementByteCompatible && AS_ARRAY(*bufferValue) && available > 0) {
                elementByteCompatible = valueIsByteCompatible(&AS_ARRAY(*bufferValue)[0]);
            }
            if (!elementByteCompatible) {
                runtimeError(vm, "BlockWrite: buffer array must contain byte-sized elements.");
                last_io_error = 1;
                parameterError = true;
                goto cleanup;
            }
            if (ARRAY_IS_PACKED(*bufferValue) && ARRAY_ELEMENT_TYPE(*bufferValue) == TYPE_BYTE) {
                if (!AS_ARRAY_RAW(*bufferValue) && bytesToWrite > 0) {
                    runtimeError(vm, "BlockWrite: packed byte buffer is NULL.");
                    last_io_error = 1;
                    parameterError = true;
                    goto cleanup;
                }
                errno = 0;
                performedIO = true;
                bytesProcessed = fwrite(AS_ARRAY_RAW(*bufferValue), 1, bytesToWrite, stream);
                if (bytesProcessed < bytesToWrite && ferror(stream)) {
                    last_io_error = pascalIoFromErrno(errno);
                }
            } else {
                tempBuffer = (unsigned char*)malloc(bytesToWrite);
                if (!tempBuffer) {
                    runtimeError(vm, "BlockWrite: memory allocation failed.");
                    last_io_error = 1;
                    parameterError = true;
                    goto cleanup;
                }
                for (size_t i = 0; i < bytesToWrite && AS_ARRAY(*bufferValue); ++i) {
                    tempBuffer[i] = valueToByte(&AS_ARRAY(*bufferValue)[i]);
                }
                errno = 0;
                performedIO = true;
                bytesProcessed = fwrite(tempBuffer, 1, bytesToWrite, stream);
                if (bytesProcessed < bytesToWrite && ferror(stream)) {
                    last_io_error = pascalIoFromErrno(errno);
                }
            }
        } else {
            performedIO = true;
            bytesProcessed = 0;
        }
    }

    if (recordSize > 0) {
        recordsProcessed = (long long)(bytesProcessed / (size_t)recordSize);
    } else {
        recordsProcessed = (long long)bytesProcessed;
    }

cleanup:
    if (tempBuffer) {
        free(tempBuffer);
        tempBuffer = NULL;
    }

    if (!parameterError) {
        if (!last_io_error && stream && ferror(stream)) {
            last_io_error = pascalIoFromErrno(errno);
        } else if (last_io_error != 1) {
            last_io_error = 0;
        }
        if (resultSlot && performedIO) {
            assignCountToResult(resultSlot, recordsProcessed);
        }
    }

    return makeVoid();
}

/* The value range of an integer Read/Readln/Val destination. */
static void builtinIntTypeRange(VarType type, long long* lo, unsigned long long* hi) {
    switch (type) {
        case TYPE_INT8:   *lo = INT8_MIN;  *hi = INT8_MAX;   break;
        case TYPE_INT16:  *lo = INT16_MIN; *hi = INT16_MAX;  break;
        case TYPE_INT32:  *lo = INT32_MIN; *hi = INT32_MAX;  break;
        case TYPE_UINT8:
        case TYPE_BYTE:   *lo = 0;         *hi = UINT8_MAX;  break;
        case TYPE_UINT16:
        case TYPE_WORD:   *lo = 0;         *hi = UINT16_MAX; break;
        case TYPE_UINT32: *lo = 0;         *hi = UINT32_MAX; break;
        case TYPE_UINT64: *lo = 0;         *hi = UINT64_MAX; break;
        default:          *lo = LLONG_MIN; *hi = LLONG_MAX;  break;
    }
}

/* Parse the decimal integer at `text` (leading whitespace skipped) for a
 * destination of type `type`. False when there is no number or it does not
 * fit. Pascal reads an Int64 (a QWord for an unsigned variable, so -5 into
 * a Word is an error), as Free Pascal does, and the store keeps the
 * variable's bits (99999999999 read into a LongInt is 1215752191, 300 into
 * a Byte 44); only a number past that is error 106. Other front ends
 * refuse a number the destination cannot hold. On success *endp points
 * past the digits. */
static bool builtinParseIntForType(VarType type, const char* text, const char** endp, long long* out) {
    long long lo;
    unsigned long long hi;
    builtinIntTypeRange(type, &lo, &hi);
    if (frontendIsPascal()) builtinIntTypeRange(lo == 0 ? TYPE_UINT64 : TYPE_INT64, &lo, &hi);
    const char* p = text;
    while (isspace((unsigned char)*p)) p++;
    char* e = NULL;
    errno = 0;
    if (lo == 0 && *p != '-') {
        unsigned long long v = strtoull(p, &e, 10);
        if (e == p || errno == ERANGE || v > hi) return false;
        *out = (long long)v;
    } else {
        long long v = strtoll(p, &e, 10);
        if (e == p || errno == ERANGE || v < lo || (v > 0 && (unsigned long long)v > hi)) return false;
        *out = v;
    }
    *endp = e;
    return true;
}

/* Turbo/Free Pascal's IOResult for text that is not a number of the
 * destination's type. */
#define VM_IO_INVALID_NUMERIC_FORMAT 106

/* The next whitespace-delimited token of `stream`, in a buffer grown to fit
 * (Read used to cut tokens at 1023 bytes and return the rest as the next
 * token). The caller frees *out. False at end of input. */
static bool readTokenAlloc(VM* vm, FILE* stream, char** out, size_t* out_len) {
    int ch;
    do {
        ch = vmInputGetc(vm, stream);
    } while (ch != EOF && isspace(ch));
    if (ch == EOF) {
        return false;
    }
    size_t len = 0, cap = 64;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        return false;
    }
    while (ch != EOF && !isspace(ch)) {
        if (len + 1 >= cap) {
            char* grown = (char*)realloc(buf, cap * 2);
            if (!grown) {
                free(buf);
                return false;
            }
            buf = grown;
            cap *= 2;
        }
        buf[len++] = (char)ch;
        ch = vmInputGetc(vm, stream);
    }
    if (ch != EOF) {
        ungetc(ch, stream);
    }
    buf[len] = '\0';
    *out = buf;
    *out_len = len;
    return true;
}

/* Read(Bytes[k]) / Readln(Bytes[k]): an element of a packed byte array is
 * passed as the address of a raw byte, not of a Value. For the call, each such
 * argument is swapped for a pointer to a Byte cell, and the cells are stored
 * back afterwards. */
typedef struct {
    uint8_t *raw;
    Value cell;
    Value original;
} ByteVarArg;

static ByteVarArg *byteVarArgsBegin(Value *args, int start, int count) {
    ByteVarArg *shims = NULL;
    for (int i = start; i < count; i++) {
        if (VALUE_TYPE(args[i]) != TYPE_POINTER || !AS_POINTER(args[i]) ||
            PTR_BASE_TYPE_NODE(args[i]) != BYTE_ARRAY_PTR_SENTINEL) {
            continue;
        }
        if (!shims) {
            shims = calloc((size_t)count, sizeof(ByteVarArg));
            if (!shims) return NULL;
        }
        shims[i].raw = (uint8_t *)AS_POINTER(args[i]);
        shims[i].cell = makeByte(*shims[i].raw);
        shims[i].original = args[i];
        args[i] = makePointer(&shims[i].cell, NULL);
    }
    return shims;
}

static void byteVarArgsEnd(ByteVarArg *shims, Value *args, int start, int count) {
    if (!shims) return;
    for (int i = start; i < count; i++) {
        if (!shims[i].raw) continue;
        *shims[i].raw = (uint8_t)AS_INTEGER(shims[i].cell);
        freeValue(&args[i]);
        args[i] = shims[i].original;
    }
    free(shims);
}

/* Pascal: what Read and Readln give a variable at the end of a text file,
 * as Free Pascal does: '' for a string, 0 for a number, False, and Ctrl-Z
 * (#26) for a Char; IOResult stays 0. The variable used to keep its old
 * value, so a loop reading past the end saw the last line again. (Free
 * Pascal stops with error 106 for a Real; PSCAL gives 0, as for an
 * integer.) An enumeration has no value without a name: the result is the
 * I/O error for one, 0 for all others. */
static int pascalReadEofValue(Value* dst) {
    if (!dst) return 0;
    if (VALUE_TYPE(*dst) == TYPE_ENUM) return VM_IO_INVALID_NUMERIC_FORMAT;
    if (VALUE_TYPE(*dst) == TYPE_NIL) {
        SET_VALUE_TYPE(dst, TYPE_STRING);
        pscalStringEnsureObj(dst);
        AS_STRING(*dst) = NULL;
    }
    switch (VALUE_TYPE(*dst)) {
        case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64:
        case TYPE_UINT8: case TYPE_BYTE: case TYPE_UINT16: case TYPE_WORD:
        case TYPE_UINT32: case TYPE_UINT64: case TYPE_BOOLEAN:
            SET_INT_VALUE(dst, 0);
            break;
        case TYPE_FLOAT: case TYPE_DOUBLE: case TYPE_LONG_DOUBLE:
            SET_REAL_VALUE(dst, 0.0L);
            break;
        case TYPE_CHAR:
            SET_CHAR_VALUE(dst, 26);
            SET_INT_VALUE(dst, 26);
            break;
        case TYPE_WIDECHAR:
            *dst = makeWideChar(26);
            break;
        case TYPE_STRING: case TYPE_UNICODE_STRING:
            (void)builtinRebindStringValue(dst, "", 0);
            break;
        case TYPE_ARRAY:
            (void)pascalStoreTextInCharArray(NULL, dst, "", 0, false);
            break;
        default:
            break;
    }
    return 0;
}

/* Reads the name of an enumeration's value, as Write writes it. */
static int readEnumName(Value* dst, const char* name, size_t length) {
    int ordinal = pscalEnumOrdinalOf(dst, name, length);
    return ordinal >= 0 && builtinSetEnumOrdinal(dst, ordinal) ? 0 : VM_IO_INVALID_NUMERIC_FORMAT;
}

/* The next character of a text file for a WideChar: all of its bytes in UTF-8. A byte that begins no such character
 * is one by itself. EOF at the end of the file. */
static int readWideChar(VM* vm, FILE* stream) {
    int first = vmInputGetc(vm, stream);
    if (first < 0x80) return first;
    char bytes[4] = {(char)first};
    int length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : 2, got = 1;
    while (got < length) {
        int next = vmInputGetc(vm, stream);
        if (next == EOF) break;
        bytes[got++] = (char)next;
        if ((next & 0xC0) != 0x80) break;
    }
    uint32_t code = 0;
    size_t taken = 0;
    if (decodeUtf8Codepoint(bytes, (size_t)got, &code, &taken)) return (int)code;
    while (got > 1) ungetc((unsigned char)bytes[--got], stream);
    return first;
}

/* Free Pascal's text Read sets each variable to 0, '' or #0 before it looks
 * for a pending I/O error or a file that is not open, so a Read that does
 * nothing still empties its variables. A typed file's Read leaves them. */
static void pascalReadSkipped(Value* args, int arg_count) {
    if (!frontendIsPascal()) return;
    int start = 0;
    if (arg_count > 0) {
        const Value* a0 = &args[0];
        if (VALUE_TYPE(*a0) == TYPE_POINTER && AS_POINTER(*a0)) a0 = (const Value*)AS_POINTER(*a0);
        if (VALUE_TYPE(*a0) == TYPE_FILE) {
            if (FILE_ELEMENT_TYPE(*a0) != TYPE_VOID && FILE_ELEMENT_TYPE(*a0) != TYPE_UNKNOWN) return;
            start = 1;
        }
    }
    ByteVarArg *byteArgs = byteVarArgsBegin(args, start, arg_count);
    for (int i = start; i < arg_count; i++) {
        if (VALUE_TYPE(args[i]) != TYPE_POINTER || !AS_POINTER(args[i])) continue;
        Value* dst = (Value*)AS_POINTER(args[i]);
        pascalReadEofValue(dst);
        if (VALUE_TYPE(*dst) == TYPE_CHAR) { SET_CHAR_VALUE(dst, 0); SET_INT_VALUE(dst, 0); }
        if (VALUE_TYPE(*dst) == TYPE_WIDECHAR) *dst = makeWideChar(0);
    }
    byteVarArgsEnd(byteArgs, args, start, arg_count);
}

static Value readValues(VM* vm, int arg_count, Value* args, FILE* text) {
    if (PASCAL_IO_PENDING()) { pascalReadSkipped(args, arg_count); return makeVoid(); }
    FILE* input_stream = stdin;
    bool default_input = true;
    int var_start_index = 0;
    int io_error = 0;
    bool binary_file = false;
    VarType binary_element_type = TYPE_VOID;
    size_t binary_element_size = 0;

    if (text) {
        input_stream = text;
        default_input = false;
        var_start_index = 1;
    }
    // Determine input stream: allow FILE or ^FILE
    if (arg_count > 0 && !text) {
        const Value* a0 = &args[0];
        if (VALUE_TYPE(*a0) == TYPE_POINTER && AS_POINTER(*a0)) a0 = (const Value*)AS_POINTER(*a0);
        if (VALUE_TYPE(*a0) == TYPE_FILE) {
            if (!AS_FILE(*a0)) {
                if (frontendIsPascal()) { pascalReadSkipped(args, arg_count); vmCommitLastIoError(103); return makeVoid(); }
                runtimeError(vm, "File not open for Read.");
                io_error = 1;
                vmCommitLastIoError(io_error);
                return makeVoid();
            }
            input_stream = vmInputStream(AS_FILE(*a0));
            default_input = false;
            var_start_index = 1;
            // A typed file of a scalar type holds its elements in the binary
            // layout Write gives them (same test as Write's).
            int string_cap = typedFileStringCap((Value*)a0);
            if (string_cap > 0) {
                binary_file = true;
                binary_element_type = TYPE_STRING;
                binary_element_size = (size_t)string_cap;
            } else if (FILE_ELEMENT_TYPE(*a0) == TYPE_ARRAY && frontendIsPascal()) {
                binary_file = true;
                binary_element_type = TYPE_ARRAY;
            } else if (FILE_ELEMENT_TYPE(*a0) != TYPE_VOID && FILE_ELEMENT_TYPE(*a0) != TYPE_UNKNOWN &&
                (FILE_RECORD_SIZE_EXPLICIT(*a0) || FILE_ELEMENT_TYPE_DEF(*a0) != NULL)) {
                long long size_bytes = 0;
                if (builtinSizeForVarType(FILE_ELEMENT_TYPE(*a0), &size_bytes) && size_bytes > 0 &&
                    (size_t)size_bytes <= sizeof(long double)) {
                    binary_file = true;
                    binary_element_type = FILE_ELEMENT_TYPE(*a0);
                    binary_element_size = (size_t)size_bytes;
                } else if (typedFileElementBytes((Value*)a0) > 0) {
                    binary_file = true;
                    binary_element_type = TYPE_RECORD;
                }
            }
        }
    }

    if (default_input) {
        FILE* in = pascalDefaultInputStream(vm);
        if (!in || (vm->pas_input_closed && frontendIsPascal())) {
            if (frontendIsPascal()) { pascalReadSkipped(args, arg_count); vmCommitLastIoError(103); return makeVoid(); }
            runtimeError(vm, "File not open for Read.");
            vmCommitLastIoError(1);
            return makeVoid();
        }
        input_stream = vmInputStream(in);
    }
    if (input_stream == stdin) {
        vmPrepareCanonicalInput();
    }

    ByteVarArg *byteArgs = byteVarArgsBegin(args, var_start_index, arg_count);
    for (int i = var_start_index; i < arg_count; i++) {
        if (VALUE_TYPE(args[i]) != TYPE_POINTER || !AS_POINTER(args[i])) {
            runtimeError(vm, "Read requires VAR parameters to read into.");
            io_error = 1;
            break;
        }
        Value* dst = (Value*)AS_POINTER(args[i]);

        if (binary_file) {
            int read_error = 0;
            bool got = binary_element_type == TYPE_STRING
                ? typedReadString(vm, input_stream, dst, (int)binary_element_size, &read_error)
                : binary_element_type == TYPE_ARRAY
                ? typedReadFixed(vm, input_stream, dst, &read_error)
                : binary_element_type == TYPE_RECORD
                ? (VALUE_TYPE(*dst) == TYPE_RECORD && typedReadRecord(vm, input_stream, dst, &read_error))
                : readBinaryElement(vm, input_stream, dst, binary_element_type, binary_element_size, &read_error);
            if (!got) {
                io_error = read_error ? read_error : 1;
                break;
            }
            continue;
        }
        if (VALUE_TYPE(*dst) == TYPE_CHAR) {
            int ch = vmInputGetc(vm, input_stream);
            if (ch == EOF) {
                io_error = feof(input_stream) ? 0 : 1;
                if (!io_error && frontendIsPascal()) { pascalReadEofValue(dst); continue; }
                break;
            }
            SET_CHAR_VALUE(dst, ch);
            SET_INT_VALUE(dst, AS_CHAR(*dst));
            continue;
        }
        if (VALUE_TYPE(*dst) == TYPE_WIDECHAR) {
            int code = readWideChar(vm, input_stream);
            if (code != EOF) {
                *dst = makeWideChar(code);
                continue;
            }
            io_error = feof(input_stream) ? 0 : 1;
            if (!io_error && frontendIsPascal()) { pascalReadEofValue(dst); continue; }
            break;
        }
        ArrayObj* chars = frontendIsPascal() ? pascalCharArrayOf(dst) : NULL;
        if (!chars && (VALUE_TYPE(*dst) == TYPE_RECORD || VALUE_TYPE(*dst) == TYPE_ARRAY)) {
            int first = vmInputGetc(vm, input_stream);   // Wait for a pipe's first bytes.
            if (first != EOF) {
                ungetc(first, input_stream);
            }
            if (!readStructuredValue(vm, input_stream, dst)) {
                io_error = 1;
                break;
            }
            continue;
        }

        /* Pascal's Read into a string takes the rest of the line, blanks and
         * all, at most the string's length (string[N]), and leaves the end of
         * line (and anything past N) to be read next, as Free Pascal does. So
         * does Read into an array of Char, as many as it has. */
        if (chars || (frontendIsPascal() && isPascalStringType(VALUE_TYPE(*dst)))) {
            long long cap = chars ? (long long)chars->upper_bounds[0] - chars->lower_bounds[0] + 1
                          : STRING_MAX_LENGTH(*dst) > 0 ? STRING_MAX_LENGTH(*dst) : -1;
            size_t len = 0, size = 64;
            char* text = malloc(size);
            if (!text) { io_error = 1; break; }
            while (cap < 0 || (long long)len < cap) {
                int ch = vmInputGetc(vm, input_stream);
                if (ch == EOF) break;
                if (ch == '\n' || ch == '\r') { ungetc(ch, input_stream); break; }
                if (len + 2 > size) {
                    size *= 2;
                    char* grown = realloc(text, size);
                    if (!grown) { free(text); text = NULL; break; }
                    text = grown;
                }
                text[len++] = (char)ch;
            }
            if (!text) { io_error = 1; break; }
            text[len] = '\0';
            if (chars) pascalStoreTextInCharArray(vm, dst, text, len, false);
            else if (!builtinRebindStringValue(dst, text, len)) io_error = 1;
            free(text);
            if (io_error) break;
            continue;
        }

        char* buffer = NULL;
        size_t buffer_len = 0;
        if (!readTokenAlloc(vm, input_stream, &buffer, &buffer_len)) {
            io_error = feof(input_stream) ? 0 : 1;
            if (!io_error && frontendIsPascal()) {
                free(buffer);
                io_error = pascalReadEofValue(dst);
                if (io_error) break;
                continue;
            }
            break;
        }

        /* Pascal: only blanks before the end of the line or file give a
         * number 0 and no error, as Free Pascal reads them. */
        if (frontendIsPascal() && buffer_len == 0 &&
            (isIntlikeType(VALUE_TYPE(*dst)) || isRealType(VALUE_TYPE(*dst))) &&
            VALUE_TYPE(*dst) != TYPE_CHAR && VALUE_TYPE(*dst) != TYPE_BOOLEAN) {
            free(buffer);
            pascalReadEofValue(dst);
            continue;
        }
        // A number is the whole token: "12x" is not 12.
        switch (VALUE_TYPE(*dst)) {
            case TYPE_INT8:
            case TYPE_INT16:
            case TYPE_INT32: /* TYPE_INTEGER */
            case TYPE_INT64:
            case TYPE_UINT8:
            case TYPE_BYTE:
            case TYPE_UINT16:
            case TYPE_WORD:
            case TYPE_UINT32:
            case TYPE_UINT64: {
                const char* endp = NULL;
                long long v = 0;
                if (!builtinParseIntForType(VALUE_TYPE(*dst), buffer, &endp, &v) || *endp != '\0') {
                    io_error = VM_IO_INVALID_NUMERIC_FORMAT;
                    break;
                }
                SET_INT_VALUE(dst, v);
                break;
            }
            case TYPE_FLOAT:
            case TYPE_DOUBLE: /* TYPE_REAL */
            case TYPE_LONG_DOUBLE: {
                errno = 0;
                char* endp = NULL;
                long double v = strtold(buffer, &endp);
                if (endp == buffer || *endp != '\0' || errno == ERANGE) {
                    io_error = VM_IO_INVALID_NUMERIC_FORMAT;
                    break;
                }
                SET_REAL_VALUE(dst, v);
                break;
            }
            case TYPE_BOOLEAN: {
                if (strcasecmp(buffer, "true") == 0 || strcmp(buffer, "1") == 0) {
                    SET_INT_VALUE(dst, 1);
                } else if (strcasecmp(buffer, "false") == 0 || strcmp(buffer, "0") == 0) {
                    SET_INT_VALUE(dst, 0);
                } else {
                    SET_INT_VALUE(dst, 0);
                    io_error = 1;
                }
                break;
            }
            case TYPE_STRING:
            case TYPE_UNICODE_STRING:
            case TYPE_NIL: {
                // A fresh StringObj, the old one released (see
                // builtinRebindStringValue); it used to be orphaned.
                if (!builtinRebindStringValue(dst, buffer, buffer_len)) {
                    io_error = 1;
                }
                break;
            }
            case TYPE_ENUM:
                io_error = readEnumName(dst, buffer, buffer_len);
                break;
            default:
                runtimeError(vm, "Cannot Read into a variable of type %s.", varTypeToString(VALUE_TYPE(*dst)));
                io_error = 1;
                i = arg_count;
                break;
        }
        free(buffer);
        if (io_error) {
            break;
        }
    }

    byteVarArgsEnd(byteArgs, args, var_start_index, arg_count);
    if (!io_error && ferror(input_stream)) io_error = 1;

    if (input_stream == stdin) {
        vmLineIsRead(vm, NULL);
    }

    vmCommitLastIoError(io_error);
    return makeVoid();
}

Value vmBuiltinRead(VM* vm, int arg_count, Value* args) {
    return readValues(vm, arg_count, args, NULL);
}

/* ReadStr(const S; out Args...): the values that Read would take from a text file with S in it. */
Value vmBuiltinPascalReadStr(VM* vm, int arg_count, Value* args) {
    char letter[5];
    const char* text = arg_count >= 1 ? valueText(&args[0], letter) : NULL;
    if (!text) {
        runtimeError(vm, "ReadStr expects a string and the variables to read from it.");
        return makeVoid();
    }
    char* copy = strdup(text[0] ? text : " ");   /* A stream over no bytes is refused by some systems. */
    FILE* stream = copy ? fmemopen(copy, strlen(copy), "r") : NULL;
    if (!stream) {
        free(copy);
        runtimeError(vm, "ReadStr: out of memory.");
        return makeVoid();
    }
    if (!text[0]) (void)fgetc(stream);
    Value result = readValues(vm, arg_count, args, stream);
    fclose(stream);
    free(copy);
    return result;
}

/* skip_blanks: CLike's scanf, which skips them before a word as C's does. */
static Value readLineInto(VM* vm, int arg_count, Value* args, bool skip_blanks) {
    if (PASCAL_IO_PENDING()) { pascalReadSkipped(args, arg_count); return makeVoid(); }
    fflush(stdout);
    FILE* input_stream = stdin;
    bool default_input = true;
    int var_start_index = 0;
    // Clear any previous IO error so a successful read won't report stale
    // failures from earlier operations (e.g. failed parse on a prior call).
    int io_error = 0;

    // 1) Determine input stream: allow FILE or ^FILE
    if (arg_count > 0) {
        const Value* a0 = &args[0];
        if (VALUE_TYPE(*a0) == TYPE_POINTER && AS_POINTER(*a0)) a0 = (const Value*)AS_POINTER(*a0);
        if (VALUE_TYPE(*a0) == TYPE_FILE) {
            if (!AS_FILE(*a0)) {
                if (frontendIsPascal()) { pascalReadSkipped(args, arg_count); vmCommitLastIoError(103); return makeVoid(); }
                runtimeError(vm, "File not open for Readln.");
                io_error = 1;
                vmCommitLastIoError(io_error);
                return makeVoid();
            }
            input_stream = vmInputStream(AS_FILE(*a0));
            default_input = false;
            var_start_index = 1;
        }
    }

    if (default_input) {
        FILE* in = pascalDefaultInputStream(vm);
        if (!in || (vm->pas_input_closed && frontendIsPascal())) {
            if (frontendIsPascal()) { pascalReadSkipped(args, arg_count); vmCommitLastIoError(103); return makeVoid(); }
            runtimeError(vm, "File not open for Readln.");
            vmCommitLastIoError(1);
            return makeVoid();
        }
        input_stream = vmInputStream(in);
    }
    if (input_stream == stdin) {
        vmPrepareCanonicalInput();
    }

    // 2) Read full line
    VmLineBuf line = {0};
    if (!vmReadLineInterruptible(vm, input_stream, &line)) {
        free(line.data);
        io_error = (feof(input_stream) || s_vmReadLineHitEof) ? 0 : 1;
        if (getenv("PSCALI_TOOL_DEBUG")) {
            fprintf(stderr,
                    "[readln] interrupted io_error=%d abort=%d exit=%d suspend=%d\n",
                    io_error,
                    vm ? (int)vm->abort_requested : -1,
                    vm ? (int)vm->exit_requested : -1,
                    vm ? (int)vm->suspend_unwind_requested : -1);
        }
        if (!io_error && frontendIsPascal()) {
            ByteVarArg *eofArgs = byteVarArgsBegin(args, var_start_index, arg_count);
            for (int i = var_start_index; i < arg_count; i++) {
                if (VALUE_TYPE(args[i]) == TYPE_POINTER && AS_POINTER(args[i])) {
                    int failed = pascalReadEofValue((Value*)AS_POINTER(args[i]));
                    if (!io_error) io_error = failed;
                }
            }
            byteVarArgsEnd(eofArgs, args, var_start_index, arg_count);
        }
        if (input_stream == stdin) vmLineIsRead(vm, NULL);
        vmCommitLastIoError(io_error);
        return makeVoid();
    }
    char* line_buffer = line.data;
    line_buffer[strcspn(line_buffer, "\r\n")] = '\0';

    // 3) Parse vars from buffer
    const char* p = line_buffer;
    ByteVarArg *byteArgs = byteVarArgsBegin(args, var_start_index, arg_count);
    for (int i = var_start_index; i < arg_count; i++) {
        if (VALUE_TYPE(args[i]) != TYPE_POINTER || !AS_POINTER(args[i])) {
            runtimeError(vm, "Readln requires VAR parameters to read into.");
            io_error = 1;
            break;
        }
        Value* dst = (Value*)AS_POINTER(args[i]);

        /* Blanks are skipped only before a number or a Boolean: a string or a
         * Char read takes them, as in Free Pascal (`Read(f, a, b);
         * ReadLn(f, s)` on "10 20 alpha" gives s = ' alpha'). In CLike and Rea
         * too, where a text file read line by line lost its indentation. */
        ArrayObj* chars = frontendIsPascal() ? pascalCharArrayOf(dst) : NULL;
        if (skip_blanks ||
            !(VALUE_TYPE(*dst) == TYPE_CHAR || VALUE_TYPE(*dst) == TYPE_WIDECHAR || VALUE_TYPE(*dst) == TYPE_NIL ||
              chars || isPascalStringType(VALUE_TYPE(*dst)))) {
            while (isspace((unsigned char)*p)) p++;
        }

        // If the destination has not been initialized, default it to an empty
        // string so that Readln can populate it.  Variables declared as
        // strings start out with the TYPE_NIL tag which caused the builtin to
        // reject them.  Treating TYPE_NIL as a string matches Pascal's
        // semantics where uninitialised strings can be read into directly.
        if (VALUE_TYPE(*dst) == TYPE_NIL) {
            SET_VALUE_TYPE(dst, TYPE_STRING);
            pscalStringEnsureObj(dst); // was TYPE_NIL, no wrapper yet
            AS_STRING(*dst) = NULL;
        }

        /* Pascal: a number with nothing but blanks left on the line is 0
         * and no error, as Free Pascal reads it. */
        if (frontendIsPascal() && *p == '\0' &&
            (isIntlikeType(VALUE_TYPE(*dst)) || isRealType(VALUE_TYPE(*dst))) &&
            VALUE_TYPE(*dst) != TYPE_CHAR && VALUE_TYPE(*dst) != TYPE_BOOLEAN) {
            pascalReadEofValue(dst);
            continue;
        }
        if (chars) {
            size_t taken = strlen(p);
            long long room = (long long)chars->upper_bounds[0] - chars->lower_bounds[0] + 1;
            if ((long long)taken > room) taken = (size_t)room;
            pascalStoreTextInCharArray(vm, dst, p, taken, false);
            p += taken;
            continue;
        }

        switch (VALUE_TYPE(*dst)) {
            case TYPE_INT8:
            case TYPE_INT16:
            case TYPE_INT32: /* TYPE_INTEGER */
            case TYPE_INT64:
            case TYPE_UINT8:
            case TYPE_BYTE:
            case TYPE_UINT16:
            case TYPE_WORD:
            case TYPE_UINT32:
            case TYPE_UINT64: {
                // The number may be followed directly by the next field
                // ("42abc" reads 42, then "abc"). See builtinParseIntForType
                // for a number the variable cannot hold.
                const char* endp = p;
                long long v = 0;
                if (!builtinParseIntForType(VALUE_TYPE(*dst), p, &endp, &v)) {
                    io_error = VM_IO_INVALID_NUMERIC_FORMAT;
                    v = 0;
                    endp = p;
                }
                SET_INT_VALUE(dst, v);
                p = endp;
                break;
            }
            case TYPE_FLOAT:
            case TYPE_DOUBLE: /* TYPE_REAL */
            case TYPE_LONG_DOUBLE: {
                errno = 0;
                char* endp = NULL;
                long double v = strtold(p, &endp);
                if (endp == p || errno == ERANGE) { io_error = VM_IO_INVALID_NUMERIC_FORMAT; v = 0.0; endp = (char*)p; }
                SET_REAL_VALUE(dst, v);
                p = endp ? endp : p;
                break;
            }
            case TYPE_BOOLEAN: {
                if (strncasecmp(p, "true", 4) == 0) {
                    SET_INT_VALUE(dst, 1);
                    p += 4;
                } else if (strncasecmp(p, "false", 5) == 0) {
                    SET_INT_VALUE(dst, 0);
                    p += 5;
                } else {
                    errno = 0;
                    char* endp = NULL;
                    long long v = strtoll(p, &endp, 10);
                    if (endp == p || errno == ERANGE) { io_error = 1; v = 0; }
                    SET_INT_VALUE(dst, v ? 1 : 0);
                    p = endp ? endp : p;
                }
                break;
            }
            case TYPE_CHAR: {
                if (*p) {
                SET_CHAR_VALUE(dst, (unsigned char)*p++);
                SET_INT_VALUE(dst, AS_CHAR(*dst));
                } else {
                    SET_CHAR_VALUE(dst, '\0');
                    SET_INT_VALUE(dst, 0);
                    io_error = 1;
                }
                break;
            }

            case TYPE_WIDECHAR: {
                uint32_t code = (unsigned char)*p;
                size_t taken = *p != '\0';
                if (taken && !decodeUtf8Codepoint(p, strlen(p), &code, &taken)) taken = 1;
                *dst = makeWideChar((int)code);
                p += taken;
                if (!taken) io_error = 1;
                break;
            }

            case TYPE_STRING:
            case TYPE_UNICODE_STRING: {
                // Rebind to a FRESH StringObj rather than overwriting the one
                // already attached.
                //
                // Copying a string Value copies the StringObj pointer, so any
                // number of Values can share one object. Reusing it here --
                // free(old buffer), install the new one, re-tag the same
                // wrapper -- mutated every one of those sharers at once. In
                // Aether that made the ordinary read-and-keep loop silently
                // wrong:
                //
                //     readln(f, line); a = line;   // "one"
                //     readln(f, line); b = line;   // "two"
                //     readln(f, line);             // "three"
                //     -> a, b and line all read "three"
                //
                // Reading a file into an array produced N copies of the last
                // line, with no error. Allocating a new object leaves earlier
                // copies pointing at the value they were given, which is what
                // plain assignment already does (`s = t;` then `t = "x";`
                // never disturbed `s`). builtinRebindStringValue releases
                // this variable's reference to the previous object (it used
                // to leak, one object per line read) and keeps a string[N]
                // limit.
                if (!builtinRebindStringValue(dst, p, strlen(p))) {
                    runtimeError(vm, "Out of memory in Readln.");
                    io_error = 1;
                    break;
                }
                i = arg_count; // consume the line; ignore trailing params
                break;
            }

            case TYPE_ENUM: {
                size_t length = strcspn(p, " \t\v\f");
                int failed = readEnumName(dst, p, length);
                if (!io_error) io_error = failed;
                p += length;
                break;
            }

            default:
                runtimeError(vm, "Cannot Readln into a variable of type %s.", varTypeToString(VALUE_TYPE(*dst)));
                io_error = 1;
                i = arg_count;
                break;
        }
    }

    byteVarArgsEnd(byteArgs, args, var_start_index, arg_count);
    if (!io_error && ferror(input_stream)) io_error = 1;

    if (input_stream == stdin) {
        vmLineIsRead(vm, line.data);
    }
    free(line.data);

    vmCommitLastIoError(io_error);
    return makeVoid();
}

Value vmBuiltinReadln(VM* vm, int arg_count, Value* args) {
    return readLineInto(vm, arg_count, args, false);
}

Value vmBuiltinScanf(VM* vm, int arg_count, Value* args) {
    return readLineInto(vm, arg_count, args, true);
}

#include "clike_library.inc"

static bool vmTraceStdoutEnabled(void) {
    static atomic_int trace_mode = -1;
    if (atomic_load_explicit(&trace_mode, memory_order_relaxed) < 0) {
        const char *env = getenv("REA_TRACE_STDOUT");
        if (!env || !*env) {
            env = getenv("PSCAL_TRACE_STDOUT");
        }
        atomic_store_explicit(&trace_mode, env && *env && env[0] != '0', memory_order_relaxed);
    }
    return atomic_load_explicit(&trace_mode, memory_order_relaxed) == 1;
}

static void vmTraceDescribeValue(const Value *val) {
    if (!val) {
        fprintf(stderr, "  [TRACE stdout] <null value>\n");
        return;
    }
    switch (VALUE_TYPE(*val)) {
        case TYPE_STRING:
            fprintf(stderr, "  [TRACE stdout] string: \"%.*s\"\n",
                    80, AS_STRING(*val) ? AS_STRING(*val) : "");
            break;
        case TYPE_CHAR:
            fprintf(stderr, "  [TRACE stdout] char: %d\n", AS_CHAR(*val));
            break;
        case TYPE_BOOLEAN:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_WORD:
        case TYPE_BYTE:
            fprintf(stderr, "  [TRACE stdout] int: %lld\n", (long long)AS_INTEGER(*val));
            break;
        case TYPE_REAL:
        case TYPE_FLOAT:
            fprintf(stderr, "  [TRACE stdout] real: %Lf\n", (long double)AS_REAL(*val));
            break;
        default:
            fprintf(stderr, "  [TRACE stdout] value type %d\n", VALUE_TYPE(*val));
            break;
    }
}

// One write/writeln call is one locked stdio transaction, so concurrent
// threads (Aether `par` branches, Rea/Pascal threads) never interleave inside
// a line. The stdio locks are recursive, so the fputs/fwrite/fprintf calls
// made while the lock is held still take it themselves without deadlocking.
// On POSIX the unlock is also a cancellation cleanup handler: a worker
// thread cancelled inside the write (iOS in-process background jobs are
// stopped with pthread_cancel) must not leave the stream locked for good.
#if !defined(_WIN32) || defined(__CYGWIN__)
static void vmWriteUnlockStream(void *stream) {
    funlockfile((FILE *)stream);
}

/* read_line() -> Text: the next line of stdin without its line break, or ""
 * at end of input. read_all_stdin() -> Text: the rest of stdin, each line
 * ending in "\n". Aether's replacements for readln (D60); both go through
 * readln's own interruptible line reader, so ^C and the iOS session stdin
 * behave the same. Lines have no length limit (they were split at 1 MiB). */
static bool vmReadStdinLine(VM *vm, VmLineBuf *line) {
    bool ok = vmReadLineInterruptible(vm, stdin, line);
    vmCommitLastIoError(ok || feof(stdin) || s_vmReadLineHitEof ? 0 : 1);
    return ok;
}

/* Aether's array-slice bounds and @pre/@post guards stop through here with
 * their coded message ("[ARR-003] slice end 99 is past ...", "[CON-001] Aether
 * @pre failed in half"), so the stop is a run-time error: it names the file
 * and line, and under --diagnostics-json its record has them. A write to
 * stderr and halt(1) gave neither (a model tester, 2026-12-01). The arguments
 * are the message's pieces: Text, Int or Real. */
static Value vmBuiltinAetherGuardStop(VM *vm, int arg_count, Value *args) {
    char msg[1024];
    size_t used = 0;
    msg[0] = '\0';
    for (int i = 0; i < arg_count; i++) {
        char piece[256];
        Value v = args[i];
        if (isPascalStringType(VALUE_TYPE(v))) {
            snprintf(piece, sizeof(piece), "%s", AS_STRING(v) ? AS_STRING(v) : "");
        } else if (IS_INTLIKE(v)) {
            snprintf(piece, sizeof(piece), "%lld", (long long)AS_INTEGER(v));
        } else if (isRealType(VALUE_TYPE(v))) {
            snprintf(piece, sizeof(piece), "%.17Lg", (long double)AS_REAL(v));
        } else {
            snprintf(piece, sizeof(piece), "?");
        }
        size_t n = strlen(piece);
        if (used + n >= sizeof(msg)) n = sizeof(msg) - 1 - used;
        memcpy(msg + used, piece, n);
        used += n;
        msg[used] = '\0';
    }
    /* A failed @pre is the caller's mistake, and the error's own line is the
     * function's: name the line of the call (2026-12-02). The frame on top is
     * the guarded function's; a task's first frame has no caller. */
    static const char kAnyCall[] = "\nhint: a call passed ";
    char *hint = strstr(msg, kAnyCall);
    if (hint && vm && vm->chunk && vm->chunk->code && vm->chunk->lines && vm->frameCount > 0) {
        const uint8_t *back = vm->frames[vm->frameCount - 1].return_address;
        const uint8_t *code = vm->chunk->code;
        int line = 0;
        const char *callFile = NULL;
        const char *here = NULL;
        if (back && back > code && back <= code + vm->chunk->count) {
            line = vm->chunk->lines[back - code - 1];
            callFile = bytecodeFileAt(vm->chunk, (size_t)(back - code - 1));
            if (vm->lastInstruction && vm->lastInstruction >= code)
                here = bytecodeFileAt(vm->chunk, (size_t)(vm->lastInstruction - code));
        }
        if (line > 0) {
            char withLine[1100];
            /* The error names the function's file: name the call's when it is another. */
            bool other = callFile && here && strcmp(callFile, here) != 0;
            snprintf(withLine, sizeof(withLine), "%.*s\nhint: the call on line %d%s%s passed %s",
                     (int)(hint - msg), msg, line, other ? " of " : "", other ? callFile : "",
                     hint + strlen(kAnyCall));
            runtimeError(vm, "%s", withLine);
            return makeVoid();
        }
    }
    runtimeError(vm, "%s", msg[0] ? msg : "a guard failed.");
    return makeVoid();
}

static Value vmBuiltinReadLine(VM *vm, int arg_count, Value *args) {
    (void)args;
    fflush(stdout);
    if (arg_count != 0) {
        runtimeError(vm, "read_line expects no arguments.");
        return makeUnicodeString("");
    }
    VmLineBuf line = {0};
    vmPrepareCanonicalInput();
    bool ok = vmReadStdinLine(vm, &line);
    vmLineIsRead(vm, ok ? line.data : NULL);
    Value v = ok ? makeUnicodeString(line.data) : makeUnicodeString("");
    free(line.data);
    return v;
}

static Value vmBuiltinReadAllStdin(VM *vm, int arg_count, Value *args) {
    (void)args;
    fflush(stdout);
    if (arg_count != 0) {
        runtimeError(vm, "read_all_stdin expects no arguments.");
        return makeUnicodeString("");
    }
    char *acc = NULL;
    size_t len = 0, cap = 0;
    VmLineBuf line = {0};
    // The terminal is set up once for the whole read, not once per line:
    // the per-line tcsetattr/tcflush (and a 1 MiB buffer per line) made
    // reading 500k short lines take 13 s.
    vmPrepareCanonicalInput();
    while (vmReadStdinLine(vm, &line)) {
        size_t n = strlen(line.data);
        if (len + n + 2 > cap) {
            size_t ncap = cap ? cap : 4096;
            while (ncap < len + n + 2) ncap *= 2;
            char *nb = (char *)realloc(acc, ncap);
            if (!nb) {
                free(line.data);
                free(acc);
                vmLineIsRead(vm, NULL);
                runtimeError(vm, "read_all_stdin: out of memory.");
                return makeUnicodeString("");
            }
            acc = nb;
            cap = ncap;
        }
        memcpy(acc + len, line.data, n);
        len += n;
        acc[len++] = '\n';
        acc[len] = '\0';
        if (vm && (vm->abort_requested || vm->exit_requested)) break;
    }
    vmLineIsRead(vm, NULL);
    free(line.data);
    Value v = makeUnicodeStringLen(acc ? acc : "", len);
    free(acc);
    return v;
}
#endif

/* Whether Write may leave its bytes in the buffer of `stream`, the file of
 * the file variable `file_value`: a file opened by its name, not a device
 * (/dev/tty, /dev/stderr) or one of the standard streams. In the app, where a
 * program ends without the process exiting, every Write still flushes. */
static bool vmWriteFileKeepsBuffer(const Value* file_value, FILE* stream) {
#if defined(PSCAL_TARGET_IOS)
    (void)file_value; (void)stream;
    return false;
#else
    if (!file_value || !stream || stream == stderr || stream == stdin) return false;
    const char* name = FILE_FILENAME(*file_value);
    if (!name || !*name || strncmp(name, "/dev/", 5) == 0) return false;
    return !pscalRuntimeVmIsSharedFileStream(stream);
#endif
}

/* The first and the last byte that Write prints for a text, a string or a character of either kind; both are 0 for an
 * empty one. False for a value that is no text. */
static bool writtenTextEnds(const Value* v, char* first, char* last) {
    if (isPascalStringType(VALUE_TYPE(*v))) {
        const StringObj* string = PSCAL_VALUE_PTR(*v, StringObj);
        const char* text = string ? string->buffer : NULL;
        *first = text ? text[0] : '\0';
        *last = *first ? text[strlen(text) - 1] : '\0';
        return true;
    }
    if (IS_CHAR(*v)) {
        *first = *last = AS_CHAR(*v) < 0x80 ? (char)AS_CHAR(*v) : (char)0x80;
        return true;
    }
    return false;
}

/* Whether a blank separates two values of one Write: not beside a blank or a line's end that is there already, nor in
 * front of a closing mark, nor behind an opening one ("[", x, "]" is "[x]"), an equals sign and the like, nor behind an
 * empty text. */
static bool writeSeparates(const Value* left, const Value* right) {
    char first, last;
    if (writtenTextEnds(left, &first, &last) && (isspace((unsigned char)last) || strchr("=,.;:?!-)]}>\"'([{", last))) {
        return false;
    }
    return !(writtenTextEnds(right, &first, &last) && first &&
             (isspace((unsigned char)first) || strchr(",.;:)]}!?", first)));
}

Value vmBuiltinWrite(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count < 1) {
        runtimeError(vm, "Write expects at least a newline flag.");
        return makeVoid();
    }

    bool newline = false;
    bool suppress_spacing = (gSuppressWriteSpacing != 0);
    bool suppress_spacing_flag = false;
    last_io_error = 0;
    Value flag = args[0];
    if (isRealType(VALUE_TYPE(flag))) {
        newline = (AS_REAL(flag) != 0.0);
    } else if (IS_INTLIKE(flag)) {
        long long raw = AS_INTEGER(flag);
        newline = (raw & VM_WRITE_FLAG_NEWLINE) != 0;
        suppress_spacing_flag = ((raw & VM_WRITE_FLAG_SUPPRESS_SPACING) != 0);
        suppress_spacing = suppress_spacing || suppress_spacing_flag;
    } else if (VALUE_TYPE(flag) == TYPE_BOOLEAN) {
        newline = VAL_INT(flag) != 0;
    } else if (VALUE_TYPE(flag) == TYPE_CHAR) {
        newline = AS_CHAR(flag) != 0;
    }

    FILE* output_stream = stdout;
    int start_index = 1;
    const Value* file_value = NULL;
    bool binary_file = false;
    VarType binary_element_type = TYPE_VOID;
    size_t binary_element_size = 0;

    if (arg_count > 1) {
        const Value* first = &args[1];
        /* A file passed by address; a character or byte address (a PChar)
         * is not a Value and is never a file. */
        if (VALUE_TYPE(*first) == TYPE_POINTER && AS_POINTER(*first) &&
            !isPointerSentinel(PTR_BASE_TYPE_NODE(*first)) && !pascalValueIsPChar(first)) {
            first = (const Value*)AS_POINTER(*first);
        }
        if (VALUE_TYPE(*first) == TYPE_FILE) {
            if (!AS_FILE(*first)) {
                /* Free Pascal's 103, "File not open". */
                if (frontendIsPascal()) { last_io_error = 103; return makeVoid(); }
                runtimeError(vm, "File not open for writing.");
                return makeVoid();
            }
            output_stream = vmOutputStream(AS_FILE(*first));
            start_index = 2;
            file_value = first;
            if (FILE_ELEMENT_TYPE(*file_value) != TYPE_VOID && FILE_ELEMENT_TYPE(*file_value) != TYPE_UNKNOWN) {
                bool has_typed_metadata = FILE_RECORD_SIZE_EXPLICIT(*file_value) || FILE_ELEMENT_TYPE_DEF(*file_value) != NULL;
                int string_cap = typedFileStringCap((Value*)file_value);
                if (string_cap > 0) {
                    binary_file = true;
                    binary_element_type = TYPE_STRING;
                    binary_element_size = (size_t)string_cap;
                } else if (FILE_ELEMENT_TYPE(*file_value) == TYPE_ARRAY && frontendIsPascal()) {
                    binary_file = true;
                    binary_element_type = TYPE_ARRAY;
                } else if (has_typed_metadata) {
                    long long size_bytes = 0;
                    if (builtinSizeForVarType(FILE_ELEMENT_TYPE(*file_value), &size_bytes) && size_bytes > 0 &&
                        (size_t)size_bytes <= sizeof(long double)) {
                        binary_file = true;
                        binary_element_type = FILE_ELEMENT_TYPE(*file_value);
                        binary_element_size = (size_t)size_bytes;
                    } else if (typedFileElementBytes((Value*)file_value) > 0) {
                        binary_file = true;
                        binary_element_type = TYPE_RECORD;
                    }
                }
            }
        }
    }

    if (start_index == 1 && vm && vm->pas_output_closed && frontendIsPascal()) {
        last_io_error = 103; /* after Close(Output) */
        return makeVoid();
    }

    if (binary_file) {
        suppress_spacing = true;
        if (binary_element_type == TYPE_RECORD || binary_element_type == TYPE_ARRAY) {
            for (int i = start_index; i < arg_count; i++) {
                const Value* recVal = &args[i];
                if (VALUE_TYPE(*recVal) == TYPE_POINTER && AS_POINTER(*recVal)) {
                    recVal = (const Value*)AS_POINTER(*recVal);
                }
                if (typedValueHasLivePointer(recVal, 0)) {
                    runtimeError(vm, "Write to a typed file: the element holds a pointer other than nil, "
                                     "and an address means nothing in a file. Set the pointer to nil "
                                     "before writing it (a nil pointer is written, and read back, as nil).");
                    return makeVoid();
                }
            }
        }
    }

    int print_arg_count = arg_count - start_index;
    if (print_arg_count > MAX_WRITE_ARGS_VM) {
        runtimeError(vm, "VM Error: Too many arguments for WRITE/WRITELN (max %d).", MAX_WRITE_ARGS_VM);
        return makeVoid();
    }

    bool trace_stdout = vmTraceStdoutEnabled() && (output_stream == stdout);
    if (trace_stdout) {
        fprintf(stderr, "[TRACE stdout] write call: newline=%d args=%d\n", newline ? 1 : 0, print_arg_count);
    }
    // Held from the colour prefix through the newline, the colour reset and
    // the file flush: every byte this call writes lands as one unit.
#if defined(_WIN32) && !defined(__CYGWIN__)
    _lock_file(output_stream);
#else
    flockfile(output_stream);
    pthread_cleanup_push(vmWriteUnlockStream, output_stream);
#endif
    bool color_was_applied = false;
    const bool to_screen = output_stream == stdout;
    char* shown_text = NULL;
    size_t shown_length = 0;
    FILE* shown = to_screen ? crtTextOpen(&shown_text, &shown_length) : NULL;
    if (to_screen && !vmShouldBypassTerminalControl()) {
        takeTextAttr(vm);
        color_was_applied = !shown && applyCurrentTextAttributes(output_stream);
    }
    if (shown) output_stream = shown;

    Value prev = makeVoid();
    bool has_prev = false;
    for (int i = start_index; i < arg_count; i++) {
        Value val = args[i];
        if (binary_file) {
            int write_error = 0;
            const Value* recVal = &val;
            if (VALUE_TYPE(*recVal) == TYPE_POINTER && AS_POINTER(*recVal)) recVal = (const Value*)AS_POINTER(*recVal);
            bool wrote = binary_element_type == TYPE_STRING
                ? typedWriteString(output_stream, recVal, (int)binary_element_size, &write_error)
                : binary_element_type == TYPE_ARRAY
                ? typedWriteFixed(output_stream, recVal, (Value*)file_value, &write_error)
                : binary_element_type == TYPE_RECORD
                ? (VALUE_TYPE(*recVal) == TYPE_RECORD && typedWriteRecord(output_stream, recVal, &write_error))
                : writeBinaryElement(output_stream, &val, binary_element_type, binary_element_size, &write_error);
            if (!wrote) {
                last_io_error = write_error != 0 ? write_error : 1;
                break;
            }
            if (trace_stdout) {
                vmTraceDescribeValue(&val);
            }
            prev = val;
            has_prev = true;
            continue;
        }
        if (!suppress_spacing && has_prev && writeSeparates(&prev, &val)) {
            fputc(' ', output_stream);
        }
        if (trace_stdout) {
            vmTraceDescribeValue(&val);
        }
        if (frontendIsPascal() && VALUE_TYPE(val) == TYPE_POINTER && AS_POINTER(val) &&
            pascalValueIsPChar(&val)) {
            /* Write(p) of a PChar: its characters up to the #0. */
            char* text = pascalPCharToCString(vm, &val);
            if (text) writePascalText(output_stream, text, strlen(text));
            free(text);
        } else if (frontendIsPascal() && VALUE_TYPE(val) == TYPE_POINTER && AS_POINTER(val) &&
                   (isRealType(VALUE_TYPE(*(Value*)AS_POINTER(val))) ||
                    (IS_INTLIKE(*(Value*)AS_POINTER(val)) &&
                     VALUE_TYPE(*(Value*)AS_POINTER(val)) != TYPE_CHAR))) {
            /* A PChar is text only over a string or an array of Char:
             * Write(PChar(@q)) of a QWord, which Free Pascal prints as the
             * number's bytes, printed POINTER(...) here. */
            runtimeError(vm, "Write of a pointer to a number: a PChar is text only over a string or an array of Char (PChar(@x) of a number has no characters here).");
            last_io_error = 1;
            break;
        } else if (suppress_spacing_flag && VALUE_TYPE(val) == TYPE_BOOLEAN) {
            fputs(VAL_INT(val) ? "1" : "0", output_stream);
        } else if (VALUE_TYPE(val) == TYPE_STRING) {
            const char *text = AS_STRING(val) ? AS_STRING(val) : "";
            writePascalText(output_stream, text, strlen(text));
        } else if (VALUE_TYPE(val) == TYPE_CHAR && AS_CHAR(val) >= 0x80 && AS_CHAR(val) <= 0xFF &&
                   pascalStreamTakesRawBytes(output_stream)) {
            fputc(AS_CHAR(val), output_stream);   /* the byte itself */
        } else if (VALUE_TYPE(val) == TYPE_CHAR) {
            char utf8[5];
            size_t utf8_len = encodePascalCharUtf8(AS_CHAR(val), utf8);
            fwrite(utf8, 1, utf8_len, output_stream);
        } else if (VALUE_TYPE(val) == TYPE_ARRAY && frontendIsPascal() &&
                   ARRAY_DIMENSIONS(val) == 1 && ARRAY_ELEMENT_TYPE(val) == TYPE_CHAR &&
                   !ARRAY_IS_PACKED(val)) {
            /* An array of Char is its text; one that starts at 0 ends at the
             * first #0, as in Free Pascal. */
            const ArrayObj *chars = PSCAL_VALUE_PTR(val, ArrayObj);
            int low = chars->lower_bounds ? chars->lower_bounds[0] : chars->lower_bound;
            int high = chars->upper_bounds ? chars->upper_bounds[0] : chars->upper_bound;
            for (int c = 0; c <= high - low; c++) {
                int code = AS_CHAR(AS_ARRAY(val)[c]);
                if (code == 0 && low == 0) break;
                if (code >= 0x80 && code <= 0xFF && pascalStreamTakesRawBytes(output_stream)) {
                    fputc(code, output_stream);
                    continue;
                }
                char utf8[5];
                size_t utf8_len = encodePascalCharUtf8(code, utf8);
                fwrite(utf8, 1, utf8_len, output_stream);
            }
        } else if (!to_screen && (VALUE_TYPE(val) == TYPE_RECORD || VALUE_TYPE(val) == TYPE_ARRAY)) {
            if (!writeStructuredValue(output_stream, &val)) {
                runtimeError(vm, "Cannot write structured value to file.");
                last_io_error = 1;
                break;
            }
        } else {
            printValueToStream(val, output_stream);
        }
        prev = val;
        has_prev = true;
    }

    if (newline && !binary_file) {
        fprintf(output_stream, "\n");
        if (output_stream == stdout) windowLineBegins(output_stream);
    }

    if (shown) {
        crtTextClose(shown, &shown_text, &shown_length, true);
        output_stream = stdout;
    }
    if (color_was_applied) {
        resetTextAttributes(output_stream);
    }

    /* A terminal sees each Write when it is made, as Free Pascal's Output does. stdout is
     * fully buffered on a terminal so that a screen drawn with GotoXY and Write goes out in a
     * few writes rather than one per escape sequence, and a program that wrote and then
     * computed or waited showed nothing until it read input or ended; Rea's and Aether's
     * print waited for a newline. A pipe or a file keeps its buffer, as fpc's does. A file
     * opened by name keeps its buffer too, as fpc's text and typed files do: its bytes are
     * written when the buffer fills, at Flush or Close, and when the program ends. */
    if (output_stream == stdout ? vmStdoutFlushEachWrite() : !vmWriteFileKeepsBuffer(file_value, output_stream)) {
        fflush(output_stream);
    }
#if defined(_WIN32) && !defined(__CYGWIN__)
    _unlock_file(output_stream);
#else
    pthread_cleanup_pop(1);
#endif

    return makeVoid();
}


/* Free Pascal's text for an I/O error number (EInOutError's message). */
static const char* pascalIoErrorText(int code) {
    switch (code) {
        case 2: return "File not found";
        case 3: return "Path not found";
        case 4: return "Too many open files";
        case 5: return "Access denied";
        case 6: return "Invalid file handle";
        case 12: return "Invalid file access code";
        case 15: return "Invalid drive number";
        case 16: return "Cannot remove current directory";
        case 17: return "Cannot rename across drives";
        case 100: return "Disk read error";
        case 101: return "Disk write error";
        case 102: return "File not assigned";
        case 103: return "File not open";
        case 104: return "File not open for input";
        case 105: return "File not open for output";
        case 106: return "Invalid input";
        default: return NULL;
    }
}

/* {$I+}'s check after an I/O routine (the compiler emits it): an error the
 * routine left in IOResult ends the program with its number as the exit
 * status, or raises EInOutError in a try. IOResult is 0 afterwards. */
Value vmBuiltinPascalIoCheck(VM* vm, int arg_count, Value* args) {
    (void)arg_count; (void)args;
    int code = last_io_error;
    if (code == 0) return makeVoid();
    last_io_error = 0;
    if (vmFailedAtItsEnd(vm)) return makeVoid();
    char unknown[48];
    const char* text = pascalIoErrorText(code);
    if (!text) {
        snprintf(unknown, sizeof(unknown), "I/O error %d", code);
        text = unknown;
    }
    if (vmPascalRaiseRuntime(vm, "EInOutError", text, true)) return makeVoid();
    fflush(stdout);
    char place[PATH_MAX];
    fprintf(stderr, "Runtime error %d (%s): %s\n", code, pascalPlace(vm, place, sizeof(place)), text);
    pascalEndProgram(vm, code & 0xFF);
    return makeVoid();
}

Value vmBuiltinIoresult(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) { runtimeError(vm, "IOResult requires 0 arguments."); return makeInt(0); }
    int err = last_io_error;
    last_io_error = 0;
    return makeInt(err);
}

// --- VM BUILT-IN IMPLEMENTATIONS: RANDOM ---

Value vmBuiltinRandomize(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) { runtimeError(vm, "Randomize requires 0 arguments."); return makeVoid(); }
    unsigned int base = randEntropy();
    atomic_store(&gRandBaseSeed, base);
    /* Reseed the caller right away, mixed with its own thread index, so two
     * par branches that each call Randomize() still diverge even though they
     * read the same base. */
    rand_seed = randMixSeed(base, randThreadIndex());
    rand_seed_ready = 1;
    return makeVoid();
}

/* One draw in [0, PSCAL_RAND_MAX]. This is the Park-Miller "minimal standard"
 * generator macOS's rand_r uses (FreeBSD's do_rand on a 64-bit context), so
 * a run without Randomize prints what it printed on macOS on every host.
 * libc rand_r differs (glibc's is another generator, and Windows' RAND_MAX
 * is 32767), so an unseeded program printed different numbers on Linux. */
#define PSCAL_RAND_MAX 0x7fffffff
static unsigned int pscalRandDraw(unsigned int *ctx) {
    int64_t v = (int64_t)*ctx;
    if (v == 0) {
        v = 123459876;
    }
    int64_t hi = v / 127773;
    int64_t lo = v % 127773;
    int64_t x = 16807 * lo - 2836 * hi;
    if (x < 0) {
        x += 0x7fffffff;
    }
    *ctx = (unsigned int)x;
    return (unsigned int)(x % ((int64_t)PSCAL_RAND_MAX + 1));
}

/* A uniformly distributed integer in [0, n), n >= 1. One draw covers
 * RAND_MAX + 1 values; draws from the incomplete block at its top are
 * rejected, so every result is equally likely (plain `% n` favoured the low
 * values). For the usual small n that rejection almost never happens, so a
 * run without Randomize still reproduces the numbers it always did. An n
 * beyond one draw's range takes 64 bits from several draws (Random(n) could
 * never return 2^31 or more). */
static unsigned long long randUniformBelow(unsigned long long n) {
    const unsigned long long draw_range = (unsigned long long)PSCAL_RAND_MAX + 1ULL;
    if (n <= draw_range) {
        unsigned long long limit = draw_range - (draw_range % n);
        for (;;) {
            unsigned long long r = (unsigned long long)pscalRandDraw(&rand_seed);
            if (r < limit) {
                return r % n;
            }
        }
    }
    int bits_per_draw = 0;
    for (unsigned long long m = (unsigned long long)PSCAL_RAND_MAX; m; m >>= 1) {
        bits_per_draw++;
    }
    // 2^64 mod n: draws below it belong to the incomplete top block.
    unsigned long long threshold = (0ULL - n) % n;
    for (;;) {
        unsigned long long r = 0;
        for (int bits = 0; bits < 64; bits += bits_per_draw) {
            r = (r << bits_per_draw) | (unsigned long long)pscalRandDraw(&rand_seed);
        }
        if (r >= threshold) {
            return r % n;
        }
    }
}

Value vmBuiltinRandom(VM* vm, int arg_count, Value* args) {
    if (arg_count == 0) {
        randEnsureSeeded();
        return makeReal((double)pscalRandDraw(&rand_seed) / ((double)PSCAL_RAND_MAX + 1.0));
    }
    if (arg_count == 1 && IS_INTLIKE(args[0])) {
        long long n = AS_INTEGER(args[0]);
        /* Free Pascal: Random(0) is 0 and Random(n), n < 0, is -Random(-n). */
        if (n == 0 && frontendIsPascal()) return pscalIntResultNarrow(0);
        if (n < 0 && frontendIsPascal()) {
            randEnsureSeeded();
            return pscalIntResultNarrow(-(long long)randUniformBelow((unsigned long long)(-n)));
        }
        if (n <= 0) { runtimeError(vm, "Random argument must be > 0."); return makeInt(0); }
        randEnsureSeeded();
        return pscalIntResultNarrow((long long)randUniformBelow((unsigned long long)n));
    }
    runtimeError(vm, "Random requires 0 arguments, or 1 integer argument.");
    return makeVoid();
}

// --- VM BUILT-IN IMPLEMENTATIONS: DOS/OS ---

Value vmBuiltinDosGetenv(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "dosGetenv expects 1 string argument.");
        return makeString("");
    }
    const char* val = getenv(AS_STRING(args[0]));
    if (!val) val = "";
    return makeString(val);
}

// Expose getenv without the DOS_ prefix for portability
Value vmBuiltinGetenv(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "getenv expects 1 string argument.");
        return makeString("");
    }
    const char* val = getenv(AS_STRING(args[0]));
    if (!val) val = "";
    return makeString(val);
}

Value vmBuiltinGetenvint(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || !vmArgIsText(&args[0]) ||
        !IS_INTLIKE(args[1])) {
        runtimeError(vm, "getEnvInt expects (string, integer).");
        return makeInt(0);
    }
    const char* name = AS_STRING(args[0]);
    long long defVal = AS_INTEGER(args[1]);
    const char* val = getenv(name);
    if (!val || *val == '\0') return pscalIntResultLike1(args[1], defVal);
    char* endptr;
    long long parsed = strtoll(val, &endptr, 10);
    if (endptr == val || *endptr != '\0') return pscalIntResultLike1(args[1], defVal);
    return pscalIntResultLike1(args[1], parsed);
}

/* Val's scanners return Pascal's Code: 0 on success, otherwise the 1-based
 * position of the first character that cannot belong to the number (one past
 * the end when the text stops early, so "" is an error at 1 and "-" at 2).
 * Leading blanks and tabs are skipped; anything after the number, trailing
 * blanks included, is an error. The syntax is checked here rather than read
 * off strtoll/strtod's errno and endptr: those differ between libcs (glibc
 * reports "" as a successful 0 where Apple's strtoll sets EINVAL), and Val's
 * result must not depend on the platform. */
static size_t valSkipBlanks(const char* s) {
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    return i;
}

/* A number with Free Pascal's base prefix after the sign: $ or 0x or x (hex),
 * & (octal), % (binary). *magnitude may use all 64 bits: Val fits it to the
 * variable's unsigned range ($FFFFFFFF in a LongInt is -1). */
static long long valScanBasedInt(const char* s, size_t i, int base, bool negative,
                                 unsigned long long* magnitude_out, bool* negative_out) {
    unsigned long long magnitude = 0;
    size_t first = i;
    for (;; i++) {
        int c = (unsigned char)s[i];
        int digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else break;
        if (digit >= base) break;
        if (magnitude > (ULLONG_MAX - (unsigned long long)digit) / (unsigned long long)base) {
            return (long long)i + 1;
        }
        magnitude = magnitude * (unsigned long long)base + (unsigned long long)digit;
    }
    if (i == first || s[i] != '\0') return (long long)i + 1;
    *magnitude_out = magnitude;
    *negative_out = negative;
    return 0;
}

static long long valScanInt(const char* s, long long* out, bool* based) {
    size_t i = valSkipBlanks(s);
    bool negative = false;
    if (s[i] == '+' || s[i] == '-') {
        negative = (s[i] == '-');
        i++;
    }
    if (frontendIsPascal()) {
        int base = 0;
        size_t digits_at = i;
        if (s[i] == '$') { base = 16; digits_at = i + 1; }
        else if (s[i] == '&') { base = 8; digits_at = i + 1; }
        else if (s[i] == '%') { base = 2; digits_at = i + 1; }
        else if (s[i] == 'x' || s[i] == 'X') { base = 16; digits_at = i + 1; }
        else if (s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) { base = 16; digits_at = i + 2; }
        if (base) {
            unsigned long long magnitude = 0;
            bool neg = false;
            long long status = valScanBasedInt(s, digits_at, base, negative, &magnitude, &neg);
            if (status != 0) return status;
            /* Returned as the 64-bit pattern; vmBuiltinVal fits it. */
            *out = neg ? -(long long)magnitude : (long long)magnitude;
            if (based) *based = true;
            return 0;
        }
    }
    if (!isdigit((unsigned char)s[i])) return (long long)i + 1;
    unsigned long long limit = negative ? (unsigned long long)LLONG_MAX + 1ULL
                                        : (unsigned long long)LLONG_MAX;
    unsigned long long magnitude = 0;
    for (; isdigit((unsigned char)s[i]); i++) {
        unsigned long long digit = (unsigned long long)(s[i] - '0');
        // Overflow: the digit that takes the value out of range is the bad one.
        if (magnitude > (limit - digit) / 10) return (long long)i + 1;
        magnitude = magnitude * 10 + digit;
    }
    if (s[i] != '\0') return (long long)i + 1;
    if (!negative) *out = (long long)magnitude;
    else if (magnitude == (unsigned long long)LLONG_MAX + 1ULL) *out = LLONG_MIN;
    else *out = -(long long)magnitude;
    return 0;
}

static long long valScanReal(const char* s, double* out) {
    size_t start = valSkipBlanks(s);
    size_t i = start;
    bool negative = false;
    if (s[i] == '+' || s[i] == '-') {
        negative = (s[i] == '-');
        i++;
    }
    // inf, infinity and nan, which Val has always accepted through strtod.
    static const char* const words[] = {"infinity", "inf", "nan"};
    for (size_t w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
        size_t len = strlen(words[w]);
        if (strncasecmp(s + i, words[w], len) == 0 && s[i + len] == '\0') {
            double r = (words[w][0] == 'n' || words[w][0] == 'N') ? (double)NAN : (double)INFINITY;
            *out = negative ? -r : r;
            return 0;
        }
    }
    size_t digits = 0;
    bool point = false;
    while (isdigit((unsigned char)s[i])) { i++; digits++; }
    if (s[i] == '.') {
        point = true;
        i++;
        while (isdigit((unsigned char)s[i])) { i++; digits++; }
    }
    /* Free Pascal reads a lone "." as 0. */
    if (digits == 0 && !(point && frontendIsPascal() && s[i] == '\0')) return (long long)i + 1;
    if (s[i] == 'e' || s[i] == 'E') {
        i++;
        if (s[i] == '+' || s[i] == '-') i++;
        if (!isdigit((unsigned char)s[i])) return (long long)i + 1;
        while (isdigit((unsigned char)s[i])) i++;
    }
    if (s[i] != '\0') return (long long)i + 1;
    // The text is a well-formed decimal, so strtod reads all of it. Underflow
    // (ERANGE with a tiny or zero result) is a value, not an error; a result
    // too large for a double has no bad character, so it reports one past the end.
    double r = strtod(s + start, NULL);
    if (isinf(r)) return (long long)i + 1;
    *out = r;
    return 0;
}

// Parse string to numeric value with Turbo/Free Pascal Val semantics: on
// error Code is the bad position, and the destination is 0 in Pascal (as in
// Free Pascal) and left unchanged in the other front ends.
Value vmBuiltinVal(VM* vm, int arg_count, Value* args) {
    /* Val(S, V) without a code variable (Free Pascal): text that is not a
     * number leaves 0 in V, as with a code variable, and nothing else. */
    bool noCode = (arg_count == 2 && frontendIsPascal());
    if (arg_count != 3 && !noCode) {
        runtimeError(vm, "Val expects 3 arguments.");
        return makeVoid();
    }

    Value dstPtr = args[1];
    Value codePtr = noCode ? makeVoid() : args[2];
    if (!vmArgIsText(&args[0]) ||
        VALUE_TYPE(dstPtr) != TYPE_POINTER || (!noCode && VALUE_TYPE(codePtr) != TYPE_POINTER)) {
        runtimeError(vm, "Val expects (string, var numeric, var integer).");
        return makeVoid();
    }

    Value* dst = (Value*)AS_POINTER(dstPtr);
    Value* code = noCode ? NULL : (Value*)AS_POINTER(codePtr);
    /* Val(s, Bytes[k], code): the variable is a raw byte of a packed byte
     * array. Scan into a Byte and store it back. */
    uint8_t* rawByte = NULL;
    Value byteCell;
    if (PTR_BASE_TYPE_NODE(dstPtr) == BYTE_ARRAY_PTR_SENTINEL) {
        rawByte = (uint8_t*)AS_POINTER(dstPtr);
        byteCell = makeByte(*rawByte);
        dst = &byteCell;
    }
    const char* s = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";

    long long status;
    if (isRealType(VALUE_TYPE(*dst))) {
        // Every real type, Extended included (it used to take the integer
        // branch, where SET_INT_VALUE on a real stores nothing, and still
        // report Code 0).
        double r = 0.0;
        status = valScanReal(s, &r);
        if (status == 0) SET_REAL_VALUE(dst, r);
        /* Free Pascal leaves 0 in the variable when the text is not a number. */
        else if (frontendIsPascal()) SET_REAL_VALUE(dst, 0.0);
    } else if (IS_INTLIKE(*dst)) {
        long long n = 0;
        bool based = false;
        status = valScanInt(s, &n, &based);
        if (status == 0 && based) {
            /* A hex, octal or binary number fills the variable's bits: within
             * its unsigned range it is taken as that bit pattern. */
            long long lo;
            unsigned long long hi;
            builtinIntTypeRange(VALUE_TYPE(*dst), &lo, &hi);
            unsigned long long umax = (lo < 0) ? (hi * 2ULL + 1ULL) : hi;
            unsigned long long bits = (unsigned long long)n;
            if (n >= 0 && bits > hi && bits <= umax && lo < 0) {
                n = (long long)(bits - umax - 1ULL);   /* two's complement wrap */
            }
        }
        if (status == 0) {
            // Other front ends: the number must fit the variable. Out of
            // range is reported one past the end, the variable left
            // unchanged.
            long long lo;
            unsigned long long hi;
            builtinIntTypeRange(VALUE_TYPE(*dst), &lo, &hi);
            bool fits = (n < 0) ? (lo < 0 && n >= lo) : ((unsigned long long)n <= hi);
            if (frontendIsPascal()) {
                /* Free Pascal reads an Int64 (a QWord for an unsigned
                 * variable) and stores the variable's bits: Val('300', b, c)
                 * with a Byte b gives 44 and Code 0. A minus sign is not
                 * part of an unsigned number: Code is the position after it
                 * and the variable 0. */
                if (lo == 0 && n < 0 && !based) {
                    const char* minus = strchr(s, '-');
                    status = minus ? (long long)(minus - s) + 2 : 1;
                    SET_INT_VALUE(dst, 0);
                } else {
                    SET_INT_VALUE(dst, n);
                }
            } else if (fits) {
                SET_INT_VALUE(dst, n);
            } else {
                status = (long long)strlen(s) + 1;
            }
        } else if (frontendIsPascal()) {
            /* Free Pascal leaves 0 in the variable when the text is not a number. */
            SET_INT_VALUE(dst, 0);
        }
    } else if (VALUE_TYPE(*dst) == TYPE_ENUM && frontendIsPascal()) {
        /* Val into an enumerated variable (Free Pascal): the name of one of
         * its values, case ignored, after leading spaces. Otherwise the
         * variable takes ordinal 0 and Code is one past the longest start
         * of the text that begins some value's name. */
        EnumObj *eo = PSCAL_VALUE_PTR(*dst, EnumObj);
        AST *enum_ast = eo ? eo->enum_type_def : NULL;
        if (!enum_ast && eo && eo->enum_name) enum_ast = lookupType(eo->enum_name);
        while (enum_ast && enum_ast->type == AST_TYPE_DECL && enum_ast->left) enum_ast = enum_ast->left;
        size_t skip = 0;
        while (s[skip] == ' ' || s[skip] == '\t') skip++;
        const char *text = s + skip;
        size_t best = 0;
        int found = -1;
        for (int k = 0; enum_ast && enum_ast->type == AST_ENUM_TYPE && k < enum_ast->child_count; k++) {
            AST *m = enum_ast->children[k];
            const char *name = (m && m->token) ? m->token->value : NULL;
            if (!name) continue;
            size_t p = 0;
            while (name[p] && text[p] && tolower((unsigned char)name[p]) == tolower((unsigned char)text[p])) p++;
            if (!name[p] && !text[p]) { found = k; break; }
            if (p > best) best = p;
        }
        valueEnsureUnique(dst);
        eo = PSCAL_VALUE_PTR(*dst, EnumObj);
        if (eo) eo->ordinal = found >= 0 ? found : 0;
        status = found >= 0 ? 0 : (long long)(skip + best + 1);
    } else {
        runtimeError(vm, "Val expects a numeric variable, got %s.", varTypeToString(VALUE_TYPE(*dst)));
        return makeVoid();
    }
    if (rawByte) {
        *rawByte = (uint8_t)AS_INTEGER(byteCell);
    }
    if (noCode) {
        return makeVoid();
    }
    *code = makeInt(status);
    return makeVoid();
}

Value vmBuiltinValreal(VM* vm, int arg_count, Value* args) {
    return vmBuiltinVal(vm, arg_count, args);
}

Value vmBuiltinVMVersion(VM* vm, int arg_count, Value* args) {
    (void)vm; (void)args;
    return arg_count == 0 ? makeInt(pscal_vm_version()) : makeInt(-1);
}

Value vmBuiltinBytecodeVersion(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (arg_count != 0 || !vm || !vm->chunk) return makeInt(-1);
    return makeInt(vm->chunk->version);
}

Value vmBuiltinDosExec(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || !vmArgIsText(&args[0]) || !vmArgIsText(&args[1])) {
        runtimeError(vm, "dosExec expects 2 string arguments.");
        return makeInt(-1);
    }
    const char* path = AS_STRING(args[0]);
    const char* cmdline = AS_STRING(args[1]);

    int result = -1;
#ifdef PSCAL_TARGET_IOS
    runtimeError(vm, "dosExec is unavailable on iOS builds.");
#else
    size_t len = strlen(path) + strlen(cmdline) + 2;
    char* cmd = malloc(len);
    if (!cmd) {
        runtimeError(vm, "dosExec memory allocation failed.");
        return makeInt(-1);
    }
    snprintf(cmd, len, "%s %s", path, cmdline);

    wordexp_t p;
    // WRDE_NOCMD prevents command substitution $(...) which is a security risk.
    // This effectively blocks shell injection attacks while allowing argument parsing.
    int ret = wordexp(cmd, &p, WRDE_NOCMD);
    if (ret == 0) {
        if (p.we_wordc > 0) {
            /* What was written before the program runs comes before its output. */
            fflush(stdout);
            pid_t pid = fork();
            if (pid == 0) {
                // Child process
                execvp(p.we_wordv[0], p.we_wordv);
                // If execvp fails, exit with error
                _exit(127);
            } else if (pid > 0) {
                // Parent process
                int status;
                pid_t ended = -1;
                while (vmWaitBegin(vm)) {
                    ended = waitpid(pid, &status, 0);
                    vmWaitEnd(vm);
                    if (ended != -1 || errno != EINTR || vmCallInterrupted(vm)) {
                        break;
                    }
                }
                if (ended != -1) {
                    if (WIFEXITED(status)) {
                        result = WEXITSTATUS(status);
                    }
                    // The child may have been an interactive, job-control
                    // shell that seized the controlling terminal for its
                    // own process group and exited without giving it back
                    // (many shells never restore it). Reclaim it here so
                    // this process's own next terminal read doesn't stop
                    // or fail; a no-op if the child never touched it.
                    pscalRuntimeReclaimForegroundTerminal(STDIN_FILENO);
                }
            }
        }
        wordfree(&p);
    } else {
        // wordexp failed, likely due to bad characters (WRDE_BADCHAR) or other issues.
        // Treat as execution failure to prevent injection.
        result = -1;
    }
    free(cmd);
#endif
    return makeInt(result);
}

static int dosMkdirParents(const char *path) {
    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }
    char *tmp = strdup(path);
    if (!tmp) {
        errno = ENOMEM;
        return -1;
    }
    size_t len = strlen(tmp);
    if (len > 1 && tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }
    char *p = tmp;
    /* Skip leading slash so we don't try to mkdir("/") */
    if (*p == '/') {
        p++;
    }
    int rc = 0;
    for (; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
            rc = -1;
            break;
        }
        *p = '/';
    }
    if (rc == 0) {
        if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
            rc = -1;
        }
    }
    free(tmp);
    return rc;
}

Value vmBuiltinDosMkdir(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    bool parents = false;
    int first_path_idx = 0;
    if (arg_count <= 0) {
        runtimeError(vm, "dosMkdir expects at least one path.");
        return makeInt(EINVAL);
    }
    /* Accept optional flags like -p, ignoring others for now. */
    if (vmArgIsText(&args[0]) && AS_STRING(args[0])[0] == '-') {
        const char *opt = AS_STRING(args[0]);
        if (strcmp(opt, "-p") == 0) {
            parents = true;
        } else {
            runtimeError(vm, "dosMkdir: unsupported option '%s'", opt);
            return makeInt(EINVAL);
        }
        first_path_idx = 1;
    }
    int last_err = 0;
    bool any = false;
    for (int i = first_path_idx; i < arg_count; i++) {
        if (!vmArgIsText(&args[i])) {
            runtimeError(vm, "dosMkdir: path %d is not a string", i - first_path_idx + 1);
            return makeInt(EINVAL);
        }
        const char *path = AS_STRING(args[i]);
        any = true;
        int rc = -1;
        if (parents) {
            rc = dosMkdirParents(path);
        } else {
            rc = mkdir(path, 0777);
        }
        /* D142: Aether's mkdir of a path that is there succeeds for a
         * directory only; a file there is EEXIST (it returned 0). */
        if (rc != 0 && errno == EEXIST && frontendIsAether()) {
            struct stat existing;
            if (stat(path, &existing) != 0 || !S_ISDIR(existing.st_mode)) last_err = EEXIST;
            continue;
        }
        /* Pascal's MkDir of a directory that is there fails (5), as in
         * Free Pascal; mkdir -p's does not. */
        if (rc != 0 && (errno != EEXIST || (frontendIsPascal() && !parents))) {
            last_err = errno ? errno : EIO;
        }
    }
    if (!any) {
        runtimeError(vm, "dosMkdir expects at least one path.");
        return makeInt(EINVAL);
    }
    last_io_error = last_err ? pascalIoFromErrno(last_err) : 0; /* Pascal's MkDir reports through IOResult */
    return makeInt(last_err);
}

/* ChDir(Dir), Pascal's: the current directory becomes Dir; a failure is
 * reported through IOResult. */
Value vmBuiltinDosChdir(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count != 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "ChDir expects 1 string argument.");
        return makeVoid();
    }
    const char *path = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";
    errno = 0;
    /* ChDir('') does nothing and reports no error, as in Free Pascal. */
    int err = (path[0] == '\0' || chdir(path) == 0) ? 0 : (errno ? errno : ENOENT);
    /* A missing directory is "path not found", 3, as Free Pascal reports it. */
    bool missing = frontendIsPascal() && (err == ENOENT || err == ENOTDIR);
    last_io_error = !err ? 0 : missing ? 3 : pascalIoFromErrno(err);
    return makeVoid();
}

Value vmBuiltinDosRmdir(VM* vm, int arg_count, Value* args) {
    if (PASCAL_IO_PENDING()) return makeVoid();
    if (arg_count != 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "dosRmdir expects 1 string argument.");
        return makeInt(errno);
    }
    int rc = rmdir(AS_STRING(args[0]));
    int err = rc == 0 ? 0 : (errno ? errno : EIO);
    last_io_error = err ? pascalIoFromErrno(err) : 0; /* Pascal's RmDir reports through IOResult */
    return makeInt(err);
}

Value vmBuiltinDosFindfirst(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "dosFindfirst expects 1 string argument.");
        return makeString("");
    }
    if (dos_dir) { closedir(dos_dir); dos_dir = NULL; }
    dos_dir = opendir(AS_STRING(args[0]));
    if (!dos_dir) return makeString("");
    struct dirent* ent;
    while ((ent = readdir(dos_dir)) != NULL) {
        if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
            return makeString(ent->d_name);
        }
    }
    closedir(dos_dir); dos_dir = NULL;
    return makeString("");
}

Value vmBuiltinDosFindnext(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "dosFindnext expects 0 arguments.");
        return makeString("");
    }
    if (!dos_dir) return makeString("");
    struct dirent* ent;
    while ((ent = readdir(dos_dir)) != NULL) {
        if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
            return makeString(ent->d_name);
        }
    }
    closedir(dos_dir); dos_dir = NULL;
    return makeString("");
}

/* ---- FindFirst with a search record: the units SysUtils and Dos hold the rest ---- */

/* Free Pascal's FNMatch: '*' stands for any number of characters, '?' for one. */
static bool pascalNameFits(const char *pattern, const char *name) {
    const char *star = NULL, *from = NULL;
    while (*name) {
        if (*pattern == '*') {
            star = ++pattern;
            from = name;
        } else if (*pattern == *name || *pattern == '?') {
            pattern++;
            name++;
        } else if (star) {
            pattern = star;
            name = ++from;
        } else {
            return false;
        }
    }
    while (*pattern == '*') pattern++;
    return !*pattern;
}

/* __pas_find_names(folder, pattern): the names that fit, each with a '/' behind it, which no name has in it. */
Value vmBuiltinPascalFindNames(VM *vm, int arg_count, Value *args) {
    if (arg_count != 2 || !vmArgIsText(&args[0]) || !vmArgIsText(&args[1])) {
        runtimeError(vm, "__pas_find_names expects a folder and a pattern.");
        return makeString("");
    }
    DIR *folder = opendir(AS_STRING(args[0]) ? AS_STRING(args[0]) : "");
    if (!folder) return makeString("");
    size_t length = 0, room = 256;
    char *names = malloc(room);
    for (struct dirent *entry; names && (entry = readdir(folder)) != NULL;) {
        if (!pascalNameFits(AS_STRING(args[1]) ? AS_STRING(args[1]) : "", entry->d_name)) continue;
        const size_t n = strlen(entry->d_name);
        if (length + n + 1 > room) {
            char *grown = realloc(names, room = 2 * room + n);
            if (!grown) break;
            names = grown;
        }
        memcpy(names + length, entry->d_name, n);
        names[length + n] = '/';
        length += n + 1;
    }
    closedir(folder);
    Value out = names ? makeStringLen(names, length) : makeString("");
    free(names);
    return out;
}

/* __pas_file_info(path, link, which): the file's size (0), time (1) or mode (2), -1 if there is none. With `link` a
 * symbolic link itself, else what it leads to. */
Value vmBuiltinPascalFileInfo(VM *vm, int arg_count, Value *args) {
    if (arg_count != 3 || !vmArgIsText(&args[0]) || VALUE_TYPE(args[1]) != TYPE_BOOLEAN || !IS_INTLIKE(args[2])) {
        runtimeError(vm, "__pas_file_info expects a path, a Boolean and a number.");
        return makeInt64(-1);
    }
    struct stat info;
    const char *path = AS_STRING(args[0]) ? AS_STRING(args[0]) : "";
    if ((AS_BOOLEAN(args[1]) ? lstat(path, &info) : stat(path, &info)) != 0) return makeInt64(-1);
    const long long which = AS_INTEGER(args[2]);
    return makeInt64(which == 0 ? (long long)info.st_size : which == 1 ? (long long)info.st_mtime : (long long)info.st_mode);
}

/* __pas_local_seconds(t): the time t of Unix as the seconds a clock on the wall here would have counted. */
Value vmBuiltinPascalLocalSeconds(VM *vm, int arg_count, Value *args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "__pas_local_seconds expects a number.");
        return makeInt64(0);
    }
    const time_t t = (time_t)AS_INTEGER(args[0]);
    struct tm here;
    return makeInt64((long long)t + (localtime_r(&t, &here) ? (long long)here.tm_gmtoff : 0));
}

static void dosStoreTimeField(Value* arg, long long value);

Value vmBuiltinDosGetfattr(VM* vm, int arg_count, Value* args) {
    /* Dos' GetFAttr(F, Attr): F a file variable with a name assigned, Attr
     * a Word that gets the attributes (0 for a name that is not there, as
     * Free Pascal gives). */
    if (arg_count == 2 && VALUE_TYPE(args[0]) == TYPE_POINTER && VALUE_TYPE(args[1]) == TYPE_POINTER) {
        Value* f = (Value*)AS_POINTER(args[0]);
        int attr = 0;
        if (f && VALUE_TYPE(*f) == TYPE_FILE && FILE_FILENAME(*f) && FILE_FILENAME(*f)[0]) {
            struct stat st;
            if (stat(FILE_FILENAME(*f), &st) == 0) {
                /* Free Pascal's Unix rules: Directory, ReadOnly when it
                 * cannot be written, Hidden for a name starting with a dot
                 * (no Archive bit). */
                const char *base = strrchr(FILE_FILENAME(*f), '/');
                base = base ? base + 1 : FILE_FILENAME(*f);
                attr = S_ISDIR(st.st_mode) ? 16 : 0;
                if (access(FILE_FILENAME(*f), W_OK) != 0) attr |= 1;
                if (base[0] == '.' && strcmp(base, ".") != 0 && strcmp(base, "..") != 0) attr |= 2;
            }
        } else if (!f || VALUE_TYPE(*f) != TYPE_FILE) {
            runtimeError(vm, "GetFAttr expects a file variable and a Word variable.");
            return makeVoid();
        }
        dosStoreTimeField(&args[1], attr);
        return makeVoid();
    }
    if (arg_count != 1 || !vmArgIsText(&args[0])) {
        runtimeError(vm, "dosGetfattr expects 1 string argument.");
        return makeInt(0);
    }
    struct stat st;
    if (stat(AS_STRING(args[0]), &st) != 0) {
        return makeInt(0);
    }
    int attr = 0;
    if (S_ISDIR(st.st_mode)) attr |= 16;
    if (!(st.st_mode & S_IWUSR)) attr |= 1;
    return makeInt(attr);
}

/* Store a date/time component into a VAR argument. An integer variable keeps
 * its own type: retyping each one to Word first (SET_VALUE_TYPE) dropped an
 * Int64's heap box without freeing it and changed the variable's type. */
static void dosStoreTimeField(Value* arg, long long value) {
    Value* dst = (VALUE_TYPE(*arg) == TYPE_POINTER) ? (Value*)AS_POINTER(*arg) : NULL;
    if (!dst) {
        return;
    }
    if (!IS_INTLIKE(*dst)) {
        freeValue(dst);
        SET_VALUE_TYPE(dst, TYPE_WORD);
    }
    SET_INT_VALUE(dst, value);
}

Value vmBuiltinDosGetdate(VM* vm, int arg_count, Value* args) {
    if (arg_count != 4) {
        runtimeError(vm, "dosGetdate expects 4 var arguments.");
        return makeVoid();
    }
    time_t t = time(NULL);
    struct tm tm_info;
#if defined(_WIN32) && !defined(__CYGWIN__)
    localtime_s(&tm_info, &t);
#else
    if (!localtime_r(&t, &tm_info)) {
        struct tm *tmp = localtime(&t);
        if (tmp) tm_info = *tmp; else memset(&tm_info, 0, sizeof(tm_info));
    }
#endif
    dosStoreTimeField(&args[0], tm_info.tm_year + 1900);
    dosStoreTimeField(&args[1], tm_info.tm_mon + 1);
    dosStoreTimeField(&args[2], tm_info.tm_mday);
    dosStoreTimeField(&args[3], tm_info.tm_wday);
    return makeVoid();
}

Value vmBuiltinDosGettime(VM* vm, int arg_count, Value* args) {
    if (arg_count != 4) {
        runtimeError(vm, "dosGettime expects 4 var arguments.");
        return makeVoid();
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm_info;
#if defined(_WIN32) && !defined(__CYGWIN__)
    localtime_s(&tm_info, &tv.tv_sec);
#else
    if (!localtime_r(&tv.tv_sec, &tm_info)) {
        struct tm *tmp = localtime(&tv.tv_sec);
        if (tmp) tm_info = *tmp; else memset(&tm_info, 0, sizeof(tm_info));
    }
#endif
    dosStoreTimeField(&args[0], tm_info.tm_hour);
    dosStoreTimeField(&args[1], tm_info.tm_min);
    dosStoreTimeField(&args[2], tm_info.tm_sec);
    dosStoreTimeField(&args[3], (long long)(tv.tv_usec / 10000));
    return makeVoid();
}

Value vmBuiltinScreencols(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "ScreenCols expects 0 arguments.");
        return makeInt(80);
    }
    int rows, cols;
    if (getTerminalSize(&rows, &cols) == 0) {
        return makeInt(cols);
    }
    return makeInt(80); // Default on error
}

Value vmBuiltinScreenrows(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "ScreenRows expects 0 arguments.");
        return makeInt(24);
    }
    int rows, cols;
    if (getTerminalSize(&rows, &cols) == 0) {
        return makeInt(rows);
    }
    return makeInt(24); // Default on error
}

// --- VM-NATIVE MEMORY STREAM FUNCTIONS ---
Value vmBuiltinMstreamcreate(VM* vm, int arg_count, Value* args) {
    if (arg_count != 0) {
        runtimeError(vm, "MStreamCreate expects no arguments.");
        return makeVoid();
    }
    MStream *ms = createMStream();
    if (!ms) {
        runtimeError(vm, "Memory allocation error for MStream structure in MStreamCreate.");
        return makeVoid();
    }
    return makeMStream(ms);
}

Value vmBuiltinMstreamloadfromfile(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) {
        runtimeError(vm, "MStreamLoadFromFile expects 2 arguments (MStreamVar, Filename).");
        return makeBoolean(0);
    }

    // Argument 0 is pointer to the Value holding the MStream*
    if (VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "MStreamLoadFromFile: First argument must be a VAR MStream.");
        return makeBoolean(0);
    }
    Value* ms_value_ptr = (Value*)AS_POINTER(args[0]);
    if (!ms_value_ptr || VALUE_TYPE(*ms_value_ptr) != TYPE_MEMORYSTREAM) {
        runtimeError(vm, "MStreamLoadFromFile: First argument is not a valid MStream variable.");
        return makeBoolean(0);
    }
    MStream* ms = AS_MSTREAM(*ms_value_ptr);
    if (!ms) {
        runtimeError(vm, "MStreamLoadFromFile: MStream variable not initialized.");
        return makeBoolean(0);
    }

    // Argument 1 is the filename string
    if (!vmArgIsText(&args[1]) || AS_STRING(args[1]) == NULL) {
        runtimeError(vm, "MStreamLoadFromFile: Second argument must be a string filename.");
        return makeBoolean(0); // No need to free args[1] here, vm stack manages
    }
    const char* filename = AS_STRING(args[1]);

    FILE* f = vmOpenFile(vm, filename, "rb");
    if (!f) {
        runtimeError(vm, "MStreamLoadFromFile: Cannot open file '%s' for reading.", filename);
        return makeBoolean(0);
    }

    // Read to end of file rather than trusting ftell for the size: on a pipe
    // or FIFO (MStreamLoadFromFile(ms, '/dev/stdin')) ftell is -1, which made
    // this malloc(0) and then fread SIZE_MAX bytes into it. The file size,
    // when there is one, only sizes the first allocation. MStream sizes are
    // ints, so a file of 2 GiB or more is refused instead of truncated.
    size_t capacity = 64 * 1024;
    if (fseeko(f, 0, SEEK_END) == 0) {
        off_t end = ftello(f);
        if (end > 0 && end < (off_t)INT_MAX) {
            capacity = (size_t)end + 1;
        }
        if (fseeko(f, 0, SEEK_SET) != 0) {
            clearerr(f);
        }
    } else {
        clearerr(f);
    }
    unsigned char* buffer = malloc(capacity);
    size_t size = 0;
    bool too_large = false;
    while (buffer) {
        if (size + 1 >= capacity) {
            if (capacity >= (size_t)INT_MAX) {
                too_large = true;
                break;
            }
            size_t new_capacity = capacity * 2;
            if (new_capacity > (size_t)INT_MAX) new_capacity = (size_t)INT_MAX;
            unsigned char* grown = realloc(buffer, new_capacity);
            if (!grown) {
                free(buffer);
                buffer = NULL;
                break;
            }
            buffer = grown;
            capacity = new_capacity;
        }
        size_t n = vmReadFile(vm, buffer + size, 1, capacity - size - 1, f);
        size += n;
        if (n == 0 || feof(f)) {
            break;
        }
        if (size + 1 >= capacity) {
            // Filled exactly: check for end of file before growing.
            int c = vmReadChar(vm, f);
            if (c == EOF) {
                break;
            }
            ungetc(c, f);
        }
    }
    if (!buffer) {
        fclose(f);
        runtimeError(vm, "MStreamLoadFromFile: Memory allocation error for file buffer.");
        return makeBoolean(0);
    }
    if (too_large || ferror(f)) {
        if (too_large) {
            fprintf(stderr, "MStreamLoadFromFile: file is too large (2 GiB or more).\n");
        } else if (!vmFailedAtItsEnd(vm)) {
            fprintf(stderr, "MStreamLoadFromFile: short read or read error.\n");
        }
        free(buffer);
        fclose(f);
        return makeBoolean(0);
    }
    buffer[size] = '\0'; // Null-terminate the buffer
    fclose(f);

    // Free existing buffer in MStream if any
    if (ms->buffer) free(ms->buffer);

    ms->buffer = buffer;
    ms->size = (int)size;
    ms->capacity = (int)capacity;

    return makeBoolean(1);
}

Value vmBuiltinMstreamsavetofile(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) {
        runtimeError(vm, "MStreamSaveToFile expects 2 arguments (MStreamVar, Filename).");
        return makeVoid();
    }

    // Argument 0 is pointer to the Value holding the MStream*
    if (VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "MStreamSaveToFile: First argument must be a VAR MStream.");
        return makeVoid();
    }
    Value* ms_value_ptr = (Value*)AS_POINTER(args[0]);
    if (!ms_value_ptr || VALUE_TYPE(*ms_value_ptr) != TYPE_MEMORYSTREAM) {
        runtimeError(vm, "MStreamSaveToFile: First argument is not a valid MStream variable.");
        return makeVoid();
    }
    MStream* ms = AS_MSTREAM(*ms_value_ptr);
    if (!ms && frontendIsAether()) {
        runtimeError(vm, "[AETH-RUNTIME-MSTREAM-FREED] mstream_save: this MStream has no stream: it was "
                         "freed by mstream_free, or never made with mstream_new().\n"
                         "hint: free a stream once, after its last use.");
        return makeVoid();
    }
    if (!ms) {
        runtimeError(vm, "MStreamSaveToFile: MStream variable not initialized.");
        return makeVoid();
    }

    // Argument 1 is the filename string
    if (!vmArgIsText(&args[1]) || AS_STRING(args[1]) == NULL) {
        runtimeError(vm, "MStreamSaveToFile: Second argument must be a string filename.");
        return makeVoid();
    }
    const char* filename = AS_STRING(args[1]);

    FILE* f = vmOpenFile(vm, filename, "wb");
    if (!f) {
        runtimeError(vm, "MStreamSaveToFile: Cannot open file '%s' for writing.", filename);
        return makeVoid();
    }

    if (ms->buffer && ms->size > 0) {
        fwrite(ms->buffer, 1, ms->size, f);
    }
    fclose(f);

    return makeVoid();
}

Value vmBuiltinMstreamfree(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "MStreamFree expects 1 argument (MStreamVar).");
        return makeVoid();
    }

    // Argument 0 is pointer to the Value holding the MStream*
    if (VALUE_TYPE(args[0]) != TYPE_POINTER) {
        runtimeError(vm, "MStreamFree: First argument must be a VAR MStream.");
        return makeVoid();
    }
    Value* ms_value_ptr = (Value*)AS_POINTER(args[0]);
    if (!ms_value_ptr || VALUE_TYPE(*ms_value_ptr) != TYPE_MEMORYSTREAM) {
        runtimeError(vm, "MStreamFree: First argument is not a valid MStream variable.");
        return makeVoid();
    }
    MStream* ms = AS_MSTREAM(*ms_value_ptr);

    if (ms) { // Only free if MStream struct itself exists
        releaseMStream(ms);
        // VM 2.0 Phase 4i checkpoint 3d: mstream IS bits now -- this call
        // both clears the pointer and updates the tag, replacing the old
        // "AS_MSTREAM(*ms_value_ptr) = NULL;" raw union write.
        pscalValueSetHeapPtrBits(ms_value_ptr, NULL);
    }
    // If ms was NULL, it's a no-op, which is fine.

    return makeVoid();
}

Value vmBuiltinMstreambuffer(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "MStreamBuffer expects 1 argument (MStream).");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) == TYPE_MEMORYSTREAM && AS_MSTREAM(args[0]) == NULL && frontendIsAether()) {
        runtimeError(vm, "[AETH-RUNTIME-MSTREAM-FREED] mstream_text: this MStream has no stream: it was "
                         "freed by mstream_free, or never made with mstream_new().\n"
                         "hint: free a stream once, after its last use.");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) != TYPE_MEMORYSTREAM || AS_MSTREAM(args[0]) == NULL) {
        runtimeError(vm, "MStreamBuffer: Argument is not a valid MStream.");
        return makeVoid();
    }
    MStream* mstream = AS_MSTREAM(args[0]);
    const char* buffer_content = mstream->buffer ? (char*)mstream->buffer : "";
    /* A Text cannot hold a NUL byte, and the buffer was read as a C string:
     * mstream_text of `a b NUL c d` was "ab" while mstream_length said 5, with
     * no message (a model tester, 2026-12-01). Under Aether that is a stop
     * naming the byte, not a silent cut. */
    if (frontendIsAether() && mstream->buffer && mstream->size > 0) {
        const void* nul = memchr(mstream->buffer, 0, (size_t)mstream->size);
        if (nul) {
            long offset = (long)((const unsigned char*)nul - (const unsigned char*)mstream->buffer);
            runtimeError(vm,
                         "[AETH-RUNTIME-MSTREAM-NUL] mstream_text: the stream holds a NUL byte at "
                         "offset %ld of %d, and a Text cannot hold one.\n"
                         "hint: the bytes before it are mstream_text of a stream holding only "
                         "them; binary data stays in the MStream (mstream_save writes it whole).",
                         offset, mstream->size);
            return makeString("");
        }
    }
    return makeString(buffer_content);
}

Value vmBuiltinMstreamFromString(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "MStreamFromString expects 1 argument (string).");
        return makeMStream(NULL);
    }

    if (!vmArgIsText(&args[0]) && !builtinValueIsStringLike(&args[0])) {
        runtimeError(vm, "MStreamFromString requires a string argument.");
        return makeMStream(NULL);
    }

    const char* payload = builtinValueToCString(&args[0]);
    if (!payload) {
        payload = "";
    }

    size_t len = strlen(payload);
    size_t capacity = len + 1;

    MStream* ms = createMStream();
    if (!ms) {
        runtimeError(vm, "MStreamFromString failed to allocate stream.");
        return makeMStream(NULL);
    }

    if (capacity > 0) {
        unsigned char* buffer = (unsigned char*)malloc(capacity);
        if (!buffer) {
            releaseMStream(ms);
            runtimeError(vm, "MStreamFromString failed to allocate buffer.");
            return makeMStream(NULL);
        }
        if (len > 0) {
            memcpy(buffer, payload, len);
        }
        buffer[len] = '\0';
        ms->buffer = buffer;
        ms->capacity = (int)capacity;
        ms->size = (int)len;
    }

    return makeMStream(ms);
}

Value vmBuiltinMstreamAppendByte(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2) {
        runtimeError(vm, "MStreamAppendByte expects (mstream, byte).");
        return makeVoid();
    }
    if (VALUE_TYPE(args[0]) != TYPE_MEMORYSTREAM || AS_MSTREAM(args[0]) == NULL) {
        runtimeError(vm, "MStreamAppendByte: first argument must be a valid mstream.");
        return makeVoid();
    }
    int byte = 0;
    if (!IS_INTLIKE(args[1])) {
        runtimeError(vm, "MStreamAppendByte: second argument must be an integer.");
        return makeVoid();
    }
    byte = AS_INTEGER(args[1]) & 0xFF;

    MStream* ms = AS_MSTREAM(args[0]);
    /* Ensure capacity */
    if (ms->capacity < ms->size + 2) { /* +1 for new byte, +1 for terminator */
        int newcap = (ms->capacity > 0) ? ms->capacity * 2 : 64;
        if (newcap < ms->size + 2) newcap = ms->size + 2;
        unsigned char* newbuf = realloc(ms->buffer, (size_t)newcap);
        if (!newbuf) {
            runtimeError(vm, "MStreamAppendByte: out of memory.");
            return makeVoid();
        }
        ms->buffer = newbuf;
        ms->capacity = newcap;
    }
    ms->buffer[ms->size] = (unsigned char)byte;
    ms->size += 1;
    ms->buffer[ms->size] = '\0'; /* maintain convenience NUL */
    return makeVoid();
}

Value vmBuiltinReal(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Real() expects 1 argument.");
        return makeReal(0.0);
    }
    Value arg = args[0];
    if (IS_INTLIKE(arg)) {
        return makeReal((double)AS_INTEGER(arg));
    }
    if (VALUE_TYPE(arg) == TYPE_CHAR) {
        return makeReal((double)AS_CHAR(arg));
    }
    if (isRealType(VALUE_TYPE(arg))) {
        return makeReal(AS_REAL(arg));
    }
    runtimeError(vm, "Real() argument must be an Integer, Ordinal, or Real type. Got %s.", varTypeToString(VALUE_TYPE(arg)));
    return makeReal(0.0);
}


Value vmBuiltinInttostr(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "IntToStr requires 1 argument."); return makeString(""); }
    Value arg = args[0];
    long long value_to_convert = 0;
    if (IS_INTLIKE(arg)) {
        value_to_convert = AS_INTEGER(arg);
    } else if (VALUE_TYPE(arg) == TYPE_CHAR) {
        value_to_convert = (long long)AS_CHAR(arg);
    } else {
        runtimeError(vm, "IntToStr requires an integer-compatible argument."); return makeString("");
    }
    char buffer[64];
    if (VALUE_TYPE(arg) == TYPE_UINT64) {
        /* A QWord above Int64's range is not negative. */
        snprintf(buffer, sizeof(buffer), "%llu", (unsigned long long)value_to_convert);
    } else {
        snprintf(buffer, sizeof(buffer), "%lld", value_to_convert);
    }
    return makeString(buffer);
}

Value vmBuiltinStr(VM* vm, int arg_count, Value* args) {
    if (arg_count != 2 || VALUE_TYPE(args[1]) != TYPE_POINTER) {
        runtimeError(vm, "Str expects (value, var string).");
        return makeVoid();
    }
    Value val = args[0];
    Value* dest = (Value*)AS_POINTER(args[1]);
    if (!dest) {
        runtimeError(vm, "Str received a nil pointer.");
        return makeVoid();
    }

    char* new_buf = NULL;
    if (isPascalStringType(VALUE_TYPE(val))) {
        const char* src = AS_STRING(val) ? AS_STRING(val) : "";
        new_buf = strdup(src);
    } else if (VALUE_TYPE(val) == TYPE_CURRENCY && frontendIsPascal()) {
        new_buf = pscalFormatFpcCurrency((int64_t)val.bits, -1, -1);
    } else if (isRealType(VALUE_TYPE(val))) {
        // The text Write gives the same real with no width (printValueToStream),
        // sized to fit: a 64-byte buffer cut Str(1e300) to its first 63 digits,
        // a number a factor 10^246 too small.
        if (frontendIsAether()) {
            char repr[64];
            pscalFormatRealRepr((double)AS_REAL(val), repr, sizeof(repr)); /* D74 */
            new_buf = strdup(repr);
        } else if (frontendIsPascal()) {
            new_buf = pscalFormatFpcRealScientific(AS_REAL(val), VALUE_TYPE(val) == TYPE_FLOAT, -1);
        } else if (VALUE_TYPE(val) == TYPE_LONG_DOUBLE) {
            new_buf = builtinAsprintf("%Lf", AS_REAL(val));
        } else {
            new_buf = builtinAsprintf("%f", (double)AS_REAL(val));
        }
    } else {
        char buffer[64];
        switch (VALUE_TYPE(val)) {
            case TYPE_CHAR:
                snprintf(buffer, sizeof(buffer), "%c", AS_CHAR(val));
                break;
            case TYPE_WIDECHAR: {
                char utf8[5];
                encodeUtf8Codepoint((uint32_t)AS_CHAR(val), utf8);
                snprintf(buffer, sizeof(buffer), "%s", utf8);
                break;
            }
            case TYPE_BOOLEAN:
                snprintf(buffer, sizeof(buffer), "%s", VAL_INT(val) ? "TRUE" : "FALSE");
                break;
            case TYPE_ENUM: {
                /* Str of an enumeration value is its name, as Write gives it. */
                const char *name = pscalEnumValueName(&val);
                if (!name) {
                    runtimeError(vm, "Str: enumeration value has no name.");
                    return makeVoid();
                }
                new_buf = strdup(name); /* a name can pass 63 bytes */
                break;
            }
            default:
                if (VALUE_TYPE(val) == TYPE_UINT64) {
                    /* a QWord above High(Int64) is not negative */
                    snprintf(buffer, sizeof(buffer), "%llu", (unsigned long long)AS_INTEGER(val));
                } else if (IS_INTLIKE(val)) {
                    snprintf(buffer, sizeof(buffer), "%lld", AS_INTEGER(val));
                } else {
                    runtimeError(vm, "Str expects a numeric, char, or formatted string argument.");
                    return makeVoid();
                }
                break;
        }
        if (!new_buf) new_buf = strdup(buffer);
    }
    if (!new_buf) {
        runtimeError(vm, "Str: memory allocation failed.");
        return makeVoid();
    }
    if (frontendIsPascal() && pascalStoreTextInCharArray(vm, dest, new_buf, strlen(new_buf), false)) {
        free(new_buf);
        return makeVoid();
    }
    VarType dest_type = isPascalStringType(VALUE_TYPE(*dest)) ? VALUE_TYPE(*dest) : TYPE_STRING;
    /* A string[N] destination keeps its cap, cut to N, with room for N
     * (later stores write the buffer in place). */
    int fixed_cap = (dest_type == TYPE_STRING) ? STRING_MAX_LENGTH(*dest) : -1;
    if (fixed_cap > 0) {
        char *capped = (char *)calloc((size_t)fixed_cap + 1, 1);
        if (!capped) {
            free(new_buf);
            runtimeError(vm, "Str: memory allocation failed.");
            return makeVoid();
        }
        strncpy(capped, new_buf, (size_t)fixed_cap);
        free(new_buf);
        new_buf = capped;
    }
    freeValue(dest);
    SET_VALUE_TYPE(dest, dest_type);
    pscalStringEnsureObj(dest); // freeValue left dest->s_val NULL
    AS_STRING(*dest) = new_buf;
    STRING_MAX_LENGTH(*dest) = fixed_cap > 0 ? fixed_cap : -1;
    return makeVoid();
}

Value vmBuiltinLength(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Length expects 1 argument.");
        return makeInt(0);
    }

    Value arg = args[0];

    /* Length(p) of a PChar: its characters before the #0 (0 for nil). */
    if (frontendIsPascal() && VALUE_TYPE(arg) == TYPE_POINTER &&
        (!AS_POINTER(arg) || PTR_BASE_TYPE_NODE(arg) == STRING_CHAR_PTR_SENTINEL ||
         (PSCAL_VALUE_PTR(arg, PointerObj)->retained_array && pascalValueIsPChar(&arg)))) {
        if (!AS_POINTER(arg)) return makeInt(0);
        char* text = pascalPCharToCString(vm, &arg);
        long long n = text ? (long long)strlen(text) : 0;
        free(text);
        return makeInt(n);
    }

    if (VALUE_TYPE(arg) == TYPE_POINTER) {
        if (!AS_POINTER(arg)) {
            runtimeError(vm, "Length() cannot dereference a nil pointer argument.");
            return makeInt(0);
        }
        Value* pointed = (Value*)AS_POINTER(arg);
        if (isPascalStringType(VALUE_TYPE(*pointed))) {
            if (VALUE_TYPE(*pointed) == TYPE_UNICODE_STRING) {
                size_t len = AS_STRING(*pointed) ? strlen(AS_STRING(*pointed)) : 0;
                return makeInt((long long)utf8CodepointCount(AS_STRING(*pointed), len));
            }
            return makeInt(AS_STRING(*pointed) ? (long long)strlen(AS_STRING(*pointed)) : 0);
        }
    }

    if (VALUE_TYPE(arg) == TYPE_UNICODE_STRING) {
        size_t len = AS_STRING(arg) ? strlen(AS_STRING(arg)) : 0;
        return makeInt((long long)utf8CodepointCount(AS_STRING(arg), len));
    }

    if (VALUE_TYPE(arg) == TYPE_STRING) {
        return makeInt(AS_STRING(arg) ? (long long)strlen(AS_STRING(arg)) : 0);
    }

    if (VALUE_TYPE(arg) == TYPE_CHAR || VALUE_TYPE(arg) == TYPE_WIDECHAR) {
        return makeInt(1);
    }

    ArrayBoundsResult bounds = resolveFirstDimBounds(&arg);
    if (bounds.hasBounds) {
        long long len = (long long)bounds.upper - (long long)bounds.lower + 1;
        if (len < 0) {
            len = 0;
        }
        return makeInt(len);
    }
    if (bounds.hitNilPointer) {
        runtimeError(vm, "Length() cannot dereference a nil array reference.");
        return makeInt(0);
    }

    runtimeError(vm, "Length expects a string or array argument.");
    return makeInt(0);
}

Value vmBuiltinSizeof(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "SizeOf expects 1 argument.");
        return makeInt64(0);
    }

    Value arg = args[0];

    const char *type_name = NULL;
    if (builtinValueIsStringLike(&arg)) {
        type_name = builtinValueToCString(&arg);
    }

    if (type_name && *type_name) {
        long long bytes = 0;
        if (computeSizeFromTypeName(type_name, &bytes)) {
            return makeInt64(bytes);
        }
        runtimeError(vm, "SizeOf: unknown type '%s'.", type_name);
        return makeInt64(0);
    }

    long long bytes = 0;
    if (computeValueSizeBytes(&arg, &bytes)) {
        return makeInt64(bytes);
    }
    if (VALUE_TYPE(arg) == TYPE_WIDECHAR) { /* files and Move don't take one, so no size for them above */
        return makeInt64(pascalStandardTypeSize("widechar"));
    }

    runtimeError(vm, "SizeOf unsupported for type '%s'.", varTypeToString(VALUE_TYPE(arg)));
    return makeInt64(0);
}


Value vmBuiltinAbs(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "abs expects 1 argument."); return makeInt(0); }
    if (IS_INTLIKE(args[0])) {
        long long v = AS_INTEGER(args[0]);
        if (v >= 0 || VALUE_TYPE(args[0]) == TYPE_UINT64) return pscalIntResultLike1(args[0], v);
        if (v == LLONG_MIN) { // -v does not fit; llabs() is undefined here and wrapped
            if (frontendHasMachineArithmetic() && !(vm && vm->pascal_overflow_checks)) return pscalIntResultLike1(args[0], v);
            runtimeError(vm, "Runtime Error: Integer overflow.");
            return makeInt(0);
        }
        return pscalIntResultLike1(args[0], -v);
    }
    if (isRealType(VALUE_TYPE(args[0]))) return makeReal(fabsl(AS_REAL(args[0])));
    runtimeError(vm, "abs expects a numeric argument.");
    return makeInt(0);
}

Value vmBuiltinRound(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) { runtimeError(vm, "Round expects 1 argument."); return makeInt(0); }
    if (VALUE_TYPE(args[0]) == TYPE_CURRENCY) {
        /* Free Pascal rounds a Currency's half up: 2.5 is 3, -2.5 is -2. */
        int64_t raw = (int64_t)args[0].bits;
        int64_t q = raw / 10000, r = raw % 10000;
        if (r >= 5000) q++;
        else if (r < -5000) q--;
        return makeInt64(q);
    }
    /* Free Pascal rounds a real's half to even: Round(2.5) is 2, Round(-0.5) is 0. */
    if (isRealType(VALUE_TYPE(args[0])))
        return vmRealToIntResult(vm, "round", frontendIsPascal() ? nearbyintl(AS_REAL(args[0])) : roundl(AS_REAL(args[0])));
    if (IS_INTLIKE(args[0])) return pscalIntResultLike1(args[0], AS_INTEGER(args[0]));
    runtimeError(vm, "Round expects a numeric argument.");
    return makeInt(0);
}

Value vmBuiltinOdd(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "Odd expects 1 integer-compatible argument.");
        return makeBoolean(false);
    }
    if (!IS_INTLIKE(args[0])) {
        runtimeError(vm, "Odd expects an integer-compatible argument.");
        return makeBoolean(false);
    }
    return makeBoolean((AS_INTEGER(args[0]) & 1LL) != 0);
}

/* What a front end prints when halt() ends its run through exit(): its held
 * output (rea's warnings under --diagnostics-json, its captured stderr) was
 * lost. Per thread, since a run is a thread in the app, where a program
 * unwinds after a halt and only the shell comes here; taken once. */
static PSCAL_THREAD_LOCAL void (*gVmHaltHook)(void) = NULL;

void vmSetHaltHook(void (*hook)(void)) {
    gVmHaltHook = hook;
}

void vmHaltProcess(int status) {
    void (*hook)(void) = gVmHaltHook;
    gVmHaltHook = NULL;
    if (hook) hook();
    exit(vmExitWithCleanup(status));
}

Value vmBuiltinHalt(VM* vm, int arg_count, Value* args) {
    long long code = 0;
    if (arg_count == 0) {
        // No exit code supplied, default to 0.
    } else if (arg_count == 1 && IS_INTLIKE(args[0])) {
        code = AS_INTEGER(args[0]);
    } else {
        /* It went on to exit with 0 after the error (an Aether test
         * campaign, 2026-12-16): a run-time error ends with status 1. */
        runtimeError(vm, "Halt expects 0 or 1 integer argument.");
        return makeVoid();
    }
    if (!vmHaltRun(vm, (int)code)) {
        vmHaltProcess((int)code);
    }
    return makeVoid();
}

Value vmBuiltinDelay(VM* vm, int arg_count, Value* args) {
    if (arg_count != 1 || !IS_INTLIKE(args[0])) {
        runtimeError(vm, "Delay requires an integer argument.");
        return makeVoid();
    }
    long long ms = AS_INTEGER(args[0]);
    if (ms > 0) {
        /* What was drawn before the pause is on the screen during it: GotoXY, colours and
         * ClrEol leave their sequences in stdout's buffer. */
        fflush(stdout);
        const uint64_t slice_us = 200 * 1000;
        const uint64_t wanted_us = (uint64_t)(ms < LLONG_MAX / 1000000 ? ms : LLONG_MAX / 1000000) * 1000u;
        const uint64_t began = monotonicNs();
        while (true) {
            /* A blocked read's checks: on iOS the key's SIGINT waits on the vproc, and the
             * runtime's own flag alone never saw it, so delay ran to its end. */
            VmReadSignal read_signal = vmTakeReadSignal(vm);
            if (read_signal == VM_READ_RESUMED) {
                continue;
            }
            if (read_signal == VM_READ_UNWIND) {
                break;
            }
            /* By the clock, for a nap can last much longer than it should: three times as long on
             * a Mac's slow cores. */
            const uint64_t past_us = (monotonicNs() - began) / 1000u;
            if (past_us >= wanted_us) {
                break;
            }
            usleep((useconds_t)(wanted_us - past_us < slice_us ? wanted_us - past_us : slice_us));
        }
    }
    return makeVoid();
}

static bool parseThreadIdValue(const Value* value, int* outId) {
    if (!value || !outId) {
        return false;
    }
    if (VALUE_TYPE(*value) == TYPE_THREAD || IS_INTLIKE(*value)) {
        long long raw = asI64(*value);
        // No VM in scope here to check a real committed count against --
        // this is just a coarse plausibility filter (reject negative/absurd
        // values); every actual array-indexing use site downstream checks
        // against that specific VM's threadsCommittedCount for real memory
        // safety (VM 2.0 Phase 5a checkpoint 5a-ii).
        if (raw <= 0 || (size_t)raw >= pscalVmThreadsCeiling()) {
            return false;
        }
        *outId = (int)raw;
        return true;
    }
    return false;
}

static bool parseBooleanValue(const Value* value, bool* outBool) {
    if (!value || !outBool) {
        return false;
    }
    if (VALUE_TYPE(*value) == TYPE_BOOLEAN) {
        *outBool = VAL_INT(*value) != 0;
        return true;
    }
    if (IS_INTLIKE(*value)) {
        *outBool = asI64(*value) != 0;
        return true;
    }
    return false;
}

typedef struct {
    char name[THREAD_NAME_MAX];
    bool submitOnly;
} ThreadRequestOptions;

static void initThreadRequestOptions(ThreadRequestOptions* options) {
    if (!options) {
        return;
    }
    options->name[0] = '\0';
    options->submitOnly = false;
}

static bool parseThreadRequestOptionsValue(const Value* value, ThreadRequestOptions* options) {
    if (!value || !options || VALUE_TYPE(*value) != TYPE_RECORD) {
        return false;
    }
    bool recognized = false;
    for (FieldValue* field = AS_RECORD(*value); field; field = field->next) {
        if (!field->name) {
            continue;
        }
        const Value *fieldValue = fieldValueStorageConst(field);
        if (strcasecmp(field->name, "name") == 0) {
            recognized = true;
            const char* requested = builtinValueToCString(fieldValue);
            if (requested) {
                strncpy(options->name, requested, sizeof(options->name) - 1);
                options->name[sizeof(options->name) - 1] = '\0';
            }
        } else if (strcasecmp(field->name, "submitonly") == 0 ||
                   strcasecmp(field->name, "submit_only") == 0 ||
                   strcasecmp(field->name, "queueonly") == 0 ||
                   strcasecmp(field->name, "queue_only") == 0 ||
                   strcasecmp(field->name, "queue") == 0) {
            recognized = true;
            bool flag = false;
            if (parseBooleanValue(fieldValue, &flag)) {
                options->submitOnly = flag;
            }
        }
    }
    return recognized;
}

static bool appendThreadField(FieldValue** head, FieldValue** tail, const char* name, Value value) {
    if (!head || !tail || !name) {
        freeValue(&value);
        return false;
    }
    FieldValue* field = (FieldValue*)calloc(1, sizeof(FieldValue));
    if (!field) {
        freeValue(&value);
        return false;
    }
    field->name = pscalInternName(name);
    field->value = value;
    field->storage = &field->value;
    field->type_def = NULL;
    field->declared_type = VALUE_TYPE(value);
    field->slot_index = (*tail) ? ((*tail)->slot_index + 1) : 0;
    field->owns_storage = true;
    field->next = NULL;
    if (!*head) {
        *head = field;
    } else {
        (*tail)->next = field;
    }
    *tail = field;
    return true;
}

static long long timevalToMicros(const struct timeval* tv) {
    if (!tv) {
        return 0;
    }
    return (long long)tv->tv_sec * 1000000LL + (long long)tv->tv_usec;
}

static Value makeTimespecRecord(const struct timespec* ts) {
    FieldValue* head = NULL;
    FieldValue* tail = NULL;
    const bool has_value = ts != NULL;
    if (!appendThreadField(&head, &tail, "valid", makeBoolean(has_value ? 1 : 0))) {
        freeFieldValue(head);
        return makeRecord(NULL);
    }
    if (has_value) {
        if (!appendThreadField(&head, &tail, "seconds", makeInt64((long long)ts->tv_sec)) ||
            !appendThreadField(&head, &tail, "nanoseconds", makeInt64((long long)ts->tv_nsec))) {
            freeFieldValue(head);
            return makeRecord(NULL);
        }
    }
    return makeRecord(head);
}

static Value makeMetricsSampleRecord(const ThreadMetricsSample* sample) {
    FieldValue* head = NULL;
    FieldValue* tail = NULL;
    const bool valid = sample && sample->valid;
    if (!appendThreadField(&head, &tail, "valid", makeBoolean(valid ? 1 : 0))) {
        freeFieldValue(head);
        return makeRecord(NULL);
    }
    if (valid) {
        if (!appendThreadField(&head, &tail, "cpu_seconds", makeInt64((long long)sample->cpuTime.tv_sec)) ||
            !appendThreadField(&head, &tail, "cpu_nanoseconds", makeInt64((long long)sample->cpuTime.tv_nsec)) ||
            !appendThreadField(&head, &tail, "rss_bytes", makeInt64((long long)sample->rssBytes)) ||
            !appendThreadField(&head, &tail, "user_micros", makeInt64(timevalToMicros(&sample->usage.ru_utime))) ||
            !appendThreadField(&head, &tail, "system_micros", makeInt64(timevalToMicros(&sample->usage.ru_stime)))) {
            freeFieldValue(head);
            return makeRecord(NULL);
        }
    }
    return makeRecord(head);
}

static Value makeMetricsRecord(const ThreadMetrics* metrics) {
    FieldValue* head = NULL;
    FieldValue* tail = NULL;
    if (!appendThreadField(&head, &tail, "start", makeMetricsSampleRecord(metrics ? &metrics->start : NULL)) ||
        !appendThreadField(&head, &tail, "end", makeMetricsSampleRecord(metrics ? &metrics->end : NULL))) {
        freeFieldValue(head);
        return makeRecord(NULL);
    }
    return makeRecord(head);
}

static Value makeThreadStateRecord(int threadId, const Thread* thread) {
    FieldValue* head = NULL;
    FieldValue* tail = NULL;
    const char* thread_name = (thread && thread->name[0] != '\0') ? thread->name : "";
    bool include_pool = thread &&
                        (thread->poolWorker ||
                         (thread_name && *thread_name && strstr(thread_name, "pool") != NULL));
    if (!appendThreadField(&head, &tail, "id", makeInt(threadId)) ||
        !appendThreadField(&head, &tail, "name", makeString(thread_name))) {
        freeFieldValue(head);
        return makeRecord(NULL);
    }

    bool active = thread && atomic_load(&thread->active);
    const bool in_pool = thread && atomic_load(&thread->inPool);
    bool reported_idle = thread &&
        (thread->idle ||
         thread->readyForReuse ||
         (!atomic_load(&thread->active) && !thread->awaitingReuse && thread->currentJob == NULL));
    const bool should_exit = thread && thread->shouldExit;
    const bool awaiting_reuse = thread && thread->awaitingReuse;
    const bool ready_for_reuse = thread && thread->readyForReuse;
    const bool status_ready = thread && thread->statusReady;
    bool status_flag = thread && thread->statusFlag;
    const bool status_consumed = thread && thread->statusConsumed;
    const bool result_ready = thread && thread->resultReady;
    const bool result_consumed = thread && thread->resultConsumed;
    const bool paused = thread ? atomic_load(&thread->paused) : false;
    const bool cancel_requested = thread ? atomic_load(&thread->cancelRequested) : false;
    const bool kill_requested = thread ? atomic_load(&thread->killRequested) : false;

    if ((frontendIsPascal() || frontendIsRea()) && include_pool) {
        active = false;
        reported_idle = true;
        status_flag = false;
    }

    if (!appendThreadField(&head, &tail, "active", makeBoolean(active ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "in_pool", makeBoolean(in_pool ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "idle", makeBoolean(reported_idle ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "should_exit", makeBoolean(should_exit ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "awaiting_reuse", makeBoolean(awaiting_reuse ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "ready_for_reuse", makeBoolean(ready_for_reuse ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "status_ready", makeBoolean(status_ready ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "status_success", makeBoolean(status_flag ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "status_consumed", makeBoolean(status_consumed ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "result_ready", makeBoolean(result_ready ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "result_consumed", makeBoolean(result_consumed ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "paused", makeBoolean(paused ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "cancel_requested", makeBoolean(cancel_requested ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "kill_requested", makeBoolean(kill_requested ? 1 : 0)) ||
        !appendThreadField(&head, &tail, "pool_generation", makeInt(thread ? thread->poolGeneration : 0))) {
        freeFieldValue(head);
        return makeRecord(NULL);
    }

    if (!appendThreadField(&head, &tail, "queued_at", makeTimespecRecord(thread ? &thread->queuedAt : NULL)) ||
        !appendThreadField(&head, &tail, "started_at", makeTimespecRecord(thread ? &thread->startedAt : NULL)) ||
        !appendThreadField(&head, &tail, "finished_at", makeTimespecRecord(thread ? &thread->finishedAt : NULL)) ||
        !appendThreadField(&head, &tail, "metrics", makeMetricsRecord(thread ? &thread->metrics : NULL))) {
        freeFieldValue(head);
        return makeRecord(NULL);
    }

    return makeRecord(head);
}

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} JsonBuffer;

static bool jsonBufferReserve(JsonBuffer *buffer, size_t additional) {
    if (!buffer) {
        return false;
    }
    size_t required = buffer->length + additional + 1;
    if (required <= buffer->capacity) {
        return true;
    }
    size_t new_capacity = buffer->capacity ? buffer->capacity : 256;
    while (new_capacity < required) {
        new_capacity *= 2;
    }
    char *new_data = (char *)realloc(buffer->data, new_capacity);
    if (!new_data) {
        return false;
    }
    buffer->data = new_data;
    buffer->capacity = new_capacity;
    return true;
}

static bool jsonBufferAppendFormat(JsonBuffer *buffer, const char *fmt, ...) {
    if (!buffer || !fmt) {
        return false;
    }
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        va_end(args);
        return false;
    }
    if (!jsonBufferReserve(buffer, (size_t)needed)) {
        va_end(args);
        return false;
    }
    vsnprintf(buffer->data + buffer->length,
              buffer->capacity - buffer->length,
              fmt, args);
    buffer->length += (size_t)needed;
    va_end(args);
    return true;
}

static bool jsonAppendEscapedString(JsonBuffer *buffer, const char *text) {
    if (!jsonBufferAppendFormat(buffer, "\"")) {
        return false;
    }
    const unsigned char *ptr = (const unsigned char *)(text ? text : "");
    while (*ptr) {
        unsigned char ch = *ptr++;
        switch (ch) {
            case '\\':
                if (!jsonBufferAppendFormat(buffer, "\\\\")) {
                    return false;
                }
                break;
            case '"':
                if (!jsonBufferAppendFormat(buffer, "\\\"")) {
                    return false;
                }
                break;
            case '\n':
                if (!jsonBufferAppendFormat(buffer, "\\n")) {
                    return false;
                }
                break;
            case '\r':
                if (!jsonBufferAppendFormat(buffer, "\\r")) {
                    return false;
                }
                break;
            case '\t':
                if (!jsonBufferAppendFormat(buffer, "\\t")) {
                    return false;
                }
                break;
            default:
                if (ch < 0x20) {
                    if (!jsonBufferAppendFormat(buffer, "\\u%04x", ch)) {
                        return false;
                    }
                } else {
                    if (!jsonBufferReserve(buffer, 1)) {
                        return false;
                    }
                    buffer->data[buffer->length++] = (char)ch;
                    buffer->data[buffer->length] = '\0';
                }
                break;
        }
    }
    return jsonBufferAppendFormat(buffer, "\"");
}

static bool jsonAppendValue(JsonBuffer *buffer, const Value *value);

static bool jsonAppendArrayRecursive(JsonBuffer *buffer, const Value *array,
                                     int dimension, int *indices) {
    if (!jsonBufferAppendFormat(buffer, "[")) {
        return false;
    }
    int lower = ARRAY_LOWER_BOUNDS(*array)[dimension];
    int upper = ARRAY_UPPER_BOUNDS(*array)[dimension];
    for (int idx = lower; idx <= upper; ++idx) {
        if (idx > lower && !jsonBufferAppendFormat(buffer, ", ")) {
            return false;
        }
        indices[dimension] = idx;
        if (dimension + 1 >= ARRAY_DIMENSIONS(*array)) {
            int offset = computeFlatOffset((Value *)array, indices);
            if (arrayUsesPackedBytes(array)) {
                if (!AS_ARRAY_RAW(*array)) {
                    return false;
                }
                Value temp = makeByte(AS_ARRAY_RAW(*array)[offset]);
                if (!jsonAppendValue(buffer, &temp)) {
                    return false;
                }
            } else {
                if (!jsonAppendValue(buffer, &AS_ARRAY(*array)[offset])) {
                    return false;
                }
            }
        } else {
            if (!jsonAppendArrayRecursive(buffer, array, dimension + 1, indices)) {
                return false;
            }
        }
    }
    return jsonBufferAppendFormat(buffer, "]");
}

static bool jsonAppendArray(JsonBuffer *buffer, const Value *array) {
    if (!array || ARRAY_DIMENSIONS(*array) <= 0 ||
        (!AS_ARRAY(*array) && !arrayUsesPackedBytes(array)) ||
        !ARRAY_LOWER_BOUNDS(*array) || !ARRAY_UPPER_BOUNDS(*array)) {
        return jsonBufferAppendFormat(buffer, "[]");
    }
    int *indices = (int *)malloc(sizeof(int) * ARRAY_DIMENSIONS(*array));
    if (!indices) {
        return false;
    }
    bool ok = jsonAppendArrayRecursive(buffer, array, 0, indices);
    free(indices);
    return ok;
}

static bool jsonAppendRecord(JsonBuffer *buffer, const FieldValue *field) {
    if (!jsonBufferAppendFormat(buffer, "{")) {
        return false;
    }
    bool first = true;
    while (field) {
        if (!first && !jsonBufferAppendFormat(buffer, ", ")) {
            return false;
        }
        if (!jsonAppendEscapedString(buffer, field->name ? field->name : "?")) {
            return false;
        }
        if (!jsonBufferAppendFormat(buffer, ": ")) {
            return false;
        }
        if (!jsonAppendValue(buffer, fieldValueStorageConst(field))) {
            return false;
        }
        first = false;
        field = field->next;
    }
    return jsonBufferAppendFormat(buffer, "}");
}

static bool jsonAppendValue(JsonBuffer *buffer, const Value *value) {
    if (!value) {
        return jsonBufferAppendFormat(buffer, "null");
    }
    switch (VALUE_TYPE(*value)) {
        case TYPE_BOOLEAN:
            return jsonBufferAppendFormat(buffer, "%s",
                                         VAL_INT(*value) ? "true" : "false");
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
            return jsonBufferAppendFormat(buffer, "%lld", VAL_INT(*value));
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
            return jsonBufferAppendFormat(buffer, "%llu", VAL_UINT(*value));
        case TYPE_FLOAT:
            return jsonBufferAppendFormat(buffer, "%g", VAL_REAL32(*value));
        case TYPE_DOUBLE:
            return jsonBufferAppendFormat(buffer, "%g", VAL_REAL64(*value));
        case TYPE_LONG_DOUBLE:
            return jsonBufferAppendFormat(buffer, "%Lg", VAL_REAL_LD(*value));
        case TYPE_STRING:
            return jsonAppendEscapedString(buffer, AS_STRING(*value) ? AS_STRING(*value) : "");
        case TYPE_RECORD:
            return jsonAppendRecord(buffer, AS_RECORD(*value));
        case TYPE_ARRAY:
            return jsonAppendArray(buffer, value);
        case TYPE_NIL:
        case TYPE_VOID:
            return jsonBufferAppendFormat(buffer, "null");
        default:
            return jsonAppendEscapedString(buffer, varTypeToString(VALUE_TYPE(*value)));
    }
}

static void jsonBufferFree(JsonBuffer *buffer) {
    if (!buffer) {
        return;
    }
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
}

static Value threadSpawnOrSubmitCommon(VM* vm, int arg_count, Value* args, bool poolSubmit, const char* opName) {
    if (!vm) {
        return makeInt(-1);
    }
    if (arg_count < 1) {
        runtimeError(vm, "%s expects a builtin identifier followed by optional arguments.", opName);
        return makeInt(-1);
    }

    Value target = args[0];
    int builtin_id = -1;
    const char* builtin_name = NULL;
    const char* source_name = NULL;
    /* Aether names the target as the program wrote it and lists what a task
     * can run; the engine's lines named the engine (ThreadSpawnBuiltin,
     * aether_read_file) and had no code. */
    const char* aether_op = poolSubmit ? "task_queue" : "task_spawn";
    if (isPascalStringType(VALUE_TYPE(target)) || VALUE_TYPE(target) == TYPE_POINTER) {
        source_name = builtinValueToCString(&target);
        if (!source_name || !*source_name) {
            runtimeError(vm, "%s requires a builtin name or id.", opName);
            return makeInt(-1);
        }
        /* The front end's own spelling first (Aether's "dns_lookup" names
         * the engine's "dnslookup"), then the engine name as written. */
        const char* engine_name = resolveBuiltinNameAlias(source_name);
        builtin_id = engine_name ? getVmBuiltinID(engine_name) : -1;
        if (builtin_id < 0) {
            builtin_id = getVmBuiltinID(source_name);
        }
        builtin_name = getVmBuiltinNameById(builtin_id);
    } else if (IS_INTLIKE(target)) {
        builtin_id = (int)asI64(target);
        builtin_name = getVmBuiltinNameById(builtin_id);
    } else {
        runtimeError(vm, "%s requires a builtin name (string) or id (integer).", opName);
        return makeInt(-1);
    }

    if (builtin_id < 0 || !builtin_name) {
        if (frontendIsAether()) {
            /* "'println' is not a builtin" was wrong: println is one the
             * front end lowers (an Aether test campaign, 2026-12-16). */
            runtimeError(vm, "[AETH-RUNTIME-TASK-TARGET] %s: '%s' cannot run as a task: a task runs "
                             "sleep or dns_lookup, by name.\n"
                             "hint: to run your own function concurrently, call it inside "
                             "`par { ... }`; for HTTP, use http_request_async and http_await.",
                         aether_op, source_name ? source_name : "?");
            return makeInt(-1);
        }
        runtimeError(vm, "%s received an unknown builtin identifier.", opName);
        return makeInt(-1);
    }
        if (!threadBuiltinIsAllowlisted(builtin_id) && frontendIsAether()) {
            const char* shown = source_name ? source_name : builtin_name;
            runtimeError(vm, "[AETH-RUNTIME-TASK-TARGET] %s: '%s' cannot run as a task: a task runs "
                             "sleep or dns_lookup.\n"
                             "hint: call %s directly, or run your own code concurrently in "
                             "`par { ... }`; for HTTP, use http_request_async and http_await.",
                         aether_op, shown, shown);
            return makeInt(-1);
        }
        if (!threadBuiltinIsAllowlisted(builtin_id)) {
            runtimeError(vm, "Builtin '%s' is not approved for threaded execution.", builtin_name);
            if (shellRuntimeSetLastStatusSticky) {
                shellRuntimeSetLastStatusSticky(1);
                if (frontendIsShell() && vm) {
                    vm->abort_requested = false;
                    vm->exit_requested = false;
                }
            } else if (shellRuntimeSetLastStatus) {
                shellRuntimeSetLastStatus(1);
                if (frontendIsShell() && vm) {
                    vm->abort_requested = false;
                    vm->exit_requested = false;
                }
            }
            return makeInt(-1);
        }

    /* vmApplyFxPolicy gates a builtin at the CALL_BUILTIN dispatch, but a
     * spawned or pooled builtin job runs its handler directly on the worker,
     * so check the target here: --deny net must stop a dnslookup or
     * httprequest handed to a thread as surely as a direct call. */
    EffectMask target_mask = getVmBuiltinEffectMaskById(builtin_id);
    EffectMask denied_mask = pscalFxEffectiveDeniedMask();
    if ((target_mask & denied_mask) && !pscalFxBuiltinIsDenyExempt(builtin_name)) {
        vmReportFxDenied(vm, builtin_name, target_mask, denied_mask);
        return makeInt(-1);
    }

    int options_index = -1;
    ThreadRequestOptions options;
    initThreadRequestOptions(&options);
    if (poolSubmit) {
        options.submitOnly = true;
    }
    if (arg_count > 1) {
        const Value* maybe_options = &args[arg_count - 1];
        if (VALUE_TYPE(*maybe_options) == TYPE_RECORD) {
            ThreadRequestOptions parsed = options;
            if (parseThreadRequestOptionsValue(maybe_options, &parsed)) {
                options_index = arg_count - 1;
                options = parsed;
            }
        }
    }

    int builtin_argc = (options_index >= 0 ? options_index : arg_count) - 1;
    if (builtin_argc < 0) {
        builtin_argc = 0;
    }
    const Value* builtin_args = (builtin_argc > 0) ? &args[1] : NULL;

    VM* thread_vm = vm;
    if (vm->threadOwner) {
        thread_vm = vm->threadOwner;
    }

    const char* thread_name = (options.name[0] != '\0') ? options.name : NULL;
    int thread_id = vmSpawnBuiltinThread(thread_vm, builtin_id, builtin_name, builtin_argc, builtin_args,
                                        options.submitOnly, thread_name);
    if (thread_id < 0) {
        runtimeError(vm, "%s failed to start builtin '%s'.", opName, builtin_name);
        return makeInt(-1);
    }

    if (options.name[0] != '\0') {
        if (!vmThreadAssignName(thread_vm, thread_id, options.name) && thread_vm != vm) {
            vmThreadAssignName(vm, thread_id, options.name);
        }
    }

    Value thread_value = makeInt(thread_id);
    SET_VALUE_TYPE(&thread_value, TYPE_THREAD);
    // SET_VALUE_TYPE resets .bits to a zero placeholder for the new type
    // (it can't know the real value belongs with the type change) --
    // re-tag with the actual thread_id now that the type is correct.
    SET_INT_VALUE(&thread_value, thread_id);
    return thread_value;
}

Value vmBuiltinWaitForThread(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeInt(-1);
    }
    if (arg_count != 1) {
        runtimeError(vm, "WaitForThread expects exactly 1 argument (thread id).");
        return makeInt(-1);
    }

    Value tidVal = args[0];
    if (!(VALUE_TYPE(tidVal) == TYPE_THREAD || IS_INTLIKE(tidVal))) {
        runtimeError(vm, "WaitForThread argument must be a thread id.");
        return makeInt(-1);
    }

    int id = (int)asI64(tidVal);
    VM* thread_vm = vm;
    if (vm && vm->threadOwner) {
        thread_vm = vm->threadOwner;
    }

    // Every thread lives in the root VM's pool (thread_vm), whichever VM
    // spawned it; vmJoinThreadById waits as `vm`. The join takes the stored
    // status, and hands it back here.
    bool joinStatus = true;
    bool joinHaveStatus = false;
    bool joined = vmJoinThreadByIdWithStatus(vm, id, &joinStatus, &joinHaveStatus);
    if (!joined) {
        bool aborted = (thread_vm && (thread_vm->abort_requested || thread_vm->exit_requested)) ||
                       (vm && (vm->abort_requested || vm->exit_requested));
        if (aborted) {
            return makeInt(-1);
        }
        runtimeError(vm, "WaitForThread received invalid thread id %d.", id);
        return makeInt(-1);
    }
    if (joinHaveStatus) {
        return makeInt(joinStatus ? 0 : 1);
    }

    bool status_flag = true;
    if (vmThreadTakeResult(thread_vm, id, NULL, false, &status_flag, true)) {
        return makeInt(status_flag ? 0 : 1);
    }

    return makeInt(0);
}

Value vmBuiltinThreadSpawnBuiltin(VM* vm, int arg_count, Value* args) {
    return threadSpawnOrSubmitCommon(vm, arg_count, args, false, "ThreadSpawnBuiltin");
}

Value vmBuiltinThreadPoolSubmit(VM* vm, int arg_count, Value* args) {
    return threadSpawnOrSubmitCommon(vm, arg_count, args, true, "ThreadPoolSubmit");
}

/* Aether: a task whose target returns nothing (`sleep`) has no result, and
 * the VOID placeholder its slot holds used to escape. Bound to a variable it
 * failed with the uncoded "Type mismatch: Cannot assign VOID to string.", and
 * printed it showed `<VOID_TYPE>` and the program carried on (D81). */
static Value threadResultForFrontend(VM* vm, Value result, int threadId) {
    /* Every read takes the result. A second read before task_wait found the
     * slot emptied and handed back nil with no code: printed it showed
     * `nil`, bound to Text it stopped with "Cannot assign NIL to string" (a
     * model tester, 2026-11-30). No Aether task target returns nil. */
    if (frontendIsAether() && VALUE_TYPE(result) == TYPE_NIL) {
        runtimeError(vm, "Thread %d has no stored result.", threadId);
        return makeNil();
    }
    if (frontendIsAether() && VALUE_TYPE(result) == TYPE_VOID) {
        runtimeError(vm, "[AETH-RUNTIME-TASK-NO-RESULT] task_result: this task's target returns nothing, "
                         "so there is no result to read.\n"
                         "hint: wait for it with `task_wait(t)`; only a target that returns a value, "
                         "such as `dns_lookup`, has a result.");
        return makeNil();
    }
    return result;
}

Value vmBuiltinThreadGetResult(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeNil();
    }
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "ThreadGetResult expects a thread id and optional consumeStatus flag.");
        return makeNil();
    }

    int thread_id = -1;
    if (!parseThreadIdValue(&args[0], &thread_id)) {
        runtimeError(vm, "ThreadGetResult argument must be a valid thread id.");
        return makeNil();
    }
    if ((size_t)thread_id >= pscalVmThreadsCeiling()) {
        runtimeError(vm, "ThreadGetResult received thread id %d out of range.", thread_id);
        return makeNil();
    }

    bool consume_status = false;
    if (arg_count == 2) {
        if (!parseBooleanValue(&args[1], &consume_status)) {
            runtimeError(vm, "ThreadGetResult consume flag must be boolean or integer.");
            return makeNil();
        }
    }

    VM* thread_vm = vm;
    if (vm && vm->threadOwner) {
        thread_vm = vm->threadOwner;
    }

    if (vmThreadIsRunning(thread_vm, thread_id)) {
        runtimeError(vm, "Thread %d is still running; join it before retrieving the result.", thread_id);
        return makeNil();
    }

    bool status = false;
    Value result = makeNil();
    if (thread_vm && vmThreadTakeResult(thread_vm, thread_id, &result, true, &status, consume_status)) {
        return threadResultForFrontend(vm, result, thread_id);
    }

    if (thread_vm && thread_vm != vm) {
        if (vmThreadIsRunning(vm, thread_id)) {
            runtimeError(vm,
                         "Thread %d is still running; join it before retrieving the result.",
                         thread_id);
            return makeNil();
        }
        if (vmThreadTakeResult(vm, thread_id, &result, true, &status, consume_status)) {
            return threadResultForFrontend(vm, result, thread_id);
        }
    }

    if ((vm && (vm->abort_requested || vm->exit_requested)) ||
        (thread_vm && (thread_vm->abort_requested || thread_vm->exit_requested))) {
        return makeNil();
    }

    runtimeError(vm, "Thread %d has no stored result.", thread_id);
    return makeNil();
}

Value vmBuiltinThreadGetStatus(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeBoolean(false);
    }
    if (arg_count < 1 || arg_count > 2) {
        runtimeError(vm, "ThreadGetStatus expects a thread id and optional dropResult flag.");
        return makeBoolean(false);
    }

    int thread_id = -1;
    if (!parseThreadIdValue(&args[0], &thread_id)) {
        runtimeError(vm, "ThreadGetStatus argument must be a valid thread id.");
        return makeBoolean(false);
    }
    if ((size_t)thread_id >= pscalVmThreadsCeiling()) {
        runtimeError(vm, "ThreadGetStatus received thread id %d out of range.", thread_id);
        return makeBoolean(false);
    }

    bool drop_result = false;
    if (arg_count == 2) {
        if (!parseBooleanValue(&args[1], &drop_result)) {
            runtimeError(vm, "ThreadGetStatus drop flag must be boolean or integer.");
            return makeBoolean(false);
        }
    }

    VM* thread_vm = vm;
    if (vm && vm->threadOwner) {
        thread_vm = vm->threadOwner;
    }

    Thread* slot = NULL;
    if (thread_vm && thread_id > 0 && (size_t)thread_id < thread_vm->threadsCommittedCount) {
        slot = &thread_vm->threads[thread_id];
        if (vmThreadIsRunning(thread_vm, thread_id)) {
            runtimeError(vm, "Thread %d is still running; join it before querying status.", thread_id);
            return makeBoolean(false);
        }
        if (!slot->statusReady || slot->statusConsumed) {
            if (drop_result && slot->resultReady) {
                bool dummy_status = false;
                Value drop_value = makeNil();
                if (vmThreadTakeResult(thread_vm,
                                       thread_id,
                                       &drop_value,
                                       true,
                                       &dummy_status,
                                       false)) {
                    freeValue(&drop_value);
                }
            }
            runtimeError(vm, "Thread %d has no stored status.", thread_id);
            return makeBoolean(false);
        }
    }

    bool status = false;
    Value dropped = makeNil();
    if (thread_vm &&
        vmThreadTakeResult(thread_vm, thread_id, drop_result ? &dropped : NULL, drop_result, &status, true)) {
        if (drop_result) {
            freeValue(&dropped);
        }
        return makeBoolean(status);
    }

    if (thread_vm && thread_vm != vm) {
        Thread* fallback_slot = NULL;
        if (thread_id > 0 && (size_t)thread_id < vm->threadsCommittedCount) {
            fallback_slot = &vm->threads[thread_id];
            if (vmThreadIsRunning(vm, thread_id)) {
                runtimeError(vm, "Thread %d is still running; join it before querying status.", thread_id);
                if (drop_result) {
                    freeValue(&dropped);
                }
                return makeBoolean(false);
            }
            if (!fallback_slot->statusReady || fallback_slot->statusConsumed) {
                if (drop_result && fallback_slot->resultReady) {
                    bool dummy_status = false;
                    Value drop_value = makeNil();
                    if (vmThreadTakeResult(vm,
                                           thread_id,
                                           &drop_value,
                                           true,
                                           &dummy_status,
                                           false)) {
                        freeValue(&drop_value);
                    }
                }
                runtimeError(vm, "Thread %d has no stored status.", thread_id);
                if (drop_result) {
                    freeValue(&dropped);
                }
                return makeBoolean(false);
            }
        }
        if (vmThreadTakeResult(vm, thread_id, drop_result ? &dropped : NULL, drop_result, &status, true)) {
            if (drop_result) {
                freeValue(&dropped);
            }
            return makeBoolean(status);
        }
    }

    if ((vm && (vm->abort_requested || vm->exit_requested)) ||
        (thread_vm && (thread_vm->abort_requested || thread_vm->exit_requested))) {
        if (drop_result) {
            freeValue(&dropped);
        }
        return makeBoolean(false);
    }

    runtimeError(vm, "Thread %d has no stored status.", thread_id);
    if (drop_result) {
        freeValue(&dropped);
    }
    return makeBoolean(false);
}

Value vmBuiltinThreadSetName(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeBoolean(false);
    }
    if (arg_count != 2) {
        runtimeError(vm, "ThreadSetName expects exactly 2 arguments (thread id, name).");
        return makeBoolean(false);
    }
    int thread_id = -1;
    if (!parseThreadIdValue(&args[0], &thread_id)) {
        runtimeError(vm, "ThreadSetName requires a valid thread id.");
        return makeBoolean(false);
    }
    const char* requested = builtinValueToCString(&args[1]);
    if (!requested) {
        runtimeError(vm, "ThreadSetName requires a thread name (string).");
        return makeBoolean(false);
    }
    VM* thread_vm = vm->threadOwner ? vm->threadOwner : vm;
    bool renamed = vmThreadAssignName(thread_vm, thread_id, requested);
    if (!renamed && thread_vm != vm) {
        renamed = vmThreadAssignName(vm, thread_id, requested);
    }
    return makeBoolean(renamed ? 1 : 0);
}

Value vmBuiltinThreadLookup(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeInt(-1);
    }
    if (arg_count != 1) {
        runtimeError(vm, "ThreadLookup expects exactly 1 argument (thread name or id).");
        return makeInt(-1);
    }
    VM* thread_vm = vm->threadOwner ? vm->threadOwner : vm;
    int thread_id = -1;
    const char* lookup = builtinValueToCString(&args[0]);
    if (lookup && *lookup) {
        thread_id = vmThreadFindIdByName(thread_vm, lookup);
        if (thread_id < 0 && thread_vm != vm) {
            thread_id = vmThreadFindIdByName(vm, lookup);
        }
    } else if (!parseThreadIdValue(&args[0], &thread_id)) {
        runtimeError(vm, "ThreadLookup requires a thread name (string) or id (integer).");
        return makeInt(-1);
    }
    if (thread_id <= 0 || (size_t)thread_id >= pscalVmThreadsCeiling()) {
        return makeInt(-1);
    }
    Value result = makeInt(thread_id);
    SET_VALUE_TYPE(&result, TYPE_THREAD);
    // SET_VALUE_TYPE resets .bits to a zero placeholder for the new type --
    // re-tag with the actual thread_id now that the type is correct.
    SET_INT_VALUE(&result, thread_id);
    return result;
}

static Value threadControlOperation(VM* vm, int arg_count, Value* args, const char* opName,
                                    bool (*operation)(VM*, int)) {
    if (!vm) {
        return makeBoolean(false);
    }
    if (arg_count != 1) {
        runtimeError(vm, "%s expects exactly 1 argument (thread id).", opName);
        return makeBoolean(false);
    }
    int thread_id = -1;
    if (!parseThreadIdValue(&args[0], &thread_id)) {
        runtimeError(vm, "%s requires a valid thread id.", opName);
        return makeBoolean(false);
    }
    VM* thread_vm = vm->threadOwner ? vm->threadOwner : vm;
    bool success = operation(thread_vm, thread_id);
    if (!success && thread_vm != vm) {
        success = operation(vm, thread_id);
    }
    return makeBoolean(success ? 1 : 0);
}

Value vmBuiltinThreadPause(VM* vm, int arg_count, Value* args) {
    return threadControlOperation(vm, arg_count, args, "ThreadPause", vmThreadPause);
}

Value vmBuiltinThreadResume(VM* vm, int arg_count, Value* args) {
    return threadControlOperation(vm, arg_count, args, "ThreadResume", vmThreadResume);
}

Value vmBuiltinThreadCancel(VM* vm, int arg_count, Value* args) {
    return threadControlOperation(vm, arg_count, args, "ThreadCancel", vmThreadCancel);
}

// VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1): TYPE_TASK
// builtins. Every task lives in the root VM's pool (TaskObj.owner), and a
// TaskObj also carries its job's generation: once the task has been awaited
// or released and its slot reused, TaskAwait/TaskDone/TaskCancel on it no
// longer reach the slot's later job (a stale TaskCancel used to throw away
// the next task's result).
Value vmBuiltinTaskSpawn(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeNil();
    }
    if (arg_count < 1) {
        runtimeError(vm, "TaskSpawn requires at least one argument (a procedure or closure).");
        return makeNil();
    }
    uint32_t generation = 0;
    int id = vmHostCreateTaskEntry(vm, args[0], arg_count - 1, args + 1, &generation);
    if (id < 0) {
        return makeNil();
    }
    return makeTask(id, vm->threadOwner ? vm->threadOwner : vm, generation);
}

Value vmBuiltinTaskAwait(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeNil();
    }
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_TASK) {
        runtimeError(vm, "TaskAwait expects a single task argument.");
        return makeNil();
    }
    TaskObj* t = AS_TASK(args[0]);
    if (!t || !t->owner) {
        runtimeError(vm, "TaskAwait received an invalid task.");
        return makeNil();
    }
    int id = t->threadId;

    // vmThreadTakeResult(..., takeValue=true, takeStatus=true) alone is the
    // complete "await" operation: its own wait loop already blocks (on
    // resultCond) until the job's statusReady fires, then extracts the
    // value/status and -- because both takeValue and takeStatus are true --
    // triggers the release-worker-to-pool gate itself. Do NOT call
    // vmJoinThreadById first: that performs its OWN separate consume-and-
    // release cycle (with a NULL result) and marks the slot readyForReuse
    // before this call ever runs, so by the time this call's wait loop
    // checks `!thread->active && !thread->awaitingReuse` the answer can
    // already be "nothing to wait for" -- confirmed by an actual "Task N
    // has no stored result" failure on a plain void-procedure task during
    // this checkpoint's own smoke test.
    bool status = false;
    Value result = makeNil();
    if (vmTaskTakeResult(vm, id, t->generation, &result, &status)) {
        if (!status) {
            // statusFlag is false for every "didn't succeed" outcome --
            // canceled, killed, or (since the ordinal-vs-nil comparison fix)
            // a genuine runtime-error abort inside the task. The abort
            // itself already printed its own diagnostic from the worker
            // thread at the moment it happened; this just makes sure the
            // awaiting caller ALSO gets a signal instead of a plain nil
            // indistinguishable from a legitimately-nil-returning task.
            runtimeWarning(vm, "Task %d did not complete successfully (canceled, killed, or aborted -- see any earlier error above).", id);
        }
        return result;
    }

    VM* owner = t->owner;
    if ((vm->abort_requested || vm->exit_requested) ||
        (owner->abort_requested || owner->exit_requested)) {
        return makeNil();
    }
    // A non-fatal warning, not runtimeError: reachable via a legitimate
    // race (TaskCancel racing the worker thread's own startup, before
    // Thread.active is even set) that this checkpoint chose not to paper
    // over with extra synchronization -- see vmBuiltinTaskCancel's comment.
    // Aborting the whole program for "the task never got a chance to store
    // anything" would be too harsh for an outcome a caller can reasonably
    // hit just by canceling promptly after spawn.
    runtimeWarning(vm, "Task %d has no stored result (already consumed, or canceled before it started).", id);
    return makeNil();
}

Value vmBuiltinTaskDone(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeBoolean(false);
    }
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_TASK) {
        runtimeError(vm, "TaskDone expects a single task argument.");
        return makeBoolean(false);
    }
    TaskObj* t = AS_TASK(args[0]);
    if (!t || !t->owner) {
        runtimeError(vm, "TaskDone received an invalid task.");
        return makeBoolean(false);
    }
    return makeBoolean(vmTaskIsDone(vm, t->threadId, t->generation));
}

// Cooperative, like vmThreadCancel itself: sets an atomic flag the worker's
// interpreter loop and job-pickup path check at safe points, not preemptive.
// Calling this immediately after TaskSpawn (before the worker thread has
// even reached its job-pickup code and set Thread.active) is a real,
// reachable race, not a hypothetical -- confirmed by this checkpoint's own
// stress fixtures -- and its outcome is simply "the job never really
// started," surfaced as TaskAwait returning nil with a warning rather than
// a stored result (see vmBuiltinTaskAwait's comment). This is considered
// correct, not a bug to fix: matches vmThreadCancel's existing contract for
// plain THREAD_CREATE handles today.
Value vmBuiltinTaskCancel(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeBoolean(false);
    }
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_TASK) {
        runtimeError(vm, "TaskCancel expects a single task argument.");
        return makeBoolean(false);
    }
    TaskObj* t = AS_TASK(args[0]);
    if (!t || !t->owner) {
        runtimeError(vm, "TaskCancel received an invalid task.");
        return makeBoolean(false);
    }
    return makeBoolean(vmTaskCancel(vm, t->threadId, t->generation));
}

// VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2):
// TYPE_CHANNEL builtins. Unlike TaskObj, a ChannelObj carries no owning VM
// -- see its comment in core/types.h -- so these builtins pass `vm` (the
// CALLING VM) straight through to vmChannelSend/Receive only so their
// blocking wait loops can poll cancellation/interrupt state, not to
// address the channel itself.
#define VM_CHANNEL_MAX_CAPACITY (1LL << 24)

Value vmBuiltinChannelCreate(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeNil();
    }
    if (arg_count != 1 || !isIntlikeType(VALUE_TYPE(args[0]))) {
        runtimeError(vm, "ChannelCreate expects a single integer capacity argument.");
        return makeNil();
    }
    long long capacity = asI64(args[0]);
    if (capacity < 1) {
        runtimeError(vm, "ChannelCreate requires capacity >= 1.");
        return makeNil();
    }
    // The buffer is allocated and initialised up front, so an absurd
    // capacity is refused here rather than exhausting memory (1e9 slots is
    // 16 GB) or overflowing the size computation.
    if (capacity > VM_CHANNEL_MAX_CAPACITY) {
        runtimeError(vm, "ChannelCreate capacity %lld exceeds the maximum of %lld.",
                     capacity, (long long)VM_CHANNEL_MAX_CAPACITY);
        return makeNil();
    }
    return makeChannel((size_t)capacity);
}

// Blocking; a true procedure (no meaningful return value on success).
// Raises a runtime error on a closed channel -- matching Go's "send on
// closed channel panics" convention, not a silently-tolerated no-op, since
// sending after close is a programming error, not a normal runtime state a
// caller polls for. A canceled/interrupted wait is NOT an error (same
// soft-outcome tolerance TaskCancel racing TaskAwait already has, see
// vmBuiltinTaskAwait's comment above): the value is simply not sent and
// the caller gets no result.
Value vmBuiltinChannelSend(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeVoid();
    }
    if (arg_count != 2 || VALUE_TYPE(args[0]) != TYPE_CHANNEL) {
        runtimeError(vm, "ChannelSend expects (channel, value).");
        return makeVoid();
    }
    ChannelObj* ch = AS_CHANNEL(args[0]);
    if (!ch) {
        runtimeError(vm, "ChannelSend received an invalid channel.");
        return makeVoid();
    }
    VmChannelStatus status = vmChannelSend(vm, ch, makeCopyOfValue(&args[1]));
    if (status == VM_CHANNEL_CLOSED) {
        runtimeError(vm, "ChannelSend: channel is closed.");
    }
    return makeVoid();
}

// Blocking; returns the received value, or nil if the channel is closed
// and drained, or the wait was canceled/interrupted -- same nil-overload
// tolerance TaskAwait already accepts for its own degenerate cases.
// Callers who need to disambiguate a legitimately-sent nil from "nothing
// more will ever arrive" can follow up with ChannelIsClosed (race-free:
// closed is monotonic, so a true result there stays true), or use
// ChannelTryReceive's fully-disambiguated record return instead.
Value vmBuiltinChannelReceive(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeNil();
    }
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_CHANNEL) {
        runtimeError(vm, "ChannelReceive expects a single channel argument.");
        return makeNil();
    }
    ChannelObj* ch = AS_CHANNEL(args[0]);
    if (!ch) {
        runtimeError(vm, "ChannelReceive received an invalid channel.");
        return makeNil();
    }
    Value result = makeNil();
    vmChannelReceive(vm, ch, &result);
    return result;
}

// Non-blocking. Returns 1 if sent, 0 if the buffer is currently full
// (channel still open -- try again later). Raises the same runtime error
// as ChannelSend on a closed channel, for the same reason.
Value vmBuiltinChannelTrySend(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeInt(0);
    }
    if (arg_count != 2 || VALUE_TYPE(args[0]) != TYPE_CHANNEL) {
        runtimeError(vm, "ChannelTrySend expects (channel, value).");
        return makeInt(0);
    }
    ChannelObj* ch = AS_CHANNEL(args[0]);
    if (!ch) {
        runtimeError(vm, "ChannelTrySend received an invalid channel.");
        return makeInt(0);
    }
    VmChannelStatus status = vmChannelTrySend(ch, makeCopyOfValue(&args[1]));
    if (status == VM_CHANNEL_CLOSED) {
        runtimeError(vm, "ChannelTrySend: channel is closed.");
        return makeInt(0);
    }
    return makeInt(status == VM_CHANNEL_OK ? 1 : 0);
}

// Non-blocking procedure: ChannelTryReceive(channel, var status, var
// outValue). Writes an integer status into `status` (1 = got a value, now
// in `outValue`; 0 = buffer momentarily empty, channel still open, try
// again later; -1 = closed and drained, nothing more will ever arrive) and
// the received value (nil if none) into `outValue` -- both genuine `var`
// output parameters, since a channel's payload can be ANY Value type
// (unlike HttpTryAwait's `out: mstream`, which works only because MStream
// is itself a heap handle mutated in place). Two earlier designs were
// tried and abandoned: a {ok, closed, value} record return doesn't work
// because Pascal's compiler requires a compile-time-known record shape for
// `.field` access, which a generic builtin's dynamically-shaped return
// can't provide; and a single `var outValue` with status as this call's
// ordinary return value doesn't work either, because the var-param
// compilation table below only applies when the call is compiled as a
// bare statement (return value discarded) -- exactly Val's/Str's own
// calling shape -- not inside an assignment/expression (confirmed by
// testing both, not assumed). Reusing Val's exact (input, var-out1,
// var-out2) shape, called as a bare statement
// (`ChannelTryReceive(ch, status, outValue);`), is what actually works;
// see compiler.c's per-builtin-name param-index table's
// "channeltryreceive" entry, which compiles both var arguments to
// TYPE_POINTER (the address of the caller's variable) instead of a
// by-value copy.
Value vmBuiltinChannelTryReceive(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeVoid();
    }
    if (arg_count != 3 || VALUE_TYPE(args[0]) != TYPE_CHANNEL ||
        VALUE_TYPE(args[1]) != TYPE_POINTER || VALUE_TYPE(args[2]) != TYPE_POINTER) {
        runtimeError(vm, "ChannelTryReceive expects (channel, var status, var outValue).");
        return makeVoid();
    }
    ChannelObj* ch = AS_CHANNEL(args[0]);
    if (!ch) {
        runtimeError(vm, "ChannelTryReceive received an invalid channel.");
        return makeVoid();
    }
    Value* outStatus = (Value*)AS_POINTER(args[1]);
    Value* outValue = (Value*)AS_POINTER(args[2]);
    Value received = makeNil();
    VmChannelStatus status = vmChannelTryReceive(ch, &received);
    int statusCode = (status == VM_CHANNEL_OK) ? 1 : (status == VM_CHANNEL_CLOSED ? -1 : 0);
    if (outStatus) {
        freeValue(outStatus);
        *outStatus = makeInt(statusCode);
    }
    if (outValue) {
        vmAssignCell(vm, outValue, &received);
    }
    freeValue(&received);
    return makeVoid();
}

// A true procedure. Idempotent: closing an already-closed channel is a
// harmless no-op, not an error -- deliberately NOT Go's "close of closed
// channel panics" convention, to avoid a whole new error case in this
// first checkpoint (vmChannelClose already sets `closed` unconditionally
// and re-broadcasts, which is safe either way).
Value vmBuiltinChannelClose(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeVoid();
    }
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_CHANNEL) {
        runtimeError(vm, "ChannelClose expects a single channel argument.");
        return makeVoid();
    }
    ChannelObj* ch = AS_CHANNEL(args[0]);
    if (!ch) {
        runtimeError(vm, "ChannelClose received an invalid channel.");
        return makeVoid();
    }
    vmChannelClose(ch);
    return makeVoid();
}

Value vmBuiltinChannelIsClosed(VM* vm, int arg_count, Value* args) {
    if (!vm) {
        return makeBoolean(true);
    }
    if (arg_count != 1 || VALUE_TYPE(args[0]) != TYPE_CHANNEL) {
        runtimeError(vm, "ChannelIsClosed expects a single channel argument.");
        return makeBoolean(true);
    }
    ChannelObj* ch = AS_CHANNEL(args[0]);
    return makeBoolean(vmChannelIsClosed(ch));
}

Value vmBuiltinThreadStats(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (!vm) {
        return makeEmptyArray(TYPE_RECORD, NULL);
    }
    if (arg_count != 0) {
        runtimeError(vm, "ThreadStats expects no arguments.");
        return makeEmptyArray(TYPE_RECORD, NULL);
    }

    VM* thread_vm = vm->threadOwner ? vm->threadOwner : vm;
    pthread_mutex_lock(&thread_vm->threadRegistryLock);
    int active_count = 0;
    for (size_t i = 1; i < thread_vm->threadsCommittedCount; ++i) {
        Thread *thread = &thread_vm->threads[i];
        const char *name = thread->name;
        bool include = thread->poolWorker || (name && *name && strstr(name, "pool") != NULL);
        if (atomic_load(&thread->inPool) && include && !thread->readyForReuse) {
            active_count++;
        }
    }
    if (active_count <= 0) {
        pthread_mutex_unlock(&thread_vm->threadRegistryLock);
        return makeEmptyArray(TYPE_RECORD, NULL);
    }

    int lower_bounds[1] = {0};
    int upper_bounds[1] = {active_count - 1};
    Value result = makeArrayND(1, lower_bounds, upper_bounds, TYPE_RECORD, NULL);
    int index = 0;
    for (size_t i = 1; i < thread_vm->threadsCommittedCount && index < active_count; ++i) {
        Thread* thread = &thread_vm->threads[i];
        const char *name = thread->name;
        bool include = thread->poolWorker || (name && *name && strstr(name, "pool") != NULL);
        if (!atomic_load(&thread->inPool) || thread->readyForReuse || !include) {
            continue;
        }
        Value entry = makeThreadStateRecord((int)i, thread);
        freeValue(&AS_ARRAY(result)[index]);
        AS_ARRAY(result)[index] = entry;
        index++;
    }
    pthread_mutex_unlock(&thread_vm->threadRegistryLock);
    return result;
}

Value vmBuiltinThreadStatsJson(VM* vm, int arg_count, Value* args) {
    (void)args;
    if (!vm) {
        return makeStringLen("", 0);
    }
    if (arg_count != 0) {
        runtimeError(vm, "ThreadStatsJson expects no arguments.");
        return makeStringLen("", 0);
    }

    VM *thread_vm = vm->threadOwner ? vm->threadOwner : vm;
    pthread_mutex_lock(&thread_vm->threadRegistryLock);

    JsonBuffer buffer = {0, 0, 0};
    bool ok = jsonBufferAppendFormat(&buffer, "[");
    int emitted = 0;
    for (size_t i = 1; i < thread_vm->threadsCommittedCount && ok; ++i) {
        Thread *thread = &thread_vm->threads[i];
        const char *thread_name = thread->name;
        bool include = thread->poolWorker || (thread_name && *thread_name && strstr(thread_name, "pool") != NULL);
        if (!atomic_load(&thread->inPool) || thread->readyForReuse || !include) {
            continue;
        }
        if (emitted > 0) {
            ok = jsonBufferAppendFormat(&buffer, ", ");
        }
        if (!ok) {
            break;
        }
        const char *name = (thread->name[0] != '\0') ? thread->name : "";
        bool reported_idle = thread->idle ||
                             thread->readyForReuse ||
                             (!atomic_load(&thread->active) && !thread->awaitingReuse && thread->currentJob == NULL);
        bool active = atomic_load(&thread->active);
        bool status_flag = thread->statusFlag;
        if ((frontendIsPascal() || frontendIsRea()) && include) {
            active = false;
            reported_idle = true;
            status_flag = false;
        }
        ok = jsonBufferAppendFormat(&buffer, "{\"id\": %d, \"name\": ", (int)i);
        if (ok) {
            ok = jsonAppendEscapedString(&buffer, name);
        }
        if (ok) {
            ok = jsonBufferAppendFormat(&buffer,
                                        ", \"active\": %s, \"idle\": %s, \"status_success\": %s, \"ready_for_reuse\": %s, \"pool_generation\": %d}",
                                        active ? "true" : "false",
                                        reported_idle ? "true" : "false",
                                        status_flag ? "true" : "false",
                                        thread->readyForReuse ? "true" : "false",
                                        thread->poolGeneration);
        }
        emitted++;
    }
    pthread_mutex_unlock(&thread_vm->threadRegistryLock);

    if (ok) {
        ok = jsonBufferAppendFormat(&buffer, "]");
    }

    Value result;
    if (!ok) {
        jsonBufferFree(&buffer);
        result = makeStringLen("[]", 2);
    } else {
        result = makeStringLen(buffer.data ? buffer.data : "", buffer.length);
        jsonBufferFree(&buffer);
    }
    return result;
}

int getBuiltinIDForCompiler(const char *name) {
    return getVmBuiltinID(name);
}

typedef struct {
    char *name;
    BuiltinRoutineType type;
} RegisteredBuiltin;

static RegisteredBuiltin* builtin_registry = NULL;
static int builtin_registry_count = 0;
static int builtin_registry_capacity = 0;
static pthread_once_t builtin_registration_once = PTHREAD_ONCE_INIT;

/*
 * Thread-safe builtin allowlist.
 *
 * Only builtins that are re-entrant and do not mutate global VM state may run
 * on worker threads. Audit new candidates carefully (no shared static buffers,
 * no implicit interaction with the interpreter state) before adding them to
 * this table.
 */
static pthread_once_t gThreadBuiltinAllowlistOnce = PTHREAD_ONCE_INIT;
static bool *gThreadBuiltinAllowlist = NULL;
static size_t gThreadBuiltinAllowlistCount = 0;
static const char *const kThreadBuiltinAllowlistNames[] = {
    "delay",
    "httprequest",
    "httprequesttofile",
    "httprequestasync",
    "httprequestasynctofile",
    "httptryawait",
    "httpawait",
    "httpisdone",
    "httpcancel",
    "httpgetasyncprogress",
    "httpgetasynctotal",
    "httpgetlastheaders",
    "httpgetheader",
    "httpclearheaders",
    "httpsetheader",
    "httpsetoption",
    "httperrorcode",
    "httplasterror",
    "apireceive",
    "apisend",
    "dnslookup"
};

static void initThreadBuiltinAllowlist(void) {
    gThreadBuiltinAllowlistCount = num_vm_builtins;
    if (gThreadBuiltinAllowlistCount == 0) {
        return;
    }

    gThreadBuiltinAllowlist = calloc(gThreadBuiltinAllowlistCount, sizeof(bool));
    if (!gThreadBuiltinAllowlist) {
        gThreadBuiltinAllowlistCount = 0;
        return;
    }

    const size_t count = sizeof(kThreadBuiltinAllowlistNames) / sizeof(kThreadBuiltinAllowlistNames[0]);
    for (size_t i = 0; i < count; ++i) {
        int id = getVmBuiltinID(kThreadBuiltinAllowlistNames[i]);
        if (id >= 0 && (size_t)id < gThreadBuiltinAllowlistCount) {
            gThreadBuiltinAllowlist[id] = true;
        }
    }
}

int pscalTaskTargetKind(const char *name) {
    if (!name || !*name) {
        return -1;
    }
    const char *engine_name = resolveBuiltinNameAlias(name);
    int id = engine_name ? getVmBuiltinID(engine_name) : -1;
    if (id < 0) {
        id = getVmBuiltinID(name);
    }
    if (id < 0 || !getVmBuiltinNameById(id)) {
        return -1;
    }
    return threadBuiltinIsAllowlisted(id) ? 1 : 0;
}

static bool threadBuiltinIsAllowlisted(int id) {
    if (id < 0) {
        return false;
    }

    pthread_once(&gThreadBuiltinAllowlistOnce, initThreadBuiltinAllowlist);
    if (!gThreadBuiltinAllowlist || gThreadBuiltinAllowlistCount == 0) {
        return false;
    }

    if ((size_t)id < gThreadBuiltinAllowlistCount) {
        return gThreadBuiltinAllowlist[id];
    }
    return false;
}

typedef struct {
    Symbol symbol;
    BuiltinRoutineType builtinType;
    int registryIndex;
} BuiltinTypeEntry;

static HashTable *builtinTypeHash = NULL;

static void destroyBuiltinTypeHashUnlocked(void) {
    if (!builtinTypeHash) {
        return;
    }
    freeHashTable(builtinTypeHash);
    builtinTypeHash = NULL;
}

static BuiltinRoutineType builtinRoutineTypeFromDecl(ASTNodeType declType) {
    return (declType == AST_FUNCTION_DECL)
               ? BUILTIN_TYPE_FUNCTION
               : BUILTIN_TYPE_PROCEDURE;
}

static void registerBuiltinFunctionLinear(const char *name, BuiltinRoutineType type) {
    if (!name) {
        return;
    }

    for (int i = 0; i < builtin_registry_count; ++i) {
        if (strcasecmp(name, builtin_registry[i].name) == 0) {
            builtin_registry[i].type = type;
            return;
        }
    }

    if (builtin_registry_count >= builtin_registry_capacity) {
        int new_capacity = builtin_registry_capacity < 64 ? 64 : builtin_registry_capacity * 2;
        RegisteredBuiltin* new_registry = realloc(builtin_registry, sizeof(RegisteredBuiltin) * new_capacity);
        if (!new_registry) {
            return;
        }
        builtin_registry = new_registry;
        builtin_registry_capacity = new_capacity;
    }

    char *dup_name = strdup(name);
    if (!dup_name) {
        return;
    }

    builtin_registry[builtin_registry_count].name = dup_name;
    builtin_registry[builtin_registry_count].type = type;
    builtin_registry_count++;
}

static BuiltinTypeEntry *lookupBuiltinTypeEntryUnlocked(const char *canonical_name) {
    if (!builtinTypeHash || !canonical_name || !*canonical_name) {
        return NULL;
    }

    Symbol *sym = hashTableLookup(builtinTypeHash, canonical_name);
    if (!sym) {
        return NULL;
    }
    return (BuiltinTypeEntry *)sym;
}

static bool ensureBuiltinTypeHashUnlocked(void) {
    if (builtinTypeHash) {
        return true;
    }

    builtinTypeHash = createHashTable();
    if (!builtinTypeHash) {
        return false;
    }

    for (int i = 0; i < builtin_registry_count; ++i) {
        char canonical[MAX_SYMBOL_LENGTH];
        if (!canonicalizeBuiltinName(builtin_registry[i].name, canonical, sizeof(canonical))) {
            continue;
        }

        BuiltinTypeEntry *entry = calloc(1, sizeof(*entry));
        if (!entry) {
            destroyBuiltinTypeHashUnlocked();
            return false;
        }

        entry->symbol.name = strdup(canonical);
        if (!entry->symbol.name) {
            free(entry);
            destroyBuiltinTypeHashUnlocked();
            return false;
        }
        entry->symbol.is_alias = true;
        entry->builtinType = builtin_registry[i].type;
        entry->registryIndex = i;
        hashTableInsert(builtinTypeHash, &entry->symbol);
    }

    return true;
}

static void registerBuiltinFunctionUnlocked(const char *name,
        ASTNodeType declType,
        const char* unit_context_name_param_for_addproc) {
    (void)unit_context_name_param_for_addproc;
    if (!name) {
        return;
    }

    BuiltinRoutineType builtinType = builtinRoutineTypeFromDecl(declType);

    char canonical[MAX_SYMBOL_LENGTH];
    if (!canonicalizeBuiltinName(name, canonical, sizeof(canonical))) {
        registerBuiltinFunctionLinear(name, builtinType);
        return;
    }

    if (!ensureBuiltinTypeHashUnlocked()) {
        registerBuiltinFunctionLinear(name, builtinType);
        return;
    }

    BuiltinTypeEntry *existing = lookupBuiltinTypeEntryUnlocked(canonical);
    if (existing) {
        existing->builtinType = builtinType;
        if (existing->registryIndex >= 0 && existing->registryIndex < builtin_registry_count) {
            builtin_registry[existing->registryIndex].type = builtinType;
        }
        return;
    }

    if (builtin_registry_count >= builtin_registry_capacity) {
        int new_capacity = builtin_registry_capacity < 64 ? 64 : builtin_registry_capacity * 2;
        RegisteredBuiltin* new_registry = realloc(builtin_registry, sizeof(RegisteredBuiltin) * new_capacity);
        if (!new_registry) {
            return;
        }
        builtin_registry = new_registry;
        builtin_registry_capacity = new_capacity;
    }

    BuiltinTypeEntry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        destroyBuiltinTypeHashUnlocked();
        registerBuiltinFunctionLinear(name, builtinType);
        return;
    }

    entry->symbol.name = strdup(canonical);
    if (!entry->symbol.name) {
        free(entry);
        destroyBuiltinTypeHashUnlocked();
        registerBuiltinFunctionLinear(name, builtinType);
        return;
    }

    char *dup_name = strdup(name);
    if (!dup_name) {
        free(entry->symbol.name);
        free(entry);
        return;
    }

    int index = builtin_registry_count;
    builtin_registry[index].name = dup_name;
    builtin_registry[index].type = builtinType;
    builtin_registry_count++;

    entry->symbol.is_alias = true;
    entry->builtinType = builtinType;
    entry->registryIndex = index;
    hashTableInsert(builtinTypeHash, &entry->symbol);
}

void registerBuiltinFunction(const char *name, ASTNodeType declType, const char* unit_context_name_param_for_addproc) {
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);
    registerBuiltinFunctionUnlocked(name, declType, unit_context_name_param_for_addproc);
    pthread_mutex_unlock(&builtin_registry_mutex);
}

int isBuiltin(const char *name) {
    if (!name) {
        return 0;
    }

    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);

    int result = 0;
    char canonical[MAX_SYMBOL_LENGTH];
    // While the hash exists it holds every registered name, so a miss there
    // is final; the linear scan (a strcasecmp per registered builtin, on
    // every miss) is only for when the hash could not be built.
    bool hashed = canonicalizeBuiltinName(name, canonical, sizeof(canonical)) && ensureBuiltinTypeHashUnlocked();
    if (hashed) {
        result = lookupBuiltinTypeEntryUnlocked(canonical) != NULL;
    }

    if (!result && !hashed) {
        for (int i = 0; i < builtin_registry_count; ++i) {
            if (strcasecmp(name, builtin_registry[i].name) == 0) {
                result = 1;
                break;
            }
        }
    }

    pthread_mutex_unlock(&builtin_registry_mutex);

    if (!result) {
        result = getVmBuiltinID(name) != -1;
    } else {
        int id = builtinIdAsRegistered(name);
        /* A shell command (cat, sum, [) is no builtin of a language's, and
         * Pascal's Delete or Move is no builtin of the others'. */
        if (shellViewOfId(id) == SHELL_VIEW_ONLY || vmBuiltinHiddenFromFrontend(id) ||
            (id < 0 && languageOnlyNameHiddenFromFrontend(name))) {
            result = 0;
        }
    }

    return result;
}

BuiltinRoutineType getBuiltinType(const char *name) {
    if (!name) {
        return BUILTIN_TYPE_NONE;
    }

    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);

    BuiltinRoutineType result = BUILTIN_TYPE_NONE;
    char canonical[MAX_SYMBOL_LENGTH];
    // See isBuiltin: the linear scan only stands in for a missing hash.
    bool hashed = canonicalizeBuiltinName(name, canonical, sizeof(canonical)) && ensureBuiltinTypeHashUnlocked();
    if (hashed) {
        BuiltinTypeEntry *entry = lookupBuiltinTypeEntryUnlocked(canonical);
        if (entry) {
            result = entry->builtinType;
        }
    }

    if (result == BUILTIN_TYPE_NONE && !hashed) {
        for (int i = 0; i < builtin_registry_count; ++i) {
            if (strcasecmp(name, builtin_registry[i].name) == 0) {
                result = builtin_registry[i].type;
                break;
            }
        }
    }

    pthread_mutex_unlock(&builtin_registry_mutex);

    return result;
}

static void populateBuiltinRegistry(void) {
    pthread_once(&builtin_registry_once, initBuiltinRegistryMutex);
    pthread_mutex_lock(&builtin_registry_mutex);
    /*
     * Core numeric conversion helpers.  These mirror the small "C-like"
     * casting helpers exposed by several front ends (Rea, CLike, etc.).
     * Historically each front end registered these manually which made the
     * setup fragile—forgetting to do so caused the compiler to fall back to
     * emitting indirect calls and the VM would later report missing globals
     * such as "float".  Register them here so every front end shares the
     * same canonical metadata and the compiler can always resolve their
     * routine types.
     */
    registerBuiltinFunctionUnlocked("int",    AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("double", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("float",  AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("char",   AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("bool",   AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("byte",   AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("toint",    AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("todouble", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("tofloat",  AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("tochar",   AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("tobool",   AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("tobyte",   AST_FUNCTION_DECL, NULL);

    /* General built-in functions and procedures */
    // Rea/CLike: object allocation helper
    registerBuiltinFunctionUnlocked("newobj", AST_FUNCTION_DECL, NULL);
    /* Pascal's standard routines; only Pascal sees them (languageOnlyBuiltins). */
    registerBuiltinFunctionUnlocked("Delete", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Insert", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Assigned", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("GetTickCount", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("GetTickCount64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Frac", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Concat", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Lo", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Hi", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HexStr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BinStr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RunError", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Assert", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Move", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FillChar", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FillByte", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FillWord", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FillDWord", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FillQWord", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("IndexByte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("IndexChar", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("IndexChar0", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("IndexWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("IndexDWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("IndexQWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareByte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareChar", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareChar0", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareDWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ReallocMem", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ReadStr", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_at_exit", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_array", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_row_pointer", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_exit_done", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_find_names", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_file_info", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_local_seconds", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsfByte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsfWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsfDWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsfQWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsrByte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsrWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsrDWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BsrQWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RolByte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RolWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RolDWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RolQWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RorByte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RorWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RorDWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RorQWord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SarShortInt", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SarSmallInt", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SarLongInt", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SarInt64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("PopCnt", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SwapEndian", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_element_pointer", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_value_array", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_to_pointer", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_pointer_value", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_interior_refs", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_overflow_checks", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_addr_one_past", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareText", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CompareStr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("AnsiCompareText", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("AnsiCompareStr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SysErrorMessage", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_view_pointer", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_float_to_str_f", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_shift", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("IfThen", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_fmt_settings", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_qarith", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_range", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_randseed", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_mt_random", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_mt_random_real", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_open_array_value", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_chars_of_text", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChDir", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_to_pchar", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_pchar_to_string", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strpas", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strlen", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strcopy", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strpcopy", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strlcopy", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strplcopy", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strcat", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strcomp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("stricomp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strlcomp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strlicomp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strend", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strscan", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strpos", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strupper", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strlower", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strnew", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("stralloc", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strdispose", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("GetCurrentThreadId", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("WaitForThreadTerminate", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CloseThread", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadSwitch", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedIncrement", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedDecrement", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedExchange", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedExchangeAdd", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedCompareExchange", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedIncrement64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedDecrement64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedExchange64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedExchangeAdd64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InterlockedCompareExchange64", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BeginThread", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InitCriticalSection", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("EnterCriticalSection", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("LeaveCriticalSection", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("DoneCriticalSection", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pascal_to_ordinal", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Pred", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_try_enter", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_iocheck", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_sysutils_on", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_ansi_index", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_exc_errorcode", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_try_leave", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_raise_check", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_raise_unwind", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_format_field", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Eoln", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SeekEof", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SeekEoln", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("GetMem", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("AllocMem", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("FreeMem", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("SetTextBuf", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FileRead", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__pas_md5_into", AST_FUNCTION_DECL, NULL);
    /* CLike's and Rea's string insert/delete (languageOnlyBuiltins). */
    registerBuiltinFunctionUnlocked("strinsert", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("strdelete", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Abs", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("apiReceive", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("apiSend", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpSession", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpClose", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpSetHeader", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpClearHeaders", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpSetOption", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpRequest", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpRequestToFile", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpRequestAsync", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpRequestAsyncToFile", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpIsDone", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpTryAwait", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpCancel", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpGetAsyncProgress", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpGetAsyncTotal", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpAwait", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpLastError", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpGetLastHeaders", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpErrorCode", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HttpGetHeader", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("DnsLookup", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketAccept", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketBind", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketBindAddr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketClose", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketConnect", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketCreate", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketLastError", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketListen", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketPoll", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketReceive", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketSend", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketSetBlocking", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("SocketPeerAddr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Append", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ArcCos", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ArcSin", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ArcTan", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ArcTan2", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("atan2", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Assign", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("AssignFile", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Beep", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Byte", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Ceil", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Chr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Close", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("CloseFile", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ClrEol", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Copy", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Cos", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Cosh", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Cotan", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("CursorOff", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("CursorOn", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Dec", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Delay", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("DelLine", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Dispose", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosExec", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosFindfirst", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosFindnext", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosGetenv", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosGetfattr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosMkdir", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosRmdir", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosGetdate", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("dosGettime", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("EOF", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("exec", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Exit", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Exp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("findFirst", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("findNext", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Floor", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("getDate", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("getEnv", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("getEnvInt", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("getFAttr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("getTime", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Halt", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("HideCursor", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("High", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("HighVideo", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Inc", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("InsLine", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("IntToStr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("InvertColors", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("IOResult", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("KeyPressed", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Length", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SetLength", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("SizeOf", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Ln", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Log10", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Low", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Max", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Min", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("clamp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("mkDir", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamCreate", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamFree", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamFromString", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamLoadFromFile", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamSaveToFile", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamAppendByte", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("MStreamBuffer", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("New", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("NormalColors", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Ord", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Odd", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ParamCount", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ParamStr", AST_FUNCTION_DECL, NULL);
    /* A routine in every build: it reads the terminal, and SDL's keys where there are any. */
    registerBuiltinFunctionUnlocked("PollKeyAny", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("PopScreen", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Pos", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Power", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("pow", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("PushScreen", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("QuitRequested", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Random", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Randomize", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ReadKey", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Real", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Format", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("FormatFloat", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("RealToStr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Rename", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Erase", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Reset", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("RestoreCursor", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Rewrite", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("rmDir", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Round", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("SaveCursor", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ScreenCols", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ScreenRows", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ShowCursor", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Sin", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Sinh", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Sqr", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Sqrt", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Str", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Succ", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Tan", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Tanh", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("GotoXY", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BoldText", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BIBoldText", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BlinkText", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BIBlinkText", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("UnderlineText", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BIUnderlineText", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("LowVideo", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BILowVideo", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("NormVideo", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BINormVideo", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ClrScr", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BIClrScr", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("TermBackground", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("TextBackground", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("TextBackgroundE", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("TextColor", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("TextColorE", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Trunc", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("UpCase", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BytecodeVersion", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Val", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ValReal", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("VMVersion", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Window", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Write", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("WhereX", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BIWhereX", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("WhereY", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BIWhereY", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("printf", AST_FUNCTION_DECL, NULL); // special-case handled by compiler
    registerBuiltinFunctionUnlocked("CreateThread", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("WaitForThread", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadSpawnBuiltin", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadGetResult", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadGetStatus", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadPoolSubmit", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadSetName", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadLookup", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadPause", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadResume", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadCancel", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadStats", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ThreadStatsJson", AST_FUNCTION_DECL, NULL);
    // VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1)
    registerBuiltinFunctionUnlocked("TaskSpawn", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("TaskAwait", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("TaskDone", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("TaskCancel", AST_FUNCTION_DECL, NULL);
    // VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2)
    registerBuiltinFunctionUnlocked("ChannelCreate", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChannelSend", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChannelReceive", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChannelTrySend", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChannelTryReceive", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChannelClose", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ChannelIsClosed", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("BlockRead", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("BlockWrite", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FileSize", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Seek", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("FilePos", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("mutex", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("rcmutex", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("lock", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("unlock", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("destroy", AST_PROCEDURE_DECL, NULL);

    // Additional registrations to ensure CLike builtins are classified correctly
    registerBuiltinFunctionUnlocked("Fopen", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Fclose", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("Fprintf", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Fflush", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Read", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("ReadLn", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__scanf", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_alloc", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_typed", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_free", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_realloc", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_memcpy", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_memset", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_memcmp", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_element", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_permute", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_text", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_sprintf", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_fopen", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_file", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_fgets", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_fread", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_fwrite", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_number", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_real", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_math", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_clock", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_errno", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__cl_scan", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rea_throw", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rea_caught", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rea_thrown", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rea_rethrow", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rea_index_first", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rea_index_last", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__remove", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("__rename", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("DeLine", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("DelLine", AST_PROCEDURE_DECL, NULL);
    registerBuiltinFunctionUnlocked("JsonGet", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("ToUpper", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("Trim", AST_FUNCTION_DECL, NULL);
    registerBuiltinFunctionUnlocked("toupper", AST_FUNCTION_DECL, NULL);

    /* Allow externally linked modules to add more builtins. */
    registerExtendedBuiltins();
    /* CLike-style cast helper synonyms to avoid keyword collisions */
    registerVmBuiltin("toint",    vmBuiltinToInt,    BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("todouble", vmBuiltinToDouble, BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("tofloat",  vmBuiltinToFloat,  BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("tochar",   vmBuiltinToChar,   BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("tobool",   vmBuiltinToBool,   BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("tobyte",   vmBuiltinToByte,   BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("mstreamfromstring", vmBuiltinMstreamFromString, BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("stringofchar", vmBuiltinStringOfChar, BUILTIN_TYPE_FUNCTION, NULL, FX_PURE);
    registerVmBuiltin("flush", vmBuiltinFflush, BUILTIN_TYPE_PROCEDURE, "Flush", FX_IO);
    registerVmBuiltin("aether_read_line", vmBuiltinReadLine, BUILTIN_TYPE_FUNCTION, NULL, FX_IO);
    registerVmBuiltin("aether_read_all_stdin", vmBuiltinReadAllStdin, BUILTIN_TYPE_FUNCTION, NULL, FX_IO);
    registerVmBuiltin("aether_guard_stop", vmBuiltinAetherGuardStop, BUILTIN_TYPE_PROCEDURE, NULL, FX_PURE);
    pthread_mutex_unlock(&builtin_registry_mutex);
}
void registerAllBuiltins(void) {
    pthread_once(&builtin_registration_once, populateBuiltinRegistry);
}
