/*
 * linux.h - the parts of the Linux arm64 ABI we need
 *
 * Syscall numbers, errnos, flags and struct layouts as the *guest* sees
 * them. Nearly all of these have different values on macOS, so everything
 * here has an LX_ (or NR_) prefix and the unprefixed names always mean the
 * host's. Mixing the two up is the most common bug in this project.
 *
 * Values copied from the kernel's uapi headers (include/uapi/asm-generic/,
 * arch/arm64/include/uapi/asm/). Only what is actually used.
 */
#ifndef LINUX_H
#define LINUX_H

#include <stdint.h>

/* ---- errno ---- (asm-generic/errno-base.h, errno.h) */
#define LX_EPERM         1
#define LX_ENOENT        2
#define LX_ESRCH         3
#define LX_EINTR         4
#define LX_EIO           5
#define LX_ENXIO         6
#define LX_E2BIG         7
#define LX_ENOEXEC       8
#define LX_EBADF         9
#define LX_ECHILD       10
#define LX_EAGAIN       11
#define LX_ENOMEM       12
#define LX_EACCES       13
#define LX_EFAULT       14
#define LX_EBUSY        16
#define LX_EEXIST       17
#define LX_EXDEV        18
#define LX_ENODEV       19
#define LX_ENOTDIR      20
#define LX_EISDIR       21
#define LX_EINVAL       22
#define LX_ENFILE       23
#define LX_EMFILE       24
#define LX_ENOTTY       25
#define LX_EFBIG        27
#define LX_ENOSPC       28
#define LX_ESPIPE       29
#define LX_EROFS        30
#define LX_EMLINK       31
#define LX_EPIPE        32
#define LX_ERANGE       34
#define LX_EDEADLK      35
#define LX_ENAMETOOLONG 36
#define LX_ENOLCK       37
#define LX_ENOSYS       38
#define LX_ENOTEMPTY    39
#define LX_ELOOP        40
#define LX_EOVERFLOW    75
#define LX_EOPNOTSUPP   95
#define LX_ETIMEDOUT   110
/* kernel internal (linux/errno.h), never returned to userspace. see signal_deliver() */
#define LX_ERESTARTSYS 512

/* ---- syscall numbers ---- (asm-generic/unistd.h) */
#define NR_getcwd            17
#define NR_eventfd2          19
#define NR_epoll_create1     20
#define NR_epoll_ctl         21
#define NR_epoll_pwait       22
#define NR_dup               23
#define NR_dup3              24
#define NR_fcntl             25
#define NR_ioctl             29
#define NR_flock             32
#define NR_mkdirat           34
#define NR_unlinkat          35
#define NR_symlinkat         36
#define NR_linkat            37
#define NR_renameat          38
#define NR_statfs            43
#define NR_fstatfs           44
#define NR_truncate          45
#define NR_ftruncate         46
#define NR_fallocate         47
#define NR_faccessat         48
#define NR_chdir             49
#define NR_fchdir            50
#define NR_fchmod            52
#define NR_fchmodat          53
#define NR_fchownat          54
#define NR_fchown            55
#define NR_openat            56
#define NR_close             57
#define NR_pipe2             59
#define NR_getdents64        61
#define NR_lseek             62
#define NR_read              63
#define NR_write             64
#define NR_readv             65
#define NR_writev            66
#define NR_pread64           67
#define NR_pwrite64          68
#define NR_sendfile          71
#define NR_pselect6          72
#define NR_ppoll             73
#define NR_readlinkat        78
#define NR_newfstatat        79
#define NR_fstat             80
#define NR_sync              81
#define NR_fsync             82
#define NR_fdatasync         83
#define NR_utimensat         88
#define NR_exit              93
#define NR_exit_group        94
#define NR_waitid            95
#define NR_set_tid_address   96
#define NR_futex             98
#define NR_set_robust_list   99
#define NR_nanosleep        101
#define NR_clock_gettime    113
#define NR_clock_getres     114
#define NR_clock_nanosleep  115
#define NR_sched_setaffinity 122
#define NR_sched_getaffinity 123
#define NR_sched_yield      124
#define NR_kill             129
#define NR_tkill            130
#define NR_tgkill           131
#define NR_sigaltstack      132
#define NR_rt_sigsuspend    133
#define NR_rt_sigaction     134
#define NR_rt_sigprocmask   135
#define NR_rt_sigpending    136
#define NR_rt_sigreturn     139
#define NR_setpriority      140
#define NR_getpriority      141
#define NR_times            153
#define NR_setpgid          154
#define NR_getpgid          155
#define NR_getsid           156
#define NR_setsid           157
#define NR_uname            160
#define NR_getrlimit        163
#define NR_setrlimit        164
#define NR_getrusage        165
#define NR_umask            166
#define NR_prctl            167
#define NR_gettimeofday     169
#define NR_getpid           172
#define NR_getppid          173
#define NR_getuid           174
#define NR_geteuid          175
#define NR_getgid           176
#define NR_getegid          177
#define NR_gettid           178
#define NR_sysinfo          179
#define NR_brk              214
#define NR_munmap           215
#define NR_mremap           216
#define NR_clone            220
#define NR_execve           221
#define NR_mmap             222
#define NR_mprotect         226
#define NR_msync            227
#define NR_madvise          233
#define NR_wait4            260
#define NR_prlimit64        261
#define NR_renameat2        276
#define NR_getrandom        278
#define NR_membarrier       283
#define NR_copy_file_range  285
#define NR_statx            291
#define NR_rseq             293
#define NR_clone3           435
#define NR_close_range      436
#define NR_faccessat2       439
#define NR_MAX              440     /* size of the table in syscall.c */

/* ---- files ---- */
#define LX_PATH_MAX   4096      /* macOS: 1024 */

#define LX_AT_FDCWD             (-100)
#define LX_AT_SYMLINK_NOFOLLOW  0x100
#define LX_AT_REMOVEDIR         0x200
#define LX_AT_EMPTY_PATH        0x1000

/* open flags. careful: O_DIRECTORY/O_NOFOLLOW are arm64 specific, x86 has other values */
#define LX_O_ACCMODE   00000003
#define LX_O_CREAT     00000100
#define LX_O_EXCL      00000200
#define LX_O_NOCTTY    00000400
#define LX_O_TRUNC     00001000
#define LX_O_APPEND    00002000
#define LX_O_NONBLOCK  00004000
#define LX_O_DIRECTORY 00040000
#define LX_O_NOFOLLOW  00100000
#define LX_O_CLOEXEC   02000000
#define LX_O_TMPFILE   020000000    /* __O_TMPFILE */

#define LX_F_DUPFD          0
#define LX_F_GETFD          1
#define LX_F_SETFD          2
#define LX_F_GETFL          3
#define LX_F_SETFL          4
#define LX_F_DUPFD_CLOEXEC  1030

/* ioctls (asm-generic/ioctls.h) */
#define LX_TCGETS     0x5401
#define LX_TCSETS     0x5402
#define LX_TCSETSW    0x5403
#define LX_TCSETSF    0x5404
#define LX_TIOCGPGRP  0x540f
#define LX_TIOCSPGRP  0x5410
#define LX_TIOCGWINSZ 0x5413
#define LX_FIONREAD   0x541b
#define LX_FIONBIO    0x5421

/* arm64 struct stat (asm-generic/stat.h) */
struct lx_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  pad2;
    int64_t  st_blocks;
    int64_t  atime_sec, atime_nsec;
    int64_t  mtime_sec, mtime_nsec;
    int64_t  ctime_sec, ctime_nsec;
    uint32_t unused[2];
};
_Static_assert(sizeof(struct lx_stat) == 128, "struct stat");

/* followed by the name (NUL terminated, record padded to 8 bytes) */
struct lx_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
} __attribute__((packed));

struct lx_statfs {
    int64_t  f_type, f_bsize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen, f_frsize, f_flags, f_spare[4];
};

struct lx_iovec    { uint64_t base, len; };
struct lx_timespec { int64_t sec, nsec; };
struct lx_timeval  { int64_t sec, usec; };
struct lx_winsize  { uint16_t row, col, xpixel, ypixel; };
struct lx_pollfd   { int32_t fd; int16_t events, revents; };
struct lx_rlimit   { uint64_t cur, max; };

/* this is the kernel's struct termios (what TCGETS uses), not glibc's bigger one */
struct lx_termios {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line;
    uint8_t cc[19];
};

struct lx_utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domain[65];
};

struct lx_sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    char reserved[4];
};
