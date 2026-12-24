/* log.c -- stderr and stdout through a ring that a helper thread writes to the memory card
 *
 * From vita_main.c of DestroyAllHumans2-Vita (MIT), unchanged.
 */

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <reent.h>
/* Build 110: no lock and no system call on the writing side any more. 109-1 timed it: a log line cost its
 * writer 1.2 ms at boot ([LOGTEST]: 10 lines 12 ms) and 3-5 ms in play -- the GPU thread's [FPS] report
 * took 50-80 ms, the [PB] report 100-140 ms, each a frame of 100+ ms for the player every 5 and 10 s.
 * Each write took a pthread mutex (a kernel object here) and woke the writer thread on core 3 with
 * sceKernelSignalSema; a writer on core 3 preempted while holding the mutex held up every other.
 * Now: a spin lock around the copy alone (a microsecond; a holder preempted inside it is waited for with
 * short sleeps), and the writer thread looks for new text every 20 ms on its own. */
#define LOGR_SIZE (512u * 1024u)                 /* a power of two */
typedef struct { char buf[LOGR_SIZE]; volatile uint32_t w, r; uint32_t dropped; } LogRing;
static LogRing s_logr[2];                        /* [0] stdout (fd 1), [1] stderr (fd 2) */
static volatile uint32_t s_log_spin;
static pthread_mutex_t s_log_drain_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_log_async;
/* Build 114: the descriptors stdout and stderr really write to. freopen() gives boot.log and boot_stdout.log
 * descriptors of their own (not 1 and 2), so from build 48 on the ring only ever caught fds 1/2 -- which
 * nothing wrote to -- and every log line went to the memory card synchronously, 1-5 ms each, on whatever
 * thread printed it (113-1: [LOGTEST] "10 straight into the ring" never reached boot.log). */
static int s_log_fd[2] = { 1, 2 };
static inline int log_ring_of(int fd) { return fd == s_log_fd[1] ? 2 : fd == s_log_fd[0] ? 1 : 0; }
extern _ssize_t __real__write_r(struct _reent *r, int fd, const void *buf, size_t n);
extern void __real__exit(int code) __attribute__((noreturn));
extern void __real_abort(void) __attribute__((noreturn));

static inline void log_lock(void)
{
    unsigned spins = 0;
    while (__atomic_exchange_n(&s_log_spin, 1u, __ATOMIC_ACQUIRE)) {
        if (++spins > 200u) { sceKernelDelayThread(50); spins = 0; }   /* the holder was preempted */
    }
}
static inline void log_unlock(void) { __atomic_store_n(&s_log_spin, 0u, __ATOMIC_RELEASE); }

static void log_push(int fd, const void *buf, size_t n)
{
    LogRing *L = &s_logr[fd - 1];
    uint32_t w, room, k, i;
    log_lock();
    w = L->w;
    room = LOGR_SIZE - (w - L->r);
    k = n < room ? (uint32_t)n : room;
    for (i = 0; i < k; ) {
        uint32_t at = (w + i) % LOGR_SIZE, len = k - i;
        if (len > LOGR_SIZE - at) len = LOGR_SIZE - at;
        memcpy(L->buf + at, (const char *)buf + i, len);
        i += len;
    }
    __atomic_store_n(&L->w, w + k, __ATOMIC_RELEASE);
    L->dropped += (uint32_t)n - k;
    log_unlock();
}

_ssize_t __wrap__write_r(struct _reent *r, int fd, const void *buf, size_t n)
{
    const int ring = s_log_async ? log_ring_of(fd) : 0;
    if (!ring)
        return __real__write_r(r, fd, buf, n);
    log_push(ring, buf, n);
    return (_ssize_t)n;
}

/* Build 112: printing to stderr / stdout no longer goes through newlib's stdio at all. 111-1: with the
 * writing side of the ring free of locks and system calls, a log line still cost 1.1 ms at boot and
 * ~4.6 ms in play ([FPS] report 73-82 ms, [PB] 110-128 ms) -- the time is in newlib's FILE path on the
 * way to the ring, not in the ring. fprintf & co. on fds 1/2 are formatted here with vsnprintf (no FILE)
 * and copied into the ring (-Wl,--wrap=fprintf,vfprintf,printf,vprintf,fputs,puts,fwrite,fputc,putchar);
 * every other stream goes to newlib as before. [LOGTEST] at boot times both ways. */
#include <stdarg.h>
extern int __real_vfprintf(FILE *f, const char *fmt, va_list ap);
extern int __real_fprintf(FILE *f, const char *fmt, ...);
extern int __real_fputs(const char *s, FILE *f);
extern int __real_puts(const char *s);
extern size_t __real_fwrite(const void *p, size_t sz, size_t n, FILE *f);
extern int __real_fputc(int c, FILE *f);
extern int __real_putchar(int c);
/* (kept visible: under LTO the linker's --wrap references reach these only after the IR is optimised) */
#define WRAPFN __attribute__((used, externally_visible))
static inline int log_fd(FILE *f)
{
    int fd;
    if (!s_log_async || !f) return 0;
    fd = f->_file;
    return log_ring_of(fd);
}
WRAPFN int __wrap_vfprintf(FILE *f, const char *fmt, va_list ap)
{
    const int fd = log_fd(f);
    char b[768];
    va_list ap2;
    int n;
    if (!fd) return __real_vfprintf(f, fmt, ap);
    va_copy(ap2, ap);
    n = vsnprintf(b, sizeof b, fmt, ap);
    if (n >= 0) {
        if ((size_t)n < sizeof b) log_push(fd, b, (size_t)n);
        else {
            char *h = (char *)malloc((size_t)n + 1);
            if (h) { vsnprintf(h, (size_t)n + 1, fmt, ap2); log_push(fd, h, (size_t)n); free(h); }
            else log_push(fd, b, sizeof b - 1);
        }
    }
    va_end(ap2);
    return n;
}
WRAPFN int __wrap_fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __wrap_vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
WRAPFN int __wrap_vprintf(const char *fmt, va_list ap) { return __wrap_vfprintf(stdout, fmt, ap); }
WRAPFN int __wrap_printf(const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __wrap_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}
WRAPFN int __wrap_fputs(const char *str, FILE *f)
{
    const int fd = log_fd(f);
    if (!fd) return __real_fputs(str, f);
    log_push(fd, str, strlen(str));
    return 1;
}
WRAPFN int __wrap_puts(const char *str)
{
    const int fd = log_fd(stdout);
    if (!fd) return __real_puts(str);
    log_push(fd, str, strlen(str));
    log_push(fd, "\n", 1);
    return 1;
}
WRAPFN size_t __wrap_fwrite(const void *p, size_t sz, size_t n, FILE *f)
{
    const int fd = log_fd(f);
    if (!fd) return __real_fwrite(p, sz, n, f);
    log_push(fd, p, sz * n);
    return n;
}
WRAPFN int __wrap_fputc(int c, FILE *f)
{
    const int fd = log_fd(f);
    char ch = (char)c;
    if (!fd) return __real_fputc(c, f);
    log_push(fd, &ch, 1);
    return (unsigned char)c;
}
WRAPFN int __wrap_putchar(int c)
{
    const int fd = log_fd(stdout);
    char ch = (char)c;
    if (!fd) return __real_putchar(c);
    log_push(fd, &ch, 1);
    return (unsigned char)c;
}

static void log_drain(void)
{
    pthread_mutex_lock(&s_log_drain_lock);
    for (int f = 0; f < 2; f++) {
        LogRing *L = &s_logr[f];
        uint32_t w = __atomic_load_n(&L->w, __ATOMIC_ACQUIRE), r = L->r, d;
        while (r != w) {
            uint32_t at = r % LOGR_SIZE, len = w - r;
            if (len > LOGR_SIZE - at) len = LOGR_SIZE - at;
            __real__write_r(_REENT, s_log_fd[f], L->buf + at, len);
            r += len;
            __atomic_store_n(&L->r, r, __ATOMIC_RELEASE);
        }
        if (L->dropped) {
            char m[80];
            log_lock();
            d = L->dropped; L->dropped = 0;
            log_unlock();
            int k = snprintf(m, sizeof m, "[LOG] %u bytes of log dropped (the memory card was slow)\n", (unsigned)d);
            __real__write_r(_REENT, s_log_fd[f], m, (size_t)k);
        }
    }
    pthread_mutex_unlock(&s_log_drain_lock);
}

/* The writer runs on the helpers' core (3) at its default priority, as before build 108. (108 put it on
 * core 0 at the lowest priority: there the GL queue's thread and vitaGL's collector kept it off the CPU
 * from the moment vitaGL started, and 108-2's log stopped at "[MEM] before vitaGL" when the Vita fell
 * off Wi-Fi a few seconds later -- the last lines a run has are the ones that matter most.)
 * It also keeps the system from dimming the screen or suspending (sceKernelPowerTick every 5 s; the
 * GPU thread did that inside its [FPS] report until build 108).
 * fifastreet: every timer, not only the one of the suspension: the lock screen came up over a running
 * match and kept the buttons, with the game still drawing under it. */
static void *log_thread(void *arg)
{
    uint64_t tick = 0;
    (void)arg;
    for (;;) {
        sceKernelDelayThread(20 * 1000);
        if (s_logr[0].w != s_logr[0].r || s_logr[1].w != s_logr[1].r || s_logr[0].dropped || s_logr[1].dropped)
            log_drain();
        {
            const uint64_t now = sceKernelGetProcessTimeWide();
            if (now - tick >= 5000000u) {
                tick = now;
                sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
            }
        }
    }
    return NULL;
}

/* everything logged so far, on the card (the calling thread writes it) */
void vita_log_sync(void)
{
    if (s_log_async) log_drain();
}
void __wrap__exit(int code) { vita_log_sync(); __real__exit(code); }
void __wrap_abort(void) { vita_log_sync(); __real_abort(); }

void vita_log_start(void)
{
    extern int xbox_host_thread_start(void *(*fn)(void *), void *arg, int role, size_t stack);
    s_log_fd[0] = fileno(stdout);    /* (build 114: freopen's descriptors) */
    s_log_fd[1] = fileno(stderr);
    if (s_log_fd[0] == s_log_fd[1]) s_log_fd[0] = -1;
    s_log_async = 1;                 /* before the thread: its own first lines are queued */
    if (xbox_host_thread_start(log_thread, NULL, 1 /* helper core */, 16 * 1024) != 0) {
        s_log_async = 0;
        return;
    }
    atexit(vita_log_sync);
}

