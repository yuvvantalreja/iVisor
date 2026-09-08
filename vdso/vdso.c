/*
 * vdso.c - the vdso. This is GUEST code, it runs at EL0 inside the VM.
 *
 * Compiled as a tiny linux shared object and embedded in the kernel as
 * src/vdso_blob.h (see build.sh). The kernel maps it into every process and
 * passes its address in AT_SYSINFO_EHDR. libc then calls
 * __kernel_clock_gettime etc. from here instead of doing a syscall.
 *
 * Reading the time without trapping: CNTVCT_EL0 is readable from EL0 (the
 * kernel sets CNTKCTL_EL1.EL0VCTEN) and HVF makes it equal to the host's
 * mach_absolute_time(). The conversion factor and the offset to wall clock
 * time are in a data page that the kernel maps right below the code.
 *
 * Unlike the real linux vdso there is no seqlock on the data, because the
 * kernel never changes it after boot.
 */
typedef unsigned long u64;
typedef long i64;

/* must match struct vdso_data in src/elf.c */
struct vdso_data {
    u64 numer, denom;
    i64 realtime_offset;
};

/* defined in vdso.lds as "load address - 4096" */
extern const struct vdso_data _vdso_data __attribute__((visibility("hidden")));

struct timespec { i64 tv_sec, tv_nsec; };
struct timeval  { i64 tv_sec, tv_usec; };

#define NSEC_PER_SEC 1000000000ul
#define EXPORT __attribute__((visibility("default")))

static u64 monotonic_ns(void)
{
    u64 ticks;

    /* isb so the counter read isn't speculated early (linux does the same) */
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks));
    /* same formula as mono_ns() in platform.c */
    return ticks / _vdso_data.denom * _vdso_data.numer + ticks % _vdso_data.denom * _vdso_data.numer / _vdso_data.denom;
}

EXPORT int __kernel_clock_gettime(int clock, struct timespec *ts)
{
    u64 ns;

    switch (clock) {
    case 1:     /* CLOCK_MONOTONIC */
    case 4:     /* CLOCK_MONOTONIC_RAW */
    case 6:     /* CLOCK_MONOTONIC_COARSE */
    case 7:     /* CLOCK_BOOTTIME */
        ns = monotonic_ns();
        break;
    case 0:     /* CLOCK_REALTIME */
    case 5:     /* CLOCK_REALTIME_COARSE */
        ns = monotonic_ns() + _vdso_data.realtime_offset;
        break;
    default: {
        /* cpu time clocks etc: do the real syscall (113 = clock_gettime) */
        register long x8 __asm__("x8") = 113;
        register long x0 __asm__("x0") = clock;
        register long x1 __asm__("x1") = (long)ts;
        __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
        return x0;
    }
    }
    ts->tv_sec = ns / NSEC_PER_SEC;
    ts->tv_nsec = ns % NSEC_PER_SEC;
    return 0;
}

EXPORT int __kernel_gettimeofday(struct timeval *tv, int *tz)
{
    if (tv) {
        u64 ns = monotonic_ns() + _vdso_data.realtime_offset;
        tv->tv_sec = ns / NSEC_PER_SEC;
        tv->tv_usec = ns % NSEC_PER_SEC / 1000;
    }
    if (tz) {
        tz[0] = 0;
        tz[1] = 0;
    }
    return 0;
}

EXPORT int __kernel_clock_getres(int clock, struct timespec *ts)
{
    if (ts) {
        ts->tv_sec = 0;
        ts->tv_nsec = 1;
    }
    return 0;
}

/*
 * Signal handlers return to here (the kernel puts this address in x30,
 * see setup_frame() in signal.c). 139 = rt_sigreturn.
 * Has to be exactly these two instructions: gdb and the libgcc unwinder
 * recognize signal frames by looking for this instruction sequence.
 */
__asm__(".text\n"
        ".balign 4\n"
        ".global __kernel_rt_sigreturn\n"
        ".type __kernel_rt_sigreturn, %function\n"
        "__kernel_rt_sigreturn:\n"
        "    mov x8, #139\n"
        "    svc #0\n"
        ".size __kernel_rt_sigreturn, . - __kernel_rt_sigreturn\n");
