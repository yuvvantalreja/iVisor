/*
 * lib.h - mini "libc" for the test programs
 *
 * The tests are freestanding static linux binaries: no libc, no ld.so, only
 * raw syscalls. That way a test only exercises the syscalls it makes itself
 * and when something breaks it's obvious which one.
 * (They also run on real linux/arm64, useful to check the test itself.)
 */
#ifndef LIB_H
#define LIB_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* syscall: nr in x8, args in x0-x5, returns x0 (negative = -errno) */
static inline long syscall6(long nr, long a, long b, long c, long d, long e, long f)
{
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
    return x0;
}

/* sys(nr, args...) with any number of args, missing ones are 0 */
#define sys7(nr, a, b, c, d, e, f, ...) \
    syscall6(nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define sys(...) sys7(__VA_ARGS__, 0, 0, 0, 0, 0, 0)

#define SYS_eventfd2        19
#define SYS_epoll_create1   20
#define SYS_epoll_ctl       21
#define SYS_epoll_pwait     22
#define SYS_openat          56
#define SYS_close           57
#define SYS_pipe2           59
#define SYS_read            63
#define SYS_write           64
#define SYS_exit            93
#define SYS_exit_group      94
#define SYS_futex           98
#define SYS_nanosleep       101
#define SYS_clock_gettime   113
#define SYS_sched_yield     124
#define SYS_kill            129
#define SYS_tgkill          131
#define SYS_rt_sigaction    134
#define SYS_rt_sigprocmask  135
#define SYS_uname           160
#define SYS_getpid          172
#define SYS_getppid         173
#define SYS_gettid          178
#define SYS_brk             214
#define SYS_munmap          215
#define SYS_clone           220
#define SYS_execve          221
#define SYS_mmap            222
#define SYS_mprotect        226
#define SYS_wait4           260

#define PROT_READ   1
#define PROT_WRITE  2
#define PROT_EXEC   4
#define MAP_SHARED      0x01
#define MAP_PRIVATE     0x02
#define MAP_FIXED       0x10
#define MAP_ANONYMOUS   0x20

#define SIGUSR1 10
#define SIGSEGV 11
#define SIGTERM 15
#define SIGCHLD 17
#define SA_SIGINFO  4
#define SA_RESTART  0x10000000

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

#define EINTR   4
#define ECHILD  10
#define ENOSYS  38

/* CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|SETTLS|PARENT_SETTID|CHILD_CLEARTID, same as pthread_create */
#define CLONE_THREAD_FLAGS 0x7d0f00

struct timespec { long tv_sec, tv_nsec; };
/* kernel layout! */
struct sigaction {
    void *handler;
    unsigned long flags;
    void *restorer;
    unsigned long mask;
};

/* the compiler emits calls to these even with -ffreestanding */
void *memset(void *d, int c, size_t n)
{
    char *p = d;
    while (n--)
        *p++ = c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    char *p = d;
    const char *q = s;
    while (n--)
        *p++ = *q++;
    return d;
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}

static void exit(int code)
{
    for (;;)
        sys(SYS_exit_group, code);
}

/*
 * printf. Knows %s %c %d %u %x %p and the l modifier, nothing else (no
 * width, no padding). Output is built in a buffer and written with one
 * write() so lines from different threads don't get mixed.
 */
static void printf(const char *fmt, ...)
{
    char buf[512], tmp[24];
    size_t n = 0;
    va_list ap;

    va_start(ap, fmt);
    for (; *fmt && n < sizeof(buf) - 24; fmt++) {
        if (*fmt != '%') {
            buf[n++] = *fmt;
            continue;
        }
        fmt++;
        int is_long = 0;
        if (*fmt == 'l') {
            is_long = 1;
            fmt++;
        }

        if (*fmt == 's') {
            const char *s = va_arg(ap, const char *);
            while (*s && n < sizeof(buf) - 24)
                buf[n++] = *s++;
        } else if (*fmt == 'c') {
            buf[n++] = va_arg(ap, int);
        } else {
            unsigned long v;
            int base = (*fmt == 'd' || *fmt == 'u') ? 10 : 16;
            int neg = 0, i = 0;

            if (*fmt == 'p')
                v = (unsigned long)va_arg(ap, void *);
            else if (is_long)
                v = va_arg(ap, unsigned long);
            else if (*fmt == 'd')
                v = (long)va_arg(ap, int);
            else
                v = va_arg(ap, unsigned int);
            if (*fmt == 'd' && (long)v < 0) {
                neg = 1;
                v = -v;
            }
            do {
                tmp[i++] = "0123456789abcdef"[v % base];
                v /= base;
            } while (v);
            if (neg)
                buf[n++] = '-';
            while (i > 0)
                buf[n++] = tmp[--i];
        }
    }
    va_end(ap);
    sys(SYS_write, 1, buf, n);
}

#define CHECK(cond) do {                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            exit(1);                                                        \
        }                                                                   \
    } while (0)

__attribute__((unused)) static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
    sys(SYS_nanosleep, &ts, 0);
}

/* ---- threads ---- */

/*
 * Raw clone(). The child comes back from the svc on the new stack, so it
 * can't return through this function (the frame belongs to the parent).
 * We put fn and arg on the new stack beforehand; the child pops them, calls
 * fn(arg) and then does exit(0) without ever going back to C.
 *
 * *tid is set to the thread id and cleared (+ futex wake) by the kernel
 * when the thread exits, thread_join() waits for that.
 */
__attribute__((unused)) static long thread_create(void (*fn)(void *), void *arg, void *stack_top, int *tid)
{
    long *sp = stack_top;
    *--sp = (long)arg;
    *--sp = (long)fn;

    register long x8 __asm__("x8") = SYS_clone;
    register long x0 __asm__("x0") = CLONE_THREAD_FLAGS;
    register long x1 __asm__("x1") = (long)sp;
    register long x2 __asm__("x2") = (long)tid;     /* parent_tid */
    register long x3 __asm__("x3") = 0;             /* tls */
    register long x4 __asm__("x4") = (long)tid;     /* child_tid */
    __asm__ volatile("svc #0\n"
                     "cbnz x0, 1f\n"                /* parent: x0 = tid of the child */
                     "ldp x1, x0, [sp], #16\n"      /* child: x1 = fn, x0 = arg */
                     "blr x1\n"
                     "mov x8, #93\n"                /* SYS_exit (only this thread) */
                     "mov x0, #0\n"
                     "svc #0\n"
                     "1:"
                     : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory", "cc", "x30");
    return x0;
}

__attribute__((unused)) static void thread_join(int *tid)
{
    int t;
    while ((t = __atomic_load_n(tid, __ATOMIC_SEQ_CST)) != 0)
        sys(SYS_futex, tid, FUTEX_WAIT, t, 0);
}

#define THREAD_STACK_SIZE 65536

__attribute__((unused)) static void *alloc_stack(void)
{
    char *p = (char *)sys(SYS_mmap, 0, THREAD_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p + THREAD_STACK_SIZE;   /* stacks grow down */
}

__attribute__((unused)) static long fork(void)
{
    /* what fork() in libc does: clone with only SIGCHLD as flags */
    return sys(SYS_clone, SIGCHLD, 0, 0, 0, 0);
}

/* ---- startup ---- */

int main(int argc, char **argv, char **envp);
static unsigned long *auxv;

/* sp points at argc, then argv[], NULL, envp[], NULL, auxv[] */
void start_c(long *sp)
{
    int argc = sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;
    char **e = envp;

    while (*e)
        e++;
    auxv = (unsigned long *)(e + 1);
    exit(main(argc, argv, envp));
}

__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "    mov x29, #0\n"
        "    mov x30, #0\n"
        "    mov x0, sp\n"
        "    bl start_c\n");

#endif
