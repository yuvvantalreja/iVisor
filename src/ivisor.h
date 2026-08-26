/*
 * ivisor.h - everything shared between the .c files
 *
 * Main structs:
 *   process  - thread group (mm + fd table + sighandlers)
 *   task     - one guest thread. 1 task == 1 pthread == 1 vcpu
 *   mm       - address space (page tables + vma list)
 *   file     - open file, always wraps a host fd
 *
 * Locking: one big lock (bkl) around all kernel code. It is dropped only
 * while the vcpu is running guest code and while a task sleeps in
 * task_block(). Not scalable, but I don't have to think about lock ordering.
 */
#ifndef IVISOR_H
#define IVISOR_H

#include <Hypervisor/Hypervisor.h>
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linux.h"

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

extern int debug;   /* -d */
#define DBG(...) do { if (debug) fprintf(stderr, "[dbg] " __VA_ARGS__); } while (0)

/* guest pages are 4k even though the host (and stage 2) uses 16k */
#define PAGE          4096ul
#define PAGE_DOWN(x)  ((uint64_t)(x) & ~(PAGE - 1))
#define PAGE_UP(x)    PAGE_DOWN((uint64_t)(x) + PAGE - 1)

/*
 * Address space layout. 39-bit VAs (T0SZ=25) so the page tables are only
 * 3 levels deep. Linux supports this config too (VA_BITS=39) so userspace
 * doesn't care.
 */
#define RAM_IPA       0x40000000ul           /* where guest RAM sits in IPA space */
#define KERNEL_VA     0xffffff8000000000ul   /* bottom of the TTBR1 half, vectors live here */
#define USER_VA_END   (1ul << 39)
#define PIE_BASE      0x1000000000ul         /* ET_DYN main binary */
#define MMAP_BASE     0x2000000000ul         /* mmap area grows up from here */
#define STACK_TOP     0x7ffffff000ul
#define STACK_SIZE    (8ul << 20)

/* stage 1 descriptor bits, 4k granule. L1/L2/L3 index = va bits 38:30 / 29:21 / 20:12 */
#define PTE_VALID  (1ul << 0)
#define PTE_TABLE  (1ul << 1)     /* table desc at L1/L2, page desc at L3 (same bit) */
#define PTE_USER   (1ul << 6)     /* AP[1] */
#define PTE_RO     (1ul << 7)     /* AP[2] */
#define PTE_SHARED (3ul << 8)     /* SH = inner shareable */
#define PTE_AF     (1ul << 10)    /* access flag, must be set or we get AF faults */
#define PTE_NG     (1ul << 11)    /* not global => tagged with ASID */
#define PTE_PXN    (1ul << 53)
#define PTE_UXN    (1ul << 54)
#define PTE_ADDR   0x0000fffffffff000ul

enum file_type { F_HOST, F_EVENTFD, F_EPOLL };

struct file {
    int refs;
    enum file_type type;
    int hfd;              /* host fd. for eventfd: read end of a pipe, for epoll: a kqueue */
    int hfd2;             /* eventfd: write end of the pipe, otherwise -1 */
    uint32_t flags;       /* linux O_* flags we track ourselves (accmode, NONBLOCK, APPEND) */
    bool can_block;       /* pipe/tty/etc, i.e. not a regular file or dir */
    uint64_t counter;     /* eventfd */
    DIR *dir;             /* for getdents64, opened lazily */
    char *path;           /* guest path, only set for directories (needed for openat(dirfd, ..)) */
};

struct vma {
    uint64_t start, end;  /* [start, end) */
    int prot, flags;      /* LX_PROT_*, LX_MAP_* */
    struct file *file;    /* NULL for anonymous */
    uint64_t file_off;    /* offset in file of 'start' */
    uint64_t file_end;    /* va where file data stops, rest is zero (bss) */
    struct vma *next;     /* list is sorted by start */
};

struct mm {
    int refs;
    uint64_t pgd;         /* IPA of L1 table */
    int asid;
    struct vma *vmas;
    uint64_t brk_start, brk;
    uint64_t vdso;        /* base of vdso text */
};

#define NFD 1024

struct process {
    int pid, pgid, sid;
    struct process *parent, *next;
    struct mm *mm;
    struct file *fd[NFD];
    bool cloexec[NFD];
    struct lx_sigaction sigact[LX_NSIG + 1];
    uint64_t pending;             /* pending signals for the whole process, bit (sig-1) */
    char cwd[LX_PATH_MAX], exe[LX_PATH_MAX];
    int nthreads;
    bool exiting;                 /* exit_group/fatal signal: all threads should die */
    bool zombie;                  /* dead but not yet wait()ed for */
    int exit_status;              /* in wait4 format */
    struct task *vfork_parent;    /* parent task blocked in vfork, wake on exec/exit */
};

/* user register state. used for clone, signals and exec */
struct cpu_ctx {
    uint64_t x[31], sp, pc, pstate, tpidr, fpcr, fpsr;
    __uint128_t v[32];
};

struct task {
    int tid;
    struct process *p;
    struct task *next;

    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit;
    bool vcpu_live;
    int wake_r, wake_w;           /* self pipe, see task_block() */

    int *started;                 /* points into task_start()'s frame */
    bool killed;                  /* told to exit by an exec in another thread */
    bool vfork_wait;
    struct cpu_ctx ctx;           /* initial regs (from clone) */
    char **boot_argv, **boot_envp;  /* only for the first task */

    /* signals */
    uint64_t sigmask, pending;
    uint64_t saved_sigmask;       /* for sigsuspend/ppoll/epoll_pwait */
    bool have_saved_sigmask;
    bool restart;                 /* syscall returned ERESTARTSYS */
    uint64_t restart_x0;
    struct lx_stack altstack;

    uint64_t clear_child_tid;
    uint32_t *futex_key;          /* non-NULL while waiting on a futex */
    struct task *futex_next;
};

/* platform.c */
extern uint8_t *ram;
extern int64_t realtime_offset;

static inline void *ipa_to_host(uint64_t ipa)
{
    return ram + (ipa - RAM_IPA);
}

void platform_init(uint64_t ram_mb);
uint64_t frame_alloc(void);       /* returns IPA of a zeroed frame, refcount 1 */
void frame_ref(uint64_t ipa);
void frame_unref(uint64_t ipa);

enum { EV_TRAP, EV_KICK };        /* vcpu_run() return values */
int vcpu_create(struct task *t);
void vcpu_destroy(struct task *t);
int vcpu_run(struct task *t);
void vcpu_kick(struct task *t);
void vcpu_set_mm(struct task *t);
void tlb_flush(void);
void dump_regs(struct task *t);

uint64_t reg_get(struct task *t, hv_reg_t r);
void reg_set(struct task *t, hv_reg_t r, uint64_t v);
uint64_t sys_get(struct task *t, hv_sys_reg_t r);
void sys_set(struct task *t, hv_sys_reg_t r, uint64_t v);
void ctx_save(struct task *t, struct cpu_ctx *c);
void ctx_load(struct task *t, const struct cpu_ctx *c);

/* when the vcpu is stopped the user pc/sp/pstate are in these (see platform.c) */
#define REG_X(n)    ((hv_reg_t)(HV_REG_X0 + (n)))
#define USER_PC     HV_SYS_REG_ELR_EL1
#define USER_SP     HV_SYS_REG_SP_EL0
#define USER_PSTATE HV_SYS_REG_SPSR_EL1

uint64_t mono_ns(void);
uint64_t real_ns(void);
void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

/* mm.c */
struct mm *mm_new(void);
struct mm *mm_fork(struct mm *old);
void mm_put(struct mm *mm);
long mm_map(struct mm *mm, uint64_t addr, uint64_t len, int prot, int flags, struct file *f, uint64_t off);
struct vma *mm_find(struct mm *mm, uint64_t addr);
uint64_t mm_find_gap(struct mm *mm, uint64_t len);
int mm_fault(struct mm *mm, uint64_t va, int access);
void mm_map_frame(struct mm *mm, uint64_t va, uint64_t ipa, int prot);
void *guest_ptr(struct mm *mm, uint64_t va, bool write);
int copy_from_guest(struct mm *mm, void *dst, uint64_t va, size_t n);
int copy_to_guest(struct mm *mm, uint64_t va, const void *src, size_t n);
int str_from_guest(struct mm *mm, char *dst, uint64_t va, size_t max);

/* elf.c */
void vdso_init(void);
int do_exec(struct task *t, const char *path, char **argv, char **envp);

/* task.c */
extern pthread_mutex_t bkl;
extern _Thread_local struct task *current;
extern struct process *procs;
extern struct task *tasks;
extern bool trace;

struct process *process_new(struct process *parent);
struct process *process_find(int pid);
struct task *task_new(struct process *p);
int task_start(struct task *t);
int task_block(struct task *t, struct pollfd *fds, int nfds, int64_t timeout_ns);
void task_wake(struct task *t);
void task_exit(struct task *t) __attribute__((noreturn));
void process_kill(struct process *p, int status);
void kill_other_threads(struct task *t);
void vfork_done(struct process *p);

/* signal.c */
bool signal_pending(struct task *t);
void signal_send(struct process *p, struct task *t, int sig);  /* t == NULL -> whole process */
void signal_fault(struct task *t, int sig, int code, uint64_t addr);
void signal_deliver(struct task *t);
void signal_exec_reset(struct task *t);
int set_temp_sigmask(struct task *t, uint64_t umask);

/* futex.c */
int futex_wake(uint32_t *key, int n);

/* fs.c */
extern const char *rootfs;
extern int fg_pgid;

void fs_init(struct process *init);
struct file *file_new(int type, int hfd);
void file_put(struct file *f);
struct file *fd_get(struct process *p, int fd);   /* takes a ref, caller must file_put() */
int fd_install(struct process *p, struct file *f, int min, bool cloexec);
int file_open(struct task *t, const char *path, char *guest_abs, struct file **out);
int file_wait(struct task *t, struct file *f, int hfd, short events);
long host_errno(void);

/* poll.c */
long eventfd_read(struct task *t, struct file *f, uint64_t ubuf, size_t len);
long eventfd_write(struct task *t, struct file *f, uint64_t ubuf, size_t len);

/* syscall.c */
void syscall_dispatch(struct task *t);

/*
 * syscall handlers. They all get the 6 raw args and return the value for x0
 * (negative linux errno on error).
 */
#define SYSCALL(name) long sys_##name(struct task *t, uint64_t *a)

/* mm.c */
SYSCALL(mmap);
SYSCALL(munmap);
SYSCALL(mprotect);
SYSCALL(brk);
SYSCALL(madvise);
/* elf.c */
SYSCALL(execve);
/* task.c */
SYSCALL(clone);
SYSCALL(exit);
SYSCALL(exit_group);
SYSCALL(wait4);
SYSCALL(waitid);
/* signal.c */
SYSCALL(rt_sigaction);
SYSCALL(rt_sigprocmask);
SYSCALL(rt_sigpending);
SYSCALL(rt_sigsuspend);
SYSCALL(rt_sigreturn);
SYSCALL(sigaltstack);
SYSCALL(kill);
SYSCALL(tkill);
SYSCALL(tgkill);
/* futex.c */
SYSCALL(futex);
/* fs.c */
SYSCALL(openat);
SYSCALL(close);
SYSCALL(close_range);
SYSCALL(read);
SYSCALL(write);
SYSCALL(readv);
SYSCALL(writev);
SYSCALL(pread64);
SYSCALL(pwrite64);
SYSCALL(lseek);
SYSCALL(fstat);
SYSCALL(newfstatat);
SYSCALL(readlinkat);
SYSCALL(faccessat);
SYSCALL(getdents64);
SYSCALL(getcwd);
SYSCALL(chdir);
SYSCALL(fchdir);
SYSCALL(mkdirat);
SYSCALL(unlinkat);
SYSCALL(renameat);
SYSCALL(symlinkat);
SYSCALL(linkat);
SYSCALL(truncate);
SYSCALL(ftruncate);
SYSCALL(fchmod);
SYSCALL(fchmodat);
SYSCALL(statfs);
SYSCALL(fcntl);
SYSCALL(ioctl);
SYSCALL(dup);
SYSCALL(dup3);
SYSCALL(pipe2);
/* poll.c */
SYSCALL(ppoll);
SYSCALL(pselect6);
SYSCALL(epoll_create1);
SYSCALL(epoll_ctl);
SYSCALL(epoll_pwait);
SYSCALL(eventfd2);

#endif
