/*
 * syscall.c - syscall table + the small syscalls that don't belong anywhere else
 *
 * arm64 linux convention: nr in x8, args in x0..x5, svc #0, result in x0
 * (-4095..-1 = -errno). When we get here the user pc in ELR_EL1 already
 * points behind the svc, so "returning" is just resuming the vcpu.
 *
 * Numbers are in linux.h (from include/uapi/asm-generic/unistd.h).
 * If a program needs something that's missing we print the number once and
 * return ENOSYS, usually that's enough to see what to add next. -t traces
 * every call.
 */
#include "ivisor.h"
#include <sched.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* for things we can get away with not doing (fsync, chown, ...) */
static SYSCALL(ok)
{
    return 0;
}

/* syscalls we know about but don't have; libc falls back to something older */
static SYSCALL(nosys)
{
    return -LX_ENOSYS;
}

/* ---------- pids etc ---------- */

static SYSCALL(getpid)
{
    return t->p->pid;
}

static SYSCALL(gettid)
{
    return t->tid;
}

static SYSCALL(getppid)
{
    if (!t->p->parent)
        return 0;
    return t->p->parent->pid;
}

static SYSCALL(set_tid_address)
{
    t->clear_child_tid = a[0];
    return t->tid;
}

/* pid 0 means "myself" in the calls below */
static struct process *pid_or_self(struct task *t, int pid)
{
    if (pid == 0)
        return t->p;
    return process_find(pid);
}

static SYSCALL(getpgid)
{
    struct process *p = pid_or_self(t, a[0]);
    if (!p)
        return -LX_ESRCH;
    return p->pgid;
}

static SYSCALL(getsid)
{
    struct process *p = pid_or_self(t, a[0]);
    if (!p)
        return -LX_ESRCH;
    return p->sid;
}

/* pid, pgid. no permission/session checks at all */
static SYSCALL(setpgid)
{
    struct process *p = pid_or_self(t, a[0]);
    int pgid = a[1];

    if (!p)
        return -LX_ESRCH;
    p->pgid = pgid ? pgid : p->pid;
    return 0;
}

static SYSCALL(setsid)
{
    t->p->sid = t->p->pid;
    t->p->pgid = t->p->pid;
    return t->p->pid;
}

static SYSCALL(uname)
{
    struct lx_utsname u;

    memset(&u, 0, sizeof(u));
    strcpy(u.sysname, "Linux");
    strcpy(u.nodename, "ivisor");
    /* glibc refuses to start ("kernel too old") if this is too low */
    strcpy(u.release, "6.1.0");
    strcpy(u.version, "#1 SMP iVisor-proto");
    strcpy(u.machine, "aarch64");
    strcpy(u.domain, "(none)");
    if (copy_to_guest(t->p->mm, a[0], &u, sizeof(u)) < 0)
        return -LX_EFAULT;
    return 0;
}

static SYSCALL(prctl)
{
    if (a[0] == 15)     /* PR_SET_NAME, pthread_setname_np */
        return 0;
    DBG("prctl(%d) not supported\n", (int)a[0]);
    return -LX_EINVAL;
}

static SYSCALL(umask)
{
    /* FIXME: this is the umask of the whole host process, should be per guest process */
    return umask(a[0]);
}

/* ---------- time ---------- */

static uint64_t clock_ns(int clock)
{
    switch (clock) {
    case LX_CLOCK_REALTIME:
    case LX_CLOCK_REALTIME_COARSE:
        return real_ns();
    case LX_CLOCK_PROCESS_CPUTIME_ID:
        /* XXX cpu time of all of ivisor, not of the one guest process */
        return clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
    case LX_CLOCK_THREAD_CPUTIME_ID:
        return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    default:
        /* MONOTONIC, MONOTONIC_RAW, BOOTTIME, ... */
        return mono_ns();
    }
}

static int put_timespec(struct task *t, uint64_t uts, uint64_t ns)
{
    struct lx_timespec ts;

    ts.sec = ns / 1000000000;
    ts.nsec = ns % 1000000000;
    if (copy_to_guest(t->p->mm, uts, &ts, sizeof(ts)) < 0)
        return -LX_EFAULT;
    return 0;
}

/* libc normally gets the time from the vdso and never calls this for the usual clocks */
static SYSCALL(clock_gettime)
{
    return put_timespec(t, a[1], clock_ns(a[0]));
}

static SYSCALL(clock_getres)
{
    if (!a[1])
        return 0;
    return put_timespec(t, a[1], 1);
}

static SYSCALL(gettimeofday)
{
    uint64_t ns = real_ns();
    struct lx_timeval tv;

    tv.sec = ns / 1000000000;
    tv.usec = (ns % 1000000000) / 1000;
    if (a[0] && copy_to_guest(t->p->mm, a[0], &tv, sizeof(tv)) < 0)
        return -LX_EFAULT;
    return 0;
}

/* deadline is in mono_ns() time */
static long sleep_until(struct task *t, int64_t deadline)
{
    for (;;) {
        int64_t left = deadline - (int64_t)mono_ns();
        if (left <= 0)
            return 0;
        if (signal_pending(t))
            return -LX_EINTR;   /* TODO: fill in the remaining time */
        task_block(t, NULL, 0, left);
    }
}

/* clockid, flags, request, remain */
static SYSCALL(clock_nanosleep)
{
    struct lx_timespec ts;

    if (copy_from_guest(t->p->mm, &ts, a[2], sizeof(ts)) < 0)
        return -LX_EFAULT;
    int64_t when = ts.sec * 1000000000ll + ts.nsec;
    if (!(a[1] & LX_TIMER_ABSTIME))
        when += mono_ns();
    else if (a[0] == LX_CLOCK_REALTIME)
        when += (int64_t)mono_ns() - (int64_t)real_ns();    /* absolute wall clock -> monotonic */
    return sleep_until(t, when);
}

/* request, remain */
static SYSCALL(nanosleep)
{
    uint64_t args[6] = { LX_CLOCK_MONOTONIC, 0, a[0], a[1] };
    return sys_clock_nanosleep(t, args);
}

static SYSCALL(sched_yield)
{
    pthread_mutex_unlock(&bkl);
    sched_yield();
    pthread_mutex_lock(&bkl);
    return 0;
}

static SYSCALL(times)
{
    uint64_t tms[4] = {0};  /* struct tms, all zero */

    if (a[0] && copy_to_guest(t->p->mm, a[0], tms, sizeof(tms)) < 0)
        return -LX_EFAULT;
    return mono_ns() / 10000000;    /* ticks, CLK_TCK = 100 */
}
