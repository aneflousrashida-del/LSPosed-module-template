#include <jni.h>
#include <time.h>
#include <sys/time.h>
#include <sys/epoll.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <elf.h>
#include <pthread.h>
#include <android/log.h>
#include "shadowhook.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "SpeedhackNative", __VA_ARGS__)
#define NSEC 1000000000LL

// --- حدود السرعة (يمكنك تعديلها من هنا) ---
#define MIN_SPEED 0.1
#define MAX_SPEED 20.0

static double current_speed = 1.0;
static pthread_mutex_t time_lock = PTHREAD_MUTEX_INITIALIZER;

struct ClockState {
    int64_t last_real;
    int64_t last_fake;
    bool initialized;
};
static ClockState clock_states[16] = {0};

typedef int (*CG_T)(clockid_t, struct timespec *);
typedef int (*GT_T)(struct timeval *, void *);
typedef int (*EPOLL_T)(int, struct epoll_event *, int, int);

static CG_T real_cg = nullptr;
static CG_T real_vdso_cg = nullptr;
static GT_T real_gt = nullptr;
static EPOLL_T real_epoll = nullptr;

static inline int64_t to_ns(const struct timespec *t) {
    return (int64_t)t->tv_sec * NSEC + t->tv_nsec;
}

static inline void from_ns(struct timespec *t, int64_t n) {
    t->tv_sec = n / NSEC;
    t->tv_nsec = n % NSEC;
}

static inline bool is_valid_clock(clockid_t id) {
    return id >= 0 && id < 16 && (
        id == CLOCK_REALTIME || id == CLOCK_MONOTONIC ||
        id == CLOCK_MONOTONIC_RAW || id == CLOCK_BOOTTIME ||
        id == CLOCK_REALTIME_COARSE || id == CLOCK_MONOTONIC_COARSE
    );
}

static int64_t calculate_fake_time(clockid_t id, int64_t current_real) {
    pthread_mutex_lock(&time_lock);
    ClockState &st = clock_states[id];
    if (!st.initialized) {
        st.last_real = current_real;
        st.last_fake = current_real;
        st.initialized = true;
        pthread_mutex_unlock(&time_lock);
        return current_real;
    }

    int64_t delta_real = current_real - st.last_real;
    if (delta_real > 0) {
        st.last_fake += (int64_t)((double)delta_real * current_speed);
        st.last_real = current_real;
    }
    int64_t result = st.last_fake;
    pthread_mutex_unlock(&time_lock);
    return result;
}

static int new_cg(clockid_t id, struct timespec *ts) {
    int r = real_cg(id, ts);
    if (r == 0 && ts && is_valid_clock(id)) {
        int64_t fake_ns = calculate_fake_time(id, to_ns(ts));
        from_ns(ts, fake_ns);
    }
    return r;
}

static int new_vdso_cg(clockid_t id, struct timespec *ts) {
    int r = real_vdso_cg(id, ts);
    if (r == 0 && ts && is_valid_clock(id)) {
        int64_t fake_ns = calculate_fake_time(id, to_ns(ts));
        from_ns(ts, fake_ns);
    }
    return r;
}

static int new_gt(struct timeval *tv, void *tz) {
    int r = real_gt(tv, tz);
    if (r == 0 && tv) {
        int64_t real_ns = (int64_t)tv->tv_sec * NSEC + (int64_t)tv->tv_usec * 1000LL;
        int64_t fake_ns = calculate_fake_time(CLOCK_REALTIME, real_ns);
        tv->tv_sec = fake_ns / NSEC;
        tv->tv_usec = (fake_ns % NSEC) / 1000;
    }
    return r;
}

static int new_epoll(int epfd, struct epoll_event *events, int maxevents, int timeout) {
    if (timeout > 0 && current_speed > 0.0) {
        int scaled_timeout = (int)((double)timeout / current_speed);
        timeout = (scaled_timeout < 1 && timeout > 0) ? 1 : scaled_timeout;
    }
    return real_epoll(epfd, events, maxevents, timeout);
}

static void hook_vdso() {
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) return;

    char line[256];
    uintptr_t vdso_base = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, "[vdso]")) {
            sscanf(line, "%lx-", &vdso_base);
            break;
        }
    }
    fclose(fp);

    if (!vdso_base) return;

    Elf64_Ehdr *ehdr = (Elf64_Ehdr *)vdso_base;
    Elf64_Phdr *phdr = (Elf64_Phdr *)(vdso_base + ehdr->e_phoff);
    Elf64_Dyn *dyn = nullptr;
    uintptr_t load_bias = vdso_base;

    for (int i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && phdr[i].p_offset == 0) {
            load_bias = vdso_base - phdr[i].p_vaddr;
        } else if (phdr[i].p_type == PT_DYNAMIC) {
            dyn = (Elf64_Dyn *)(vdso_base + phdr[i].p_offset);
        }
    }

    if (!dyn) return;

    Elf64_Sym *symtab = nullptr;
    const char *strtab = nullptr;
    uint32_t *hashtab = nullptr;

    for (; dyn->d_tag != DT_NULL; dyn++) {
        if (dyn->d_tag == DT_SYMTAB) symtab = (Elf64_Sym *)(load_bias + dyn->d_un.d_ptr);
        else if (dyn->d_tag == DT_STRTAB) strtab = (const char *)(load_bias + dyn->d_un.d_ptr);
        else if (dyn->d_tag == DT_HASH) hashtab = (uint32_t *)(load_bias + dyn->d_un.d_ptr);
    }

    if (symtab && strtab && hashtab) {
        uint32_t nchain = hashtab[1];
        for (uint32_t i = 0; i < nchain; i++) {
            const char *name = strtab + symtab[i].st_name;
            if (strcmp(name, "__kernel_clock_gettime") == 0) {
                void *target_addr = (void *)(load_bias + symtab[i].st_value);
                shadowhook_hook_func_addr(target_addr, (void *)new_vdso_cg, (void **)&real_vdso_cg);
                LOGI("Hooked vDSO __kernel_clock_gettime at %p", target_addr);
                break;
            }
        }
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_module_MainModule_setSpeed(JNIEnv *env, jclass clazz, jdouble speed) {
    if (speed < MIN_SPEED) speed = MIN_SPEED;
    if (speed > MAX_SPEED) speed = MAX_SPEED;
    pthread_mutex_lock(&time_lock);
    current_speed = speed;
    pthread_mutex_unlock(&time_lock);
    LOGI("Speed updated to: %.2fx", speed);
}

extern "C" JNIEXPORT void JNICALL
Java_com_example_module_MainModule_initNativeHooks(JNIEnv *env, jclass clazz) {
    shadowhook_init(SHADOWHOOK_MODE_SHARED, false);
    shadowhook_hook_sym_name("libc.so", "clock_gettime", (void *)new_cg, (void **)&real_cg);
    shadowhook_hook_sym_name("libc.so", "gettimeofday", (void *)new_gt, (void **)&real_gt);
    shadowhook_hook_sym_name("libc.so", "epoll_wait", (void *)new_epoll, (void **)&real_epoll);
    hook_vdso();
    LOGI("Native speedhack hooks initialized successfully.");
}
