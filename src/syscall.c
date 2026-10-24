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

/* ---------- limits, sysinfo, random ---------- */

/* pid, resource, new_limit, old_limit. setting limits is ignored */
static SYSCALL(prlimit64)
{
    struct lx_rlimit lim = { ~0ul, ~0ul };  /* RLIM_INFINITY */

    switch (a[1]) {
    case 3:     /* RLIMIT_STACK. glibc sizes thread stacks from this */
        lim.cur = STACK_SIZE;
        break;
    case 7:     /* RLIMIT_NOFILE */
        lim.cur = lim.max = NFD;
        break;
    }
    if (a[3] && copy_to_guest(t->p->mm, a[3], &lim, sizeof(lim)) < 0)
        return -LX_EFAULT;
    return 0;
}

static SYSCALL(getrlimit)
{
    uint64_t args[6] = { 0, a[0], 0, a[1] };
    return sys_prlimit64(t, args);
}

static SYSCALL(getrusage)
{
    char ru[144] = {0};     /* sizeof(struct rusage) */

    if (copy_to_guest(t->p->mm, a[1], ru, sizeof(ru)) < 0)
        return -LX_EFAULT;
    return 0;
}

static SYSCALL(sysinfo)
{
    struct lx_sysinfo si;

    /* XXX numbers are made up (except uptime) */
    memset(&si, 0, sizeof(si));
    si.uptime = mono_ns() / 1000000000;
    si.totalram = 1ul << 30;
    si.freeram = 1ul << 29;
    si.procs = 1;
    si.mem_unit = 1;
    if (copy_to_guest(t->p->mm, a[0], &si, sizeof(si)) < 0)
        return -LX_EFAULT;
    return 0;
}

/* pid, cpusetsize, mask. this is how nproc/python find the number of cpus */
static SYSCALL(sched_getaffinity)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    uint64_t mask;

    if (ncpu >= 64)
        mask = ~0ul;
    else
        mask = (1ul << ncpu) - 1;
    if (a[1] < sizeof(mask))
        return -LX_EINVAL;
    if (copy_to_guest(t->p->mm, a[2], &mask, sizeof(mask)) < 0)
        return -LX_EFAULT;
    return sizeof(mask);    /* the raw syscall returns the number of bytes written */
}

/* buf, len, flags */
static SYSCALL(getrandom)
{
    uint8_t buf[256];
    size_t n = MIN(a[1], sizeof(buf));  /* short reads are allowed for > 256 bytes */

    arc4random_buf(buf, n);
    if (copy_to_guest(t->p->mm, a[0], buf, n) < 0)
        return -LX_EFAULT;
    return n;
}

/* ---------- the table ---------- */

struct sysent {
    const char *name;
    long (*fn)(struct task *, uint64_t *);
};

#define SYS(name)       [NR_##name] = { #name, sys_##name }
#define STUB(name)      [NR_##name] = { #name, sys_ok }
#define NOSYS(name)     [NR_##name] = { #name, sys_nosys }

static const struct sysent table[NR_MAX] = {
    SYS(getcwd),                /* 17 */
    SYS(eventfd2),
    SYS(epoll_create1),
    SYS(epoll_ctl),
    SYS(epoll_pwait),
    SYS(dup),
    SYS(dup3),
    SYS(fcntl),
    SYS(ioctl),                 /* 29 */
    STUB(flock),
    SYS(mkdirat),
    SYS(unlinkat),
    SYS(symlinkat),
    SYS(linkat),
    SYS(renameat),
    SYS(statfs),                /* 43 */
    [NR_fstatfs] = { "fstatfs", sys_statfs },
    SYS(truncate),
    SYS(ftruncate),
    STUB(fallocate),
    SYS(faccessat),
    SYS(chdir),
    SYS(fchdir),
    SYS(fchmod),
    SYS(fchmodat),
    STUB(fchownat),
    STUB(fchown),
    SYS(openat),                /* 56 */
    SYS(close),
    SYS(pipe2),
    SYS(getdents64),
    SYS(lseek),
    SYS(read),
    SYS(write),
    SYS(readv),
    SYS(writev),
    SYS(pread64),
    SYS(pwrite64),
    NOSYS(sendfile),            /* busybox cat tries this first */
    SYS(pselect6),
    SYS(ppoll),
    SYS(readlinkat),            /* 78 */
    SYS(newfstatat),
    SYS(fstat),
    STUB(sync),
    STUB(fsync),
    STUB(fdatasync),
    STUB(utimensat),
    SYS(exit),                  /* 93 */
    SYS(exit_group),
    SYS(waitid),
    SYS(set_tid_address),
    SYS(futex),
    STUB(set_robust_list),
    SYS(nanosleep),
    SYS(clock_gettime),         /* 113 */
    SYS(clock_getres),
    SYS(clock_nanosleep),
    STUB(sched_setaffinity),
    SYS(sched_getaffinity),
    SYS(sched_yield),
    SYS(kill),                  /* 129 */
    SYS(tkill),
    SYS(tgkill),
    SYS(sigaltstack),
    SYS(rt_sigsuspend),
    SYS(rt_sigaction),
    SYS(rt_sigprocmask),
    SYS(rt_sigpending),
    SYS(rt_sigreturn),
    STUB(setpriority),
    STUB(getpriority),
    SYS(times),                 /* 153 */
    SYS(setpgid),
    SYS(getpgid),
    SYS(getsid),
    SYS(setsid),
    SYS(uname),
    SYS(getrlimit),
    STUB(setrlimit),
    SYS(getrusage),
    SYS(umask),
    SYS(prctl),
    SYS(gettimeofday),
    SYS(getpid),                /* 172 */
    SYS(getppid),
    STUB(getuid),               /* everybody is root: uid/gid 0 */
    STUB(geteuid),
    STUB(getgid),
    STUB(getegid),
    SYS(gettid),
    SYS(sysinfo),
    SYS(brk),                   /* 214 */
    SYS(munmap),
    NOSYS(mremap),              /* TODO. glibc realloc copes */
    SYS(clone),
    SYS(execve),
    SYS(mmap),
    SYS(mprotect),
    STUB(msync),
    SYS(madvise),
    SYS(wait4),                 /* 260 */
    SYS(prlimit64),
    [NR_renameat2] = { "renameat2", sys_renameat },
    SYS(getrandom),
    NOSYS(membarrier),
    NOSYS(copy_file_range),
    NOSYS(statx),               /* glibc falls back to newfstatat */
    NOSYS(rseq),
    NOSYS(clone3),              /* glibc falls back to clone */
    SYS(close_range),
    [NR_faccessat2] = { "faccessat2", sys_faccessat },
};

void syscall_dispatch(struct task *t)
{
    uint64_t nr = reg_get(t, REG_X(8));
    uint64_t a[6];
    const char *name = NULL;
    long ret;

    for (int i = 0; i < 6; i++)
        a[i] = reg_get(t, REG_X(i));
    if (nr < NR_MAX)
        name = table[nr].name;

    /* remember these for the trace, t might not exist anymore afterwards (exit) */
    int pid = t->p->pid, tid = t->tid;
    if (trace && (nr == NR_exit || nr == NR_exit_group || nr == NR_execve))
        fprintf(stderr, "[%d:%d] %s(%#llx, ...)\n", pid, tid, name, a[0]);

    if (name) {
        ret = table[nr].fn(t, a);
    } else {
        static bool warned[512];
        if (nr >= 512 || !warned[nr])
            fprintf(stderr, "ivisor: unimplemented syscall %llu\n", nr);
        if (nr < 512)
            warned[nr] = true;
        ret = -LX_ENOSYS;
    }

    /* poor man's strace. only the first 4 args, all in hex */
    if (trace)
        fprintf(stderr, "[%d:%d] %s(%#llx, %#llx, %#llx, %#llx) = %ld\n",
                pid, tid, name ? name : "?", a[0], a[1], a[2], a[3], ret);

    /*
     * Interrupted by a signal: signal_deliver() decides whether the
     * syscall is restarted or returns EINTR, it needs the original x0
     * for that.
     */
    if (ret == -LX_ERESTARTSYS) {
        t->restart = true;
        t->restart_x0 = a[0];
    }
    reg_set(t, REG_X(0), ret);
}
