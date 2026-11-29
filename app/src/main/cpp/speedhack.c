// speedhack (constant time multiplier, wait functions included) + periodic hitch, for YOUR OWN game.
// No network code, no logging.
// Link: shadowhook, pthread, m
#define _GNU_SOURCE
#include <sys/time.h>
#include <sys/select.h>
#include <sys/poll.h>
#include <sys/epoll.h>
#include <signal.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include "shadowhook.h"

// ---------------- Settings (can also be overridden with -D flags) ----------------
#ifndef SPEED
#define SPEED 30.0        // time multiplier (1.0 = normal, i.e. off). Try 1.5 / 2.0 / 3.0
#endif
// Periodic hitch: HITCH_AFTER_SEC after the first clock read, and then every HITCH_EVERY_SEC of
// REAL time, every clock jumps forward by HITCH_MS at once (one single frame reports that much
// delta time), then time resumes normally. HITCH_MS 0 = off. HITCH_EVERY_SEC 0 = one-shot only.
#ifndef HITCH_AFTER_SEC
#define HITCH_AFTER_SEC 0.1
#endif
#ifndef HITCH_EVERY_SEC
#define HITCH_EVERY_SEC 0.1
#endif
#ifndef HITCH_MS
#define HITCH_MS        -1000
#endif

typedef int (*CLOCK_GETTIME)(clockid_t, struct timespec *);
typedef int (*GETTIMEOFDAY)(struct timeval *, struct timezone *);
typedef int (*USLEEP)(useconds_t);
typedef int (*NANOSLEEP)(const struct timespec *, struct timespec *);
typedef int (*CLOCK_NANOSLEEP)(clockid_t, int, const struct timespec *, struct timespec *);
typedef unsigned int (*SLEEP)(unsigned int);
typedef int (*PTHREAD_COND_TIMEDWAIT)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
typedef int (*PTHREAD_COND_CLOCKWAIT)(pthread_cond_t *, pthread_mutex_t *, clockid_t, const struct timespec *);
typedef int (*SEM_TIMEDWAIT)(sem_t *, const struct timespec *);
typedef int (*SELECT)(int, fd_set *, fd_set *, fd_set *, struct timeval *);
typedef int (*POLL)(struct pollfd *, nfds_t, int);
typedef int (*PPOLL)(struct pollfd *, nfds_t, const struct timespec *, const sigset_t *);
typedef int (*EPOLL_WAIT)(int, struct epoll_event *, int, int);
typedef int (*EPOLL_PWAIT)(int, struct epoll_event *, int, int, const sigset_t *);

static CLOCK_GETTIME real_clock_gettime;
static GETTIMEOFDAY real_gettimeofday;
static USLEEP real_usleep;
static NANOSLEEP real_nanosleep;
static CLOCK_NANOSLEEP real_clock_nanosleep;
static SLEEP real_sleep;
static PTHREAD_COND_TIMEDWAIT real_pthread_cond_timedwait;
static PTHREAD_COND_CLOCKWAIT real_pthread_cond_clockwait; // API 30+ only: stays NULL if absent
static SEM_TIMEDWAIT real_sem_timedwait;
static SELECT real_select;
static POLL real_poll;
static PPOLL real_ppoll;
static EPOLL_WAIT real_epoll_wait;
static EPOLL_PWAIT real_epoll_pwait;
static __thread int g_wait_busy = 0; // guard: some of these call each other internally

// Every clock is anchored at the SAME instant, then runs at SPEED x real time,
// so all clock types stay consistent with each other.
// After init the anchors are read-only, so clock reads take NO lock (UE4 reads the clock
// thousands of times per frame from many threads; a global mutex would hurt FPS).
typedef struct { clockid_t id; int64_t real0, fake0; } Clk;
enum { C_MONO, C_BOOT, C_REAL, C_RAW, C_MONO_C, C_REAL_C, C_N };
static Clk clk[C_N] = {
    {CLOCK_MONOTONIC, 0, 0}, {CLOCK_BOOTTIME, 0, 0}, {CLOCK_REALTIME, 0, 0},
    {CLOCK_MONOTONIC_RAW, 0, 0}, {CLOCK_MONOTONIC_COARSE, 0, 0}, {CLOCK_REALTIME_COARSE, 0, 0},
};
static const double g_speed = SPEED;
static atomic_int g_tinit = 0;
static pthread_mutex_t g_tlock = PTHREAD_MUTEX_INITIALIZER; // used for init only
static int64_t g_hitch_first = 0; // real CLOCK_MONOTONIC ns of the first hitch (set at init)
#define HITCH_NS ((int64_t)HITCH_MS * 1000000LL)
#define EVERY_NS ((int64_t)HITCH_EVERY_SEC * 1000000000LL)

static int64_t ts_ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }
static void ns_ts(int64_t ns, struct timespec *t) {
    if (ns < 0) ns = 0;
    t->tv_sec = ns / 1000000000LL;
    t->tv_nsec = ns % 1000000000LL;
}
static int64_t mono_now(void) {
    struct timespec t;
    real_clock_gettime(CLOCK_MONOTONIC, &t);
    return ts_ns(&t);
}

static int ensure_init(void) { // returns 0 if the real clock isn't available yet
    if (atomic_load_explicit(&g_tinit, memory_order_acquire)) return 1;
    if (!real_clock_gettime) return 0;
    pthread_mutex_lock(&g_tlock);
    if (!atomic_load_explicit(&g_tinit, memory_order_relaxed)) {
        for (int i = 0; i < C_N; i++) {
            struct timespec t;
            if (real_clock_gettime(clk[i].id, &t) == 0)
                clk[i].real0 = clk[i].fake0 = ts_ns(&t);
        }
        g_hitch_first = mono_now() + (int64_t)HITCH_AFTER_SEC * 1000000000LL;
        atomic_store_explicit(&g_tinit, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_tlock);
    return 1;
}

// Total hitch time accumulated at real monotonic instant `mono`. It is a pure function of real
// time, so every thread and every clock sees the same jump at the same moment, and it can never
// go backwards (no locks, no shared state to race on).
static int64_t hitch_ns(int64_t mono) {
#if HITCH_MS > 0
    if (mono < g_hitch_first) return 0;
#if HITCH_EVERY_SEC > 0
    return (1 + (mono - g_hitch_first) / EVERY_NS) * HITCH_NS;
#else
    return HITCH_NS;
#endif
#else
    (void)mono;
    return 0;
#endif
}

static int64_t fake_ns(int i, int64_t real_ns) { // init must be done
    // Hitch schedule lives on real CLOCK_MONOTONIC (real_ns may belong to another clock, e.g.
    // REALTIME, which has a different epoch).
    int64_t mono = (clk[i].id == CLOCK_MONOTONIC) ? real_ns : mono_now();
    return clk[i].fake0 + (int64_t)((double)(real_ns - clk[i].real0) * g_speed) + hitch_ns(mono);
}

static int clk_index(clockid_t id) {
    switch (id) {
        case CLOCK_MONOTONIC:        return C_MONO;
        case CLOCK_BOOTTIME:         return C_BOOT;
        case CLOCK_REALTIME:         return C_REAL;
        case CLOCK_MONOTONIC_RAW:    return C_RAW;
        case CLOCK_MONOTONIC_COARSE: return C_MONO_C;
        case CLOCK_REALTIME_COARSE:  return C_REAL_C;
        default:                     return -1;
    }
}

int new_clock_gettime(clockid_t id, struct timespec *tp) {
    if (!real_clock_gettime) return -1;
    struct timespec c;
    int r = real_clock_gettime(id, &c);
    if (r != 0 || !tp) return r;
    int i = clk_index(id);
    if (i < 0 || !ensure_init()) { *tp = c; return r; }
    ns_ts(fake_ns(i, ts_ns(&c)), tp);
    return r;
}

int new_gettimeofday(struct timeval *tv, struct timezone *tz) {
    if (!real_gettimeofday) return -1;
    struct timeval c;
    int r = real_gettimeofday(&c, tz);
    if (r != 0 || !tv) return r;
    if (!ensure_init()) { *tv = c; return r; }
    int64_t ns = fake_ns(C_REAL, (int64_t)c.tv_sec * 1000000000LL + (int64_t)c.tv_usec * 1000);
    tv->tv_sec = ns / 1000000000LL;
    tv->tv_usec = (ns % 1000000000LL) / 1000;
    return r;
}

time_t new_time(time_t *t) { // time(NULL) users get the sped-up wall clock too
    struct timeval tv;
    if (new_gettimeofday(&tv, NULL) != 0) return (time_t)-1;
    if (t) *t = tv.tv_sec;
    return tv.tv_sec;
}


// ---------------- Wait functions (so sleeps speed up together with the clocks) ----------------
// Relative durations are divided by SPEED. Absolute deadlines (already expressed in fake time
// by the caller, since it got them from our sped-up clock_gettime) are converted back to the
// real clock before being handed to the kernel: real = real0 + (fake_deadline - fake0 - hitch) / SPEED.
static int abs_to_real(int ci, const struct timespec *abs_fake, struct timespec *out) {
    if (ci < 0 || !ensure_init()) return 0;
    int64_t h = hitch_ns(mono_now());
    ns_ts(clk[ci].real0 + (int64_t)((double)(ts_ns(abs_fake) - clk[ci].fake0 - h) / g_speed), out);
    return 1;
}

static void scale_ts(const struct timespec *in, struct timespec *out) { // relative duration
    ns_ts((int64_t)((double)ts_ns(in) / g_speed), out);
}

static int scale_ms(int ms) { // never turns a positive timeout into 0 (that would busy-spin)
    if (ms <= 0) return ms;
    int s = (int)((double)ms / g_speed);
    return s < 1 ? 1 : s;
}

int new_usleep(useconds_t usec) {
    if (!real_usleep) return -1;
    if (g_wait_busy) return real_usleep(usec);
    g_wait_busy = 1;
    useconds_t scaled = (useconds_t)((double)usec / g_speed);
    int r = real_usleep(scaled);
    g_wait_busy = 0;
    return r;
}

unsigned int new_sleep(unsigned int seconds) {
    if (!real_usleep) return seconds; // hooks not ready yet
    if (g_wait_busy) return real_sleep ? real_sleep(seconds) : seconds;
    g_wait_busy = 1;
    struct timespec req = {(time_t)seconds, 0}, scaled;
    scale_ts(&req, &scaled);
    unsigned int rem_s = (unsigned int)scaled.tv_sec;
    while (rem_s > 0 && real_usleep(999999) == 0) rem_s--; // coarse but adequate for a test tool
    if (scaled.tv_nsec) real_usleep((useconds_t)(scaled.tv_nsec / 1000));
    g_wait_busy = 0;
    return 0;
}

int new_nanosleep(const struct timespec *req, struct timespec *rem) {
    if (!real_nanosleep) return -1;
    if (g_wait_busy) return real_nanosleep(req, rem);
    g_wait_busy = 1;
    struct timespec scaled, rem_scaled = {0, 0};
    scale_ts(req, &scaled);
    int r = real_nanosleep(&scaled, &rem_scaled);
    if (r != 0 && rem) { // interrupted early: report the leftover back in sped-up units
        int64_t ns = (int64_t)rem_scaled.tv_sec * 1000000000LL + rem_scaled.tv_nsec;
        ns = (int64_t)((double)ns * g_speed);
        rem->tv_sec = ns / 1000000000LL;
        rem->tv_nsec = ns % 1000000000LL;
    }
    g_wait_busy = 0;
    return r;
}

int new_clock_nanosleep(clockid_t id, int flags, const struct timespec *req, struct timespec *rem) {
    if (!real_clock_nanosleep) return -1;
    if (g_wait_busy) return real_clock_nanosleep(id, flags, req, rem);
    g_wait_busy = 1;
    struct timespec scaled;
    if (flags == TIMER_ABSTIME) {
        if (!abs_to_real(clk_index(id), req, &scaled)) scaled = *req; // unknown clock: pass through
    } else {
        scale_ts(req, &scaled);
    }
    int r = real_clock_nanosleep(id, flags, &scaled, rem);
    g_wait_busy = 0;
    return r;
}

// The caller doesn't tell us which clock the condvar was created with, so guess from the value:
// a REALTIME deadline is ~1.7e9 s since 1970, a MONOTONIC one is the (much smaller) uptime.
int new_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *abstime) {
    if (!real_pthread_cond_timedwait) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime ||
        !abs_to_real(abstime->tv_sec > 1000000000LL ? C_REAL : C_MONO, abstime, &real_abs))
        return real_pthread_cond_timedwait(cond, mutex, abstime);
    return real_pthread_cond_timedwait(cond, mutex, &real_abs);
}

int new_pthread_cond_clockwait(pthread_cond_t *cond, pthread_mutex_t *mutex, clockid_t id, const struct timespec *abstime) {
    if (!real_pthread_cond_clockwait) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(clk_index(id), abstime, &real_abs))
        return real_pthread_cond_clockwait(cond, mutex, id, abstime);
    return real_pthread_cond_clockwait(cond, mutex, id, &real_abs);
}

int new_sem_timedwait(sem_t *sem, const struct timespec *abstime) {
    if (!real_sem_timedwait) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(C_REAL, abstime, &real_abs))
        return real_sem_timedwait(sem, abstime);
    return real_sem_timedwait(sem, &real_abs);
}

int new_select(int nfds, fd_set *r_, fd_set *w_, fd_set *e_, struct timeval *timeout) {
    if (!real_select) return -1;
    if (g_wait_busy || !timeout) return real_select(nfds, r_, w_, e_, timeout);
    struct timespec req = {timeout->tv_sec, (long)timeout->tv_usec * 1000}, scaled;
    scale_ts(&req, &scaled);
    struct timeval t = {scaled.tv_sec, scaled.tv_nsec / 1000};
    return real_select(nfds, r_, w_, e_, &t);
}

int new_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (!real_poll) return -1;
    if (g_wait_busy) return real_poll(fds, nfds, timeout_ms);
    return real_poll(fds, nfds, scale_ms(timeout_ms));
}

int new_ppoll(struct pollfd *fds, nfds_t nfds, const struct timespec *tmo, const sigset_t *sigmask) {
    if (!real_ppoll) return -1;
    if (g_wait_busy || !tmo) return real_ppoll(fds, nfds, tmo, sigmask);
    struct timespec scaled;
    scale_ts(tmo, &scaled);
    return real_ppoll(fds, nfds, &scaled, sigmask);
}

// Android's Looper (and so Java Handler.postDelayed, which reads our fake clock too) blocks in
// epoll_wait with "deadline - now" computed from the fake clock, so it must be scaled as well.
int new_epoll_wait(int epfd, struct epoll_event *ev, int maxevents, int timeout_ms) {
    if (!real_epoll_wait) return -1;
    if (g_wait_busy) return real_epoll_wait(epfd, ev, maxevents, timeout_ms);
    return real_epoll_wait(epfd, ev, maxevents, scale_ms(timeout_ms));
}

int new_epoll_pwait(int epfd, struct epoll_event *ev, int maxevents, int timeout_ms, const sigset_t *sigmask) {
    if (!real_epoll_pwait) return -1;
    if (g_wait_busy) return real_epoll_pwait(epfd, ev, maxevents, timeout_ms, sigmask);
    return real_epoll_pwait(epfd, ev, maxevents, scale_ms(timeout_ms), sigmask);
}

void __attribute__((constructor)) init_speedhack() {
    static void *real_time_unused;
    shadowhook_init(SHADOWHOOK_MODE_SHARED, false);
    shadowhook_hook_sym_name("libc.so", "clock_gettime", (void *)new_clock_gettime, (void **)&real_clock_gettime);
    shadowhook_hook_sym_name("libc.so", "gettimeofday", (void *)new_gettimeofday, (void **)&real_gettimeofday);
    shadowhook_hook_sym_name("libc.so", "time", (void *)new_time, (void **)&real_time_unused);
    shadowhook_hook_sym_name("libc.so", "usleep", (void *)new_usleep, (void **)&real_usleep);
    shadowhook_hook_sym_name("libc.so", "sleep", (void *)new_sleep, (void **)&real_sleep);
    shadowhook_hook_sym_name("libc.so", "nanosleep", (void *)new_nanosleep, (void **)&real_nanosleep);
    shadowhook_hook_sym_name("libc.so", "clock_nanosleep", (void *)new_clock_nanosleep, (void **)&real_clock_nanosleep);
    shadowhook_hook_sym_name("libc.so", "pthread_cond_timedwait", (void *)new_pthread_cond_timedwait, (void **)&real_pthread_cond_timedwait);
    shadowhook_hook_sym_name("libc.so", "pthread_cond_clockwait", (void *)new_pthread_cond_clockwait, (void **)&real_pthread_cond_clockwait);
    shadowhook_hook_sym_name("libc.so", "sem_timedwait", (void *)new_sem_timedwait, (void **)&real_sem_timedwait);
    shadowhook_hook_sym_name("libc.so", "select", (void *)new_select, (void **)&real_select);
    shadowhook_hook_sym_name("libc.so", "poll", (void *)new_poll, (void **)&real_poll);
    shadowhook_hook_sym_name("libc.so", "ppoll", (void *)new_ppoll, (void **)&real_ppoll);
    shadowhook_hook_sym_name("libc.so", "epoll_wait", (void *)new_epoll_wait, (void **)&real_epoll_wait);
    shadowhook_hook_sym_name("libc.so", "epoll_pwait", (void *)new_epoll_pwait, (void **)&real_epoll_pwait);
    // if a hook failed, fall back to the plain libc function so nothing crashes on a NULL pointer
    // (pthread_cond_clockwait has no fallback on purpose: if its hook failed it is never called)
    if (!real_clock_gettime) real_clock_gettime = clock_gettime;
    if (!real_gettimeofday)  real_gettimeofday  = (GETTIMEOFDAY)gettimeofday;
    if (!real_usleep)        real_usleep        = usleep;
    if (!real_sleep)         real_sleep         = sleep;
    if (!real_nanosleep)     real_nanosleep     = nanosleep;
    if (!real_clock_nanosleep) real_clock_nanosleep = clock_nanosleep;
    if (!real_pthread_cond_timedwait) real_pthread_cond_timedwait = pthread_cond_timedwait;
    if (!real_sem_timedwait) real_sem_timedwait = sem_timedwait;
    if (!real_select)        real_select        = select;
    if (!real_poll)          real_poll          = poll;
    if (!real_ppoll)         real_ppoll         = ppoll;
    if (!real_epoll_wait)    real_epoll_wait    = epoll_wait;
    if (!real_epoll_pwait)   real_epoll_pwait   = epoll_pwait;
}
