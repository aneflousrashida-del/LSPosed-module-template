// speedhack (libc time layer + UE4 engine-level delta scaling), for YOUR OWN game.
// No network code, no logging.
// Link: shadowhook, pthread, m
#define _GNU_SOURCE
#include <sys/time.h>
#include <sys/select.h>
#include <sys/poll.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <signal.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include <stdlib.h>
#include <unistd.h>
#include <dlfcn.h>
#include <link.h>
#include <string.h>
#include "shadowhook.h"

// ---------------- Settings (can also be overridden with -D flags) ----------------
// ---- Speed settings (can also be overridden with -D flags) ----
// Speed starts at SPEED_START and rises by SPEED_ACCEL every REAL second, with no cap.
// SPEED_ACCEL = 0 means constant speed (always SPEED_START).
// Example: START 3.0, ACCEL 0.1 -> 3.0x at start, 4.0x after 10 s, 5.0x after 20 s ...
//
// ONE pair of numbers controls everything (engine hook AND libc fallback use the same values).
// ENGINE_MODE=1 (default, AUTO): speed is applied inside UE4 (see "UE4 engine-level delta scaling").
//   If that hook can't be installed (or is never called), the libc time layer switches on by itself
//   with the same SPEED_START / SPEED_ACCEL. Only one layer is ever active, so no double speed.
// ENGINE_MODE=0: old behaviour, libc layer only, always on.
#ifndef ENGINE_MODE
#define ENGINE_MODE 1
#endif

#ifndef SPEED_START
#define SPEED_START 9000000000000000000000000000000.0
#endif
#ifndef SPEED_ACCEL
#define SPEED_ACCEL 0.0
#endif

// Build with -DSPEEDHACK_DEBUG=1 (and link -llog) to get one logcat line per hook:
//   adb logcat -s speedhack      -> "clock_gettime: ok" / "xyz: FAILED"
// A FAILED hook means that ONE function runs at normal speed (1x); nothing else is affected.
// Off by default: no logging at all in a normal build.
#ifdef SPEEDHACK_DEBUG
#include <android/log.h>
#define HOOK_LIB(lib, sym, fn, orig) do { \
    void *st_ = shadowhook_hook_sym_name(lib, sym, (void *)fn, (void **)&orig); \
    __android_log_print(ANDROID_LOG_INFO, "speedhack", "%s: %s", sym, st_ ? "ok" : "FAILED"); \
} while (0)
#else
#define HOOK_LIB(lib, sym, fn, orig) ((void)shadowhook_hook_sym_name(lib, sym, (void *)fn, (void **)&orig))
#endif
#define HOOK(sym, fn, orig) HOOK_LIB("libc.so", sym, fn, orig)

typedef int (*CLOCK_GETTIME)(clockid_t, struct timespec *);
typedef int (*GETTIMEOFDAY)(struct timeval *, struct timezone *);
typedef int (*USLEEP)(useconds_t);
typedef int (*NANOSLEEP)(const struct timespec *, struct timespec *);
typedef int (*CLOCK_NANOSLEEP)(clockid_t, int, const struct timespec *, struct timespec *);
typedef unsigned int (*SLEEP)(unsigned int);
typedef int (*PTHREAD_COND_TIMEDWAIT)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
typedef int (*PTHREAD_COND_CLOCKWAIT)(pthread_cond_t *, pthread_mutex_t *, clockid_t, const struct timespec *);
typedef int (*SEM_TIMEDWAIT)(sem_t *, const struct timespec *);
typedef int (*SEM_CLOCKWAIT)(sem_t *, clockid_t, const struct timespec *);          // API 30+
typedef int (*PTHREAD_MUTEX_TIMEDLOCK)(pthread_mutex_t *, const struct timespec *);
typedef int (*PTHREAD_MUTEX_CLOCKLOCK)(pthread_mutex_t *, clockid_t, const struct timespec *); // API 30+
typedef int (*PTHREAD_RWLOCK_TIMEDRDLOCK)(pthread_rwlock_t *, const struct timespec *);
typedef int (*PTHREAD_RWLOCK_TIMEDWRLOCK)(pthread_rwlock_t *, const struct timespec *);
typedef int (*SELECT)(int, fd_set *, fd_set *, fd_set *, struct timeval *);
typedef int (*POLL)(struct pollfd *, nfds_t, int);
typedef int (*PPOLL)(struct pollfd *, nfds_t, const struct timespec *, const sigset_t *);
typedef int (*TIMERFD_SETTIME)(int, int, const struct itimerspec *, struct itimerspec *);
typedef int (*TIMER_SETTIME)(timer_t, int, const struct itimerspec *, struct itimerspec *);
typedef int (*SETITIMER)(int, const struct itimerval *, struct itimerval *);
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
static SEM_CLOCKWAIT real_sem_clockwait;                  // stays NULL if absent (API < 30)
static PTHREAD_MUTEX_TIMEDLOCK real_pthread_mutex_timedlock;
static PTHREAD_MUTEX_CLOCKLOCK real_pthread_mutex_clocklock; // stays NULL if absent (API < 30)
static PTHREAD_RWLOCK_TIMEDRDLOCK real_pthread_rwlock_timedrdlock;
static PTHREAD_RWLOCK_TIMEDWRLOCK real_pthread_rwlock_timedwrlock;
static SELECT real_select;
static POLL real_poll;
static PPOLL real_ppoll;
static TIMERFD_SETTIME real_timerfd_settime;
static TIMER_SETTIME real_timer_settime;
static SETITIMER real_setitimer;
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
static const double g_s0 = SPEED_START, g_acc = SPEED_ACCEL;
// Real seconds (since start) at which the libc layer switches on. 0 = on from the start,
// 1e18 = never (engine mode). Before that moment time runs at exactly 1x, so switching on
// later causes no time jump.
static volatile double g_on_at = ENGINE_MODE ? 1e18 : 0.0;

static double fake_from_real(double r) {
    if (r <= 0) return 0;
    double a = g_on_at;
    if (r <= a) return r;
    double d = r - a;
    return a + g_s0 * d + 0.5 * g_acc * d * d;
}
static double real_from_fake(double f) {
    if (f <= 0) return 0;
    double a = g_on_at;
    if (f <= a) return f;
    double d = f - a;
    if (g_acc <= 0) return a + d / g_s0;
    return a + (-g_s0 + sqrt(g_s0 * g_s0 + 2.0 * g_acc * d)) / g_acc;
}
static atomic_int g_tinit = 0;
static pthread_mutex_t g_tlock = PTHREAD_MUTEX_INITIALIZER; // used for init only

static int64_t ts_ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }
static void ns_ts(int64_t ns, struct timespec *t) {
    if (ns < 0) ns = 0;
    t->tv_sec = ns / 1000000000LL;
    t->tv_nsec = ns % 1000000000LL;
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
        atomic_store_explicit(&g_tinit, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_tlock);
    return 1;
}

static int64_t fake_ns(int i, int64_t real_ns) { // init must be done
    double r = (double)(real_ns - clk[i].real0) / 1e9;
    return clk[i].fake0 + (int64_t)(fake_from_real(r) * 1e9);
}

// Instantaneous speed right now (used to scale relative sleeps / timeouts).
static double cur_speed(void) {
    double a = g_on_at;
    if (a > 1e17) return 1.0;                 // libc layer idle
    if (g_acc <= 0 && a <= 0) return g_s0;
    if (!ensure_init()) return g_s0;
    struct timespec t;
    if (real_clock_gettime(CLOCK_MONOTONIC, &t) != 0) return g_s0;
    double r = (double)(ts_ns(&t) - clk[C_MONO].real0) / 1e9;
    if (r < a) return 1.0;
    double v = g_s0 + g_acc * (r - a);
    return v < 0.01 ? 0.01 : v;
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
// real clock before being handed to the kernel: real = real0 + real_from_fake(fake_deadline - fake0).
static int abs_to_real(int ci, const struct timespec *abs_fake, struct timespec *out) {
    if (ci < 0 || !ensure_init()) return 0;
    ns_ts(clk[ci].real0 + (int64_t)(real_from_fake((double)(ts_ns(abs_fake) - clk[ci].fake0) / 1e9) * 1e9), out);
    return 1;
}

static void scale_ts(const struct timespec *in, struct timespec *out) { // relative duration
    ns_ts((int64_t)((double)ts_ns(in) / cur_speed()), out);
}

static int scale_ms(int ms) { // never turns a positive timeout into 0 (that would busy-spin)
    if (ms <= 0) return ms;
    int s = (int)((double)ms / cur_speed());
    return s < 1 ? 1 : s;
}

int new_usleep(useconds_t usec) {
    if (!real_usleep) return -1;
    if (g_wait_busy) return real_usleep(usec);
    g_wait_busy = 1;
    useconds_t scaled = (useconds_t)((double)usec / cur_speed());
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
        ns = (int64_t)((double)ns * cur_speed());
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

int new_sem_clockwait(sem_t *sem, clockid_t id, const struct timespec *abstime) {
    if (!real_sem_clockwait) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(clk_index(id), abstime, &real_abs))
        return real_sem_clockwait(sem, id, abstime);
    return real_sem_clockwait(sem, id, &real_abs);
}

// Timed lock functions take an absolute CLOCK_REALTIME deadline (unless a clock is given).
int new_pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime) {
    if (!real_pthread_mutex_timedlock) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(C_REAL, abstime, &real_abs))
        return real_pthread_mutex_timedlock(m, abstime);
    return real_pthread_mutex_timedlock(m, &real_abs);
}

int new_pthread_mutex_clocklock(pthread_mutex_t *m, clockid_t id, const struct timespec *abstime) {
    if (!real_pthread_mutex_clocklock) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(clk_index(id), abstime, &real_abs))
        return real_pthread_mutex_clocklock(m, id, abstime);
    return real_pthread_mutex_clocklock(m, id, &real_abs);
}

int new_pthread_rwlock_timedrdlock(pthread_rwlock_t *l, const struct timespec *abstime) {
    if (!real_pthread_rwlock_timedrdlock) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(C_REAL, abstime, &real_abs))
        return real_pthread_rwlock_timedrdlock(l, abstime);
    return real_pthread_rwlock_timedrdlock(l, &real_abs);
}

int new_pthread_rwlock_timedwrlock(pthread_rwlock_t *l, const struct timespec *abstime) {
    if (!real_pthread_rwlock_timedwrlock) return -1;
    struct timespec real_abs;
    if (g_wait_busy || !abstime || !abs_to_real(C_REAL, abstime, &real_abs))
        return real_pthread_rwlock_timedwrlock(l, abstime);
    return real_pthread_rwlock_timedwrlock(l, &real_abs);
}

// ---------------- Kernel timers (timerfd / POSIX timers / setitimer) ----------------
// Same idea: relative times are divided by SPEED, absolute ones are converted to the real clock.
// A non-zero value is never allowed to become zero (zero would DISARM the timer).
static void timer_in(const struct timespec *in, struct timespec *out) {
    scale_ts(in, out);
    if ((in->tv_sec || in->tv_nsec) && !out->tv_sec && !out->tv_nsec) out->tv_nsec = 1;
}
static void timer_out(struct timespec *t) { // "remaining time" reported back, in sped-up units
    ns_ts((int64_t)((double)ts_ns(t) * cur_speed()), t);
}
static void its_in(int abs_flag, const struct itimerspec *nv, struct itimerspec *out) {
    *out = *nv;
    if (abs_flag) {
        if (nv->it_value.tv_sec || nv->it_value.tv_nsec) // zero = disarm: leave as is
            abs_to_real(nv->it_value.tv_sec > 1000000000LL ? C_REAL : C_MONO, &nv->it_value, &out->it_value);
    } else {
        timer_in(&nv->it_value, &out->it_value);
    }
    timer_in(&nv->it_interval, &out->it_interval);
}
static void its_out(struct itimerspec *ov) { timer_out(&ov->it_value); timer_out(&ov->it_interval); }

int new_timerfd_settime(int fd, int flags, const struct itimerspec *nv, struct itimerspec *ov) {
    if (!real_timerfd_settime) return -1;
    if (g_wait_busy || !nv) return real_timerfd_settime(fd, flags, nv, ov);
    struct itimerspec s;
    its_in(flags & TFD_TIMER_ABSTIME, nv, &s);
    int r = real_timerfd_settime(fd, flags, &s, ov);
    if (r == 0 && ov) its_out(ov);
    return r;
}

int new_timer_settime(timer_t id, int flags, const struct itimerspec *nv, struct itimerspec *ov) {
    if (!real_timer_settime) return -1;
    if (g_wait_busy || !nv) return real_timer_settime(id, flags, nv, ov);
    struct itimerspec s;
    its_in(flags & TIMER_ABSTIME, nv, &s);
    int r = real_timer_settime(id, flags, &s, ov);
    if (r == 0 && ov) its_out(ov);
    return r;
}

static void tv_in(const struct timeval *in, struct timeval *out) {
    struct timespec a = {in->tv_sec, (long)in->tv_usec * 1000}, b;
    timer_in(&a, &b);
    out->tv_sec = b.tv_sec;
    out->tv_usec = b.tv_nsec / 1000;
    if ((in->tv_sec || in->tv_usec) && !out->tv_sec && !out->tv_usec) out->tv_usec = 1;
}
int new_setitimer(int which, const struct itimerval *nv, struct itimerval *ov) {
    if (!real_setitimer) return -1;
    if (g_wait_busy || !nv || which != ITIMER_REAL) return real_setitimer(which, nv, ov); // VIRTUAL/PROF count CPU time: untouched
    struct itimerval s;
    tv_in(&nv->it_value, &s.it_value);
    tv_in(&nv->it_interval, &s.it_interval);
    int r = real_setitimer(which, &s, ov);
    if (r == 0 && ov) {
        struct timespec a = {ov->it_value.tv_sec, (long)ov->it_value.tv_usec * 1000};
        timer_out(&a); ov->it_value.tv_sec = a.tv_sec; ov->it_value.tv_usec = a.tv_nsec / 1000;
        struct timespec b = {ov->it_interval.tv_sec, (long)ov->it_interval.tv_usec * 1000};
        timer_out(&b); ov->it_interval.tv_sec = b.tv_sec; ov->it_interval.tv_usec = b.tv_nsec / 1000;
    }
    return r;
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

// ---------------- Native Choreographer (vsync frame time) ----------------
// A game that uses AChoreographer gets its frame timestamp straight from the system, not from
// clock_gettime, so we convert it to our fake clock here (CLOCK_MONOTONIC based).
// If the game never uses AChoreographer these hooks are simply never called.
typedef void (*FC32)(long, void *);
typedef void (*FC64)(int64_t, void *);
typedef void (*POST32)(void *, FC32, void *);
typedef void (*POST64)(void *, FC64, void *);
typedef void (*POSTD32)(void *, FC32, void *, long);
typedef void (*POSTD64)(void *, FC64, void *, uint32_t);
typedef int64_t (*FCD_GETTIME)(const void *);
static POST32 real_post32; static POST64 real_post64;
static POSTD32 real_postd32; static POSTD64 real_postd64;
static FCD_GETTIME real_fcd_gettime;

typedef struct { FC32 cb32; FC64 cb64; void *data; } CbWrap; // one-shot: freed when it fires

static int64_t to_fake_frame(int64_t t) { return ensure_init() ? fake_ns(C_MONO, t) : t; }
static void tramp32(long t, void *d) {
    CbWrap w = *(CbWrap *)d; free(d);
    w.cb32((long)to_fake_frame(t), w.data);
}
static void tramp64(int64_t t, void *d) {
    CbWrap w = *(CbWrap *)d; free(d);
    w.cb64(to_fake_frame(t), w.data);
}
static CbWrap *wrap(FC32 c32, FC64 c64, void *data) {
    CbWrap *w = (CbWrap *)malloc(sizeof *w);
    if (w) { w->cb32 = c32; w->cb64 = c64; w->data = data; }
    return w; // NULL -> caller passes the original through untouched
}
void new_post32(void *ch, FC32 cb, void *data) {
    CbWrap *w = wrap(cb, NULL, data);
    if (w) real_post32(ch, tramp32, w); else real_post32(ch, cb, data);
}
void new_post64(void *ch, FC64 cb, void *data) {
    CbWrap *w = wrap(NULL, cb, data);
    if (w) real_post64(ch, tramp64, w); else real_post64(ch, cb, data);
}
void new_postd32(void *ch, FC32 cb, void *data, long ms) {
    CbWrap *w = wrap(cb, NULL, data);
    long sms = ms > 0 ? (long)scale_ms((int)ms) : ms; // delay is relative: divide by speed
    if (w) real_postd32(ch, tramp32, w, sms); else real_postd32(ch, cb, data, sms);
}
void new_postd64(void *ch, FC64 cb, void *data, uint32_t ms) {
    CbWrap *w = wrap(NULL, cb, data);
    uint32_t sms = ms > 0 ? (uint32_t)scale_ms((int)ms) : ms;
    if (w) real_postd64(ch, tramp64, w, sms); else real_postd64(ch, cb, data, sms);
}
// API 33+ postVsyncCallback: the game reads the time through this getter.
int64_t new_fcd_gettime(const void *d) { return to_fake_frame(real_fcd_gettime(d)); }

// ---------------- UE4 engine-level delta scaling ----------------
// Scales the frame delta INSIDE the engine (AWorldSettings::FixupDeltaSeconds result, i.e. after
// the engine's own clamp). Uses SPEED_START / SPEED_ACCEL like everything else.
// AUTO FALLBACK: if libUE4.so isn't found within ~20 s, the hook can't be installed, or the hook is
// never called within ~30 s, the engine scaling is turned off and the libc layer is turned on instead.
// Optional build flags (normally not needed):
//   -DUSE_FIXUP=0               hook UWorld::Tick instead (input delta; engine clamp may cut high speeds)
//   -DOFF_FIXUP_DELTA=0x...     function offset if libUE4.so is stripped (Thumb: add |1)
//   -DOFF_WORLD_TICK=0x...      same, for UWorld::Tick
//   -DUE_LIB="libXXX.so"        if the engine library has another name
#ifndef USE_FIXUP
#define USE_FIXUP 1
#endif
#ifndef UE_LIB
#define UE_LIB "libUE4.so"
#endif
#ifndef OFF_WORLD_TICK
#define OFF_WORLD_TICK 0
#endif
#ifndef OFF_FIXUP_DELTA
#define OFF_FIXUP_DELTA 0
#endif
// Optional extra: also pin AWorldSettings::TimeDilation every 10 ms. Off unless all offsets given.
#ifndef OFF_GWORLD
#define OFF_GWORLD 0
#endif
#ifndef OFF_LEVEL
#define OFF_LEVEL 0x30
#endif
#ifndef OFF_WORLDSETTINGS
#define OFF_WORLDSETTINGS 0
#endif
#ifndef OFF_TIMEDILATION
#define OFF_TIMEDILATION 0
#endif

typedef void  (*WORLD_TICK)(void *, int, float);
typedef float (*FIXUP_DELTA)(void *, float, float);
static WORLD_TICK  real_world_tick;
static FIXUP_DELTA real_fixup;
static int64_t g_eng_t0_ns;          // set once before the hooks go in; read-only afterwards
static atomic_int g_eng_called = 0;  // the engine hook has run at least once
static atomic_int g_eng_off = 0;     // 1 = engine scaling disabled (libc layer took over)

static double eng_speed(void) {
    struct timespec t;
    if (atomic_load_explicit(&g_eng_off, memory_order_relaxed)) return 1.0;
    if (!real_clock_gettime || real_clock_gettime(CLOCK_MONOTONIC, &t) != 0 || !g_eng_t0_ns)
        return SPEED_START;
    double r = (double)(ts_ns(&t) - g_eng_t0_ns) / 1e9;
    double v = SPEED_START + SPEED_ACCEL * r;
    return v < 0.01 ? 0.01 : v;
}

void new_world_tick(void *world, int tick_type, float dt) {
    atomic_store_explicit(&g_eng_called, 1, memory_order_relaxed);
    real_world_tick(world, tick_type, (float)(dt * eng_speed()));
}
float new_fixup_delta(void *ws, float dt, float real_dt) {
    atomic_store_explicit(&g_eng_called, 1, memory_order_relaxed);
    return (float)(real_fixup(ws, dt, real_dt) * eng_speed());
}

// Engine hook unavailable -> hand over to the libc layer (engine scaling stops, never both).
static void activate_libc_layer(void) {
    atomic_store_explicit(&g_eng_off, 1, memory_order_relaxed);
    struct timespec t;
    if (ensure_init() && real_clock_gettime(CLOCK_MONOTONIC, &t) == 0)
        g_on_at = (double)(ts_ns(&t) - clk[C_MONO].real0) / 1e9; // speed was 1x until now: no jump
}

static int mod_cb(struct dl_phdr_info *i, size_t sz, void *d) {
    (void)sz;
    if (i->dlpi_name && strstr(i->dlpi_name, UE_LIB)) { *(uintptr_t *)d = (uintptr_t)i->dlpi_addr; return 1; }
    return 0;
}
static int ptr_ok(uintptr_t p) { return p > 0x10000 && p < 0x7fffffffffffULL; }

static void *eng_thread(void *arg) {
    (void)arg;
    uintptr_t base = 0;
    for (int i = 0; i < 100 && !base; i++) {       // ~20 s for libUE4.so to appear
        dl_iterate_phdr(mod_cb, &base);
        if (!base) usleep(200000);
    }
    if (!base) { activate_libc_layer(); return NULL; }

    void *st;
#if USE_FIXUP
    st = shadowhook_hook_sym_name(UE_LIB, "_ZN14AWorldSettings17FixupDeltaSecondsEff",
                                  (void *)new_fixup_delta, (void **)&real_fixup);
    if (!st && OFF_FIXUP_DELTA)
        st = shadowhook_hook_func_addr((void *)(base + OFF_FIXUP_DELTA),
                                       (void *)new_fixup_delta, (void **)&real_fixup);
#else
    st = shadowhook_hook_sym_name(UE_LIB, "_ZN6UWorld4TickE10ELevelTickf",
                                  (void *)new_world_tick, (void **)&real_world_tick);
    if (!st && OFF_WORLD_TICK)
        st = shadowhook_hook_func_addr((void *)(base + OFF_WORLD_TICK),
                                       (void *)new_world_tick, (void **)&real_world_tick);
#endif
    if (!st) { activate_libc_layer(); return NULL; }

    for (int i = 0; i < 150 && !atomic_load_explicit(&g_eng_called, memory_order_relaxed); i++)
        usleep(200000);                            // ~30 s for the hook to actually run
    if (!atomic_load_explicit(&g_eng_called, memory_order_relaxed)) { activate_libc_layer(); return NULL; }

#if OFF_GWORLD && OFF_WORLDSETTINGS && OFF_TIMEDILATION
    for (;;) { // the game resets TimeDilation on level change, so re-apply
        uintptr_t w = *(uintptr_t *)(base + OFF_GWORLD);
        if (ptr_ok(w)) {
            uintptr_t lv = *(uintptr_t *)(w + OFF_LEVEL);
            if (ptr_ok(lv)) {
                uintptr_t ws = *(uintptr_t *)(lv + OFF_WORLDSETTINGS);
                if (ptr_ok(ws)) *(volatile float *)(ws + OFF_TIMEDILATION) = (float)eng_speed();
            }
        }
        usleep(10000);
    }
#endif
    return NULL;
}

void __attribute__((constructor)) init_speedhack() {
    static void *real_time_unused;
    shadowhook_init(SHADOWHOOK_MODE_SHARED, false);
    HOOK("clock_gettime", new_clock_gettime, real_clock_gettime);
    HOOK("gettimeofday", new_gettimeofday, real_gettimeofday);
    HOOK("time", new_time, real_time_unused);
    HOOK("usleep", new_usleep, real_usleep);
    HOOK("sleep", new_sleep, real_sleep);
    HOOK("nanosleep", new_nanosleep, real_nanosleep);
    HOOK("clock_nanosleep", new_clock_nanosleep, real_clock_nanosleep);
    HOOK("pthread_cond_timedwait", new_pthread_cond_timedwait, real_pthread_cond_timedwait);
    HOOK("pthread_cond_clockwait", new_pthread_cond_clockwait, real_pthread_cond_clockwait);
    HOOK("sem_timedwait", new_sem_timedwait, real_sem_timedwait);
    HOOK("sem_clockwait", new_sem_clockwait, real_sem_clockwait);
    HOOK("pthread_mutex_timedlock", new_pthread_mutex_timedlock, real_pthread_mutex_timedlock);
    HOOK("pthread_mutex_clocklock", new_pthread_mutex_clocklock, real_pthread_mutex_clocklock);
    HOOK("pthread_rwlock_timedrdlock", new_pthread_rwlock_timedrdlock, real_pthread_rwlock_timedrdlock);
    HOOK("pthread_rwlock_timedwrlock", new_pthread_rwlock_timedwrlock, real_pthread_rwlock_timedwrlock);
    HOOK("timerfd_settime", new_timerfd_settime, real_timerfd_settime);
    HOOK("timer_settime", new_timer_settime, real_timer_settime);
    HOOK("setitimer", new_setitimer, real_setitimer);
    HOOK("select", new_select, real_select);
    HOOK("poll", new_poll, real_poll);
    HOOK("ppoll", new_ppoll, real_ppoll);
    HOOK("epoll_wait", new_epoll_wait, real_epoll_wait);
    HOOK("epoll_pwait", new_epoll_pwait, real_epoll_pwait);
    HOOK_LIB("libandroid.so", "AChoreographer_postFrameCallback", new_post32, real_post32);
    HOOK_LIB("libandroid.so", "AChoreographer_postFrameCallback64", new_post64, real_post64);
    HOOK_LIB("libandroid.so", "AChoreographer_postFrameCallbackDelayed", new_postd32, real_postd32);
    HOOK_LIB("libandroid.so", "AChoreographer_postFrameCallbackDelayed64", new_postd64, real_postd64);
    HOOK_LIB("libandroid.so", "AChoreographerFrameCallbackData_getFrameTimeNanos", new_fcd_gettime, real_fcd_gettime);
    // if a hook failed, fall back to the plain libc function so nothing crashes on a NULL pointer
    // (the *_clockwait / *_clocklock functions have no fallback on purpose: API 30+ only, and if
    // their hook failed they are never called)
    if (!real_clock_gettime) real_clock_gettime = clock_gettime;
    if (!real_gettimeofday)  real_gettimeofday  = (GETTIMEOFDAY)gettimeofday;
    if (!real_usleep)        real_usleep        = usleep;
    if (!real_sleep)         real_sleep         = sleep;
    if (!real_nanosleep)     real_nanosleep     = nanosleep;
    if (!real_clock_nanosleep) real_clock_nanosleep = clock_nanosleep;
    if (!real_pthread_cond_timedwait) real_pthread_cond_timedwait = pthread_cond_timedwait;
    if (!real_sem_timedwait) real_sem_timedwait = sem_timedwait;
    if (!real_pthread_mutex_timedlock) real_pthread_mutex_timedlock = pthread_mutex_timedlock;
    if (!real_pthread_rwlock_timedrdlock) real_pthread_rwlock_timedrdlock = pthread_rwlock_timedrdlock;
    if (!real_pthread_rwlock_timedwrlock) real_pthread_rwlock_timedwrlock = pthread_rwlock_timedwrlock;
    if (!real_timerfd_settime) real_timerfd_settime = timerfd_settime;
    if (!real_timer_settime) real_timer_settime = timer_settime;
    if (!real_setitimer)     real_setitimer     = (SETITIMER)setitimer;
    if (!real_select)        real_select        = select;
    if (!real_poll)          real_poll          = poll;
    if (!real_ppoll)         real_ppoll         = ppoll;
    if (!real_epoll_wait)    real_epoll_wait    = epoll_wait;
    if (!real_epoll_pwait)   real_epoll_pwait   = epoll_pwait;

    // UE4 engine-level scaling (see above). Anchor time is taken now, after the fallbacks above.
    struct timespec t0;
    if (real_clock_gettime(CLOCK_MONOTONIC, &t0) == 0) g_eng_t0_ns = ts_ns(&t0);
#if ENGINE_MODE
    pthread_t eth;
    if (pthread_create(&eth, NULL, eng_thread, NULL) == 0) pthread_detach(eth);
#endif
}
