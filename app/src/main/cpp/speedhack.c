// speedhack_mini.c - minimal test version. Hooks clock_gettime, gettimeofday, nanosleep,
// usleep and RELATIVE clock_nanosleep. Build: -DSPEED=3.0   (change the number to change speed)
// Not covered: absolute-deadline waits (pthread_cond_timedwait etc.), so heavy engines may stutter.
#define _GNU_SOURCE
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <stdint.h>
#include "shadowhook.h"

#ifndef SPEED
#define SPEED 3.0
#endif
#define NSEC 1000000000LL

typedef int (*CG_T)(clockid_t, struct timespec *);
typedef int (*GT_T)(struct timeval *, void *);
typedef int (*NSL_T)(const struct timespec *, struct timespec *);
typedef int (*CNS_T)(clockid_t, int, const struct timespec *, struct timespec *);
typedef int (*USL_T)(useconds_t);
static CG_T real_cg;
static GT_T real_gt;
static NSL_T real_nsl;
static CNS_T real_cns;
static USL_T real_usl;

static int64_t base[12];   // real value of each clock at start (0 = not ready yet)
static __thread int busy; // libc calls these functions inside each other: scale only once

static int64_t to_ns(const struct timespec *t) { return (int64_t)t->tv_sec * NSEC + t->tv_nsec; }
static void from_ns(struct timespec *t, int64_t n) { t->tv_sec = n / NSEC; t->tv_nsec = n % NSEC; }
static int scaled_id(clockid_t id) {
    return id == CLOCK_REALTIME || id == CLOCK_MONOTONIC || id == CLOCK_MONOTONIC_RAW || id == CLOCK_BOOTTIME ||
           id == CLOCK_REALTIME_COARSE || id == CLOCK_MONOTONIC_COARSE;
}

static int new_cg(clockid_t id, struct timespec *ts) {
    int r = real_cg(id, ts);
    if (r == 0 && ts && scaled_id(id) && base[id]) {
        int64_t b = base[id];
        from_ns(ts, b + (int64_t)((double)(to_ns(ts) - b) * SPEED));
    }
    return r;
}

static int new_gt(struct timeval *tv, void *tz) {
    int r = real_gt(tv, tz);
    if (r == 0 && tv && base[CLOCK_REALTIME]) {
        int64_t b = base[CLOCK_REALTIME];
        int64_t n = (int64_t)tv->tv_sec * NSEC + (int64_t)tv->tv_usec * 1000LL;
        n = b + (int64_t)((double)(n - b) * SPEED);
        tv->tv_sec = n / NSEC;
        tv->tv_usec = (n % NSEC) / 1000;
    }
    return r;
}

static int new_nsl(const struct timespec *req, struct timespec *rem) {
    if (busy || !req) return real_nsl(req, rem);
    busy = 1;
    struct timespec s;
    from_ns(&s, (int64_t)((double)to_ns(req) / SPEED));
    int r = real_nsl(&s, NULL);
    busy = 0;
    if (r != 0 && rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
    return r;
}

static int new_usl(useconds_t us) {
    if (busy) return real_usl(us);
    busy = 1;
    int r = real_usl((useconds_t)((double)us / SPEED));
    busy = 0;
    return r;
}

static int new_cns(clockid_t id, int flags, const struct timespec *req, struct timespec *rem) {
    if (busy || !req || flags != 0) return real_cns(id, flags, req, rem); // absolute: not handled here
    busy = 1;
    struct timespec s;
    from_ns(&s, (int64_t)((double)to_ns(req) / SPEED));
    int r = real_cns(id, 0, &s, NULL);
    busy = 0;
    if (r != 0 && rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
    return r;
}

__attribute__((constructor)) static void init_mini(void) {
    shadowhook_init(SHADOWHOOK_MODE_SHARED, false);
    shadowhook_hook_sym_name("libc.so", "clock_gettime", (void *)new_cg, (void **)&real_cg);
    shadowhook_hook_sym_name("libc.so", "gettimeofday", (void *)new_gt, (void **)&real_gt);
    shadowhook_hook_sym_name("libc.so", "nanosleep", (void *)new_nsl, (void **)&real_nsl);
    shadowhook_hook_sym_name("libc.so", "usleep", (void *)new_usl, (void **)&real_usl);
    shadowhook_hook_sym_name("libc.so", "clock_nanosleep", (void *)new_cns, (void **)&real_cns);
    if (!real_cg) return; // nothing to anchor on: stay passive
    static const int ids[] = { CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_BOOTTIME,
                               CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE };
    for (unsigned i = 0; i < sizeof ids / sizeof *ids; i++) {
        struct timespec t;
        if (real_cg(ids[i], &t) == 0) base[ids[i]] = to_ns(&t);
    }
}
