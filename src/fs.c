/*
 * fs.c - fd table, path lookup and the file syscalls
 *
 * There is no real filesystem layer. A guest fd is a struct file which
 * wraps a host fd, and (almost) every file syscall is forwarded to the
 * corresponding macOS call. A guest pipe is a host pipe, a guest directory
 * is a host directory below the -r rootfs dir, and so on.
 * gVisor has its own VFS and a separate "gofer" process for host files;
 * this is the part where this project cheats the most.
 *
 * What is left for us to do:
 *  - the fd table itself (per process, fork copies the table but the
 *    entries point to the same struct file)
 *  - path resolution, so that "/", ".." and absolute symlinks are relative
 *    to the guest root and not the host's
 *  - translating flags/structs/errnos, which are all different on macOS
 *  - blocking: we never block in a host read/write on a pipe or tty, we
 *    wait in task_block() until it's ready, so signals can interrupt it
 *
 * TODO: /proc (only /proc/self/exe is special-cased), sockets, file locks
 * (fcntl locks and flock just return success)
 */
#include "ivisor.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

const char *rootfs = "";    /* host dir that is the guest's /. "" means the host's own root */
int fg_pgid;                /* foreground process group of "the terminal", set by TIOCSPGRP */

#define IO_MAX (1ul << 30)  /* biggest single read/write we do */

/*
 * macOS errno -> -linux errno. 1..34 are the same on both, except that
 * EAGAIN and EDEADLK are swapped (11 <-> 35). Above that nothing matches.
 */
long host_errno(void)
{
    switch (errno) {
    case EAGAIN:        return -LX_EAGAIN;
    case EDEADLK:       return -LX_EDEADLK;
    case ENAMETOOLONG:  return -LX_ENAMETOOLONG;
    case ENOLCK:        return -LX_ENOLCK;
    case ENOSYS:        return -LX_ENOSYS;
    case ENOTEMPTY:     return -LX_ENOTEMPTY;
    case ELOOP:         return -LX_ELOOP;
    case EOVERFLOW:     return -LX_EOVERFLOW;
    case ENOTSUP:       return -LX_EOPNOTSUPP;
    case ETIMEDOUT:     return -LX_ETIMEDOUT;
    }
    if (errno <= 34)
        return -errno;
    return -LX_EIO;     /* XXX add more as they show up */
}

/* ---------- struct file / fd table ---------- */

struct file *file_new(int type, int hfd)
{
    struct file *f = calloc(1, sizeof(*f));
    struct stat st;

    f->refs = 1;
    f->type = type;
    f->hfd = hfd;
    f->hfd2 = -1;
    /* everything that isn't a regular file or directory might block (pipe, tty, device) */
    if (type == F_HOST && fstat(hfd, &st) == 0)
        f->can_block = !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode);
    return f;
}

void file_put(struct file *f)
{
    if (--f->refs > 0)
        return;
    if (f->dir)
        closedir(f->dir);
    close(f->hfd);      /* for pipes this is what gives the other side EOF/EPIPE */
    if (f->hfd2 >= 0)
        close(f->hfd2);
    free(f->path);
    free(f);
}

/*
 * Look up an fd. Takes a reference because the syscall might sleep with
 * the bkl dropped and another thread could close the fd in the meantime.
 */
struct file *fd_get(struct process *p, int fd)
{
    if (fd < 0 || fd >= NFD || !p->fd[fd])
        return NULL;
    p->fd[fd]->refs++;
    return p->fd[fd];
}

/* put f in the lowest free slot >= min. eats the caller's reference (also on error) */
int fd_install(struct process *p, struct file *f, int min, bool cloexec)
{
    if (min < 0)
        min = 0;
    for (int fd = min; fd < NFD; fd++) {
        if (p->fd[fd])
            continue;
        p->fd[fd] = f;
        p->cloexec[fd] = cloexec;
        return fd;
    }
    file_put(f);
    return -LX_EMFILE;
}

void fs_init(struct process *init)
{
    /* stdin/stdout/stderr of the guest = ours */
    for (int fd = 0; fd < 3; fd++) {
        struct file *f = file_new(F_HOST, dup(fd));
        f->flags = 2;   /* O_RDWR */
        fd_install(init, f, fd, false);
    }
}

/* ---------- paths ---------- */

/* absolute guest path -> host path */
static void host_path(const char *guest, char *host)
{
    /* /dev is passed through to the host so /dev/null, /dev/tty, /dev/urandom just work */
    if (strncmp(guest, "/dev/", 5) == 0 || strcmp(guest, "/dev") == 0)
        snprintf(host, LX_PATH_MAX, "%s", guest);
    else
        snprintf(host, LX_PATH_MAX, "%s%s", rootfs, guest);
}

/*
 * Resolve (dirfd, path) to an absolute guest path without any ".", ".." or
 * symlinks in it. If !follow a symlink in the last component is left alone
 * (for lstat, unlink, readlink, ...).
 *
 * We can't let the host kernel do this because of absolute symlinks: on
 * alpine /bin/sh -> /bin/busybox, and the host would look for /bin/busybox
 * in *its* root. Same for "..", which could walk out of the rootfs. So walk
 * the path one component at a time and readlink() each one.
 *
 * Costs a readlink syscall per component, could cache this.
 */
static int path_resolve(struct task *t, int dirfd, const char *path, bool follow, char *out)
{
    struct process *p = t->p;
    char todo[LX_PATH_MAX], tmp[LX_PATH_MAX], host[LX_PATH_MAX], link[LX_PATH_MAX];
    int nlinks = 0;

    if (path[0] == '\0')
        return -LX_ENOENT;
    if (strcmp(path, "/proc/self/exe") == 0) {
        /* hack: there is no /proc but this one gets used a lot */
        strcpy(out, p->exe);
        return 0;
    }
    if (strlen(path) >= sizeof(todo))
        return -LX_ENAMETOOLONG;

    /* where do we start. 'out' is built without trailing slash, so "" is the root */
    if (path[0] == '/') {
        out[0] = '\0';
    } else if (dirfd == LX_AT_FDCWD) {
        strcpy(out, p->cwd);
    } else {
        if (dirfd < 0 || dirfd >= NFD || !p->fd[dirfd])
            return -LX_EBADF;
        if (!p->fd[dirfd]->path)
            return -LX_ENOTDIR;
        strcpy(out, p->fd[dirfd]->path);
    }
    if (strcmp(out, "/") == 0)
        out[0] = '\0';

    strcpy(todo, path);
    char *c = todo;
    for (;;) {
        c += strspn(c, "/");
        if (*c == '\0')
            break;
        size_t n = strcspn(c, "/");     /* length of this component */
        size_t len = strlen(out);
        char *rest = c + n;
        bool last = rest[strspn(rest, "/")] == '\0';

        if (n == 1 && c[0] == '.') {
            c = rest;
            continue;
        }
        if (n == 2 && c[0] == '.' && c[1] == '.') {
            char *slash = strrchr(out, '/');
            if (slash)
                *slash = '\0';  /* if there is none we're at the root and stay there */
            c = rest;
            continue;
        }

        if (len + 1 + n >= LX_PATH_MAX)
            return -LX_ENAMETOOLONG;
        out[len] = '/';
        memcpy(out + len + 1, c, n);
        out[len + 1 + n] = '\0';
        c = rest;

        if (last && !follow)
            break;
        host_path(out, host);
        ssize_t k = readlink(host, link, sizeof(link) - 1);
        if (k < 0)
            continue;   /* not a symlink. or doesn't exist, the actual syscall will notice */
        link[k] = '\0';

        /* symlink: continue with "<target>/<rest of the path>" */
        if (++nlinks > 40)
            return -LX_ELOOP;
        if (snprintf(tmp, sizeof(tmp), "%s/%s", link, rest) >= (int)sizeof(tmp))
            return -LX_ENAMETOOLONG;
        strcpy(todo, tmp);
        c = todo;
        if (link[0] == '/')
            out[0] = '\0';      /* absolute: back to the guest root */
        else
            out[len] = '\0';    /* relative: drop the link name itself */
    }

    if (out[0] == '\0')
        strcpy(out, "/");
    return 0;
}

/* read a path from user memory and resolve it. guest (may be NULL) gets the guest path */
static int user_path(struct task *t, int dirfd, uint64_t upath, bool follow, char *host, char *guest)
{
    char path[LX_PATH_MAX], gbuf[LX_PATH_MAX];
    int ret;

    if (!guest)
        guest = gbuf;
    ret = str_from_guest(t->p->mm, path, upath, sizeof(path));
    if (ret < 0)
        return ret;
    ret = path_resolve(t, dirfd, path, follow, guest);
    if (ret < 0)
        return ret;
    host_path(guest, host);
    return 0;
}

/* open a file for the kernel itself (used by exec) */
int file_open(struct task *t, const char *path, char *guest_abs, struct file **out)
{
    char guest[LX_PATH_MAX], host[LX_PATH_MAX];
    int ret;

    ret = path_resolve(t, LX_AT_FDCWD, path, true, guest);
    if (ret < 0)
        return ret;
    host_path(guest, host);
    int hfd = open(host, O_RDONLY);
    if (hfd < 0)
        return host_errno();
    if (guest_abs)
        strcpy(guest_abs, guest);
    *out = file_new(F_HOST, hfd);
    return 0;
}

/* ---------- open/close/dup/pipe ---------- */

/* dirfd, path, flags, mode */
SYSCALL(openat)
{
    char host[LX_PATH_MAX], guest[LX_PATH_MAX];
    int flags = a[2];
    int ret;

    if (flags & LX_O_TMPFILE)
        return -LX_EOPNOTSUPP;      /* python falls back to mkstemp-style names */

    /* O_CREAT|O_EXCL must fail on a dangling symlink instead of creating its target */
    bool follow = true;
    if (flags & LX_O_NOFOLLOW)
        follow = false;
    if ((flags & LX_O_CREAT) && (flags & LX_O_EXCL))
        follow = false;
    ret = user_path(t, a[0], a[1], follow, host, guest);
    if (ret < 0)
        return ret;

    /* O_RDONLY/WRONLY/RDWR are 0/1/2 everywhere, the rest has different values on macOS */
    int hflags = (flags & LX_O_ACCMODE) | O_NOCTTY;
    if (flags & LX_O_CREAT)     hflags |= O_CREAT;
    if (flags & LX_O_EXCL)      hflags |= O_EXCL;
    if (flags & LX_O_TRUNC)     hflags |= O_TRUNC;
    if (flags & LX_O_APPEND)    hflags |= O_APPEND;
    if (flags & LX_O_DIRECTORY) hflags |= O_DIRECTORY;
    if (flags & LX_O_NOFOLLOW)  hflags |= O_NOFOLLOW;
    /* O_NONBLOCK is not passed down on purpose, we emulate it (see file_wait) */

    int hfd = open(host, hflags, (mode_t)a[3]);
    if (hfd < 0)
        return host_errno();

    struct file *f = file_new(F_HOST, hfd);
    struct stat st;
    f->flags = flags & (LX_O_ACCMODE | LX_O_APPEND | LX_O_NONBLOCK);
    if (fstat(hfd, &st) == 0 && S_ISDIR(st.st_mode))
        f->path = strdup(guest);    /* remember where it is for openat(fd, "rel/path") and fchdir */
    return fd_install(t->p, f, 0, flags & LX_O_CLOEXEC);
}

SYSCALL(close)
{
    int fd = a[0];

    if (fd < 0 || fd >= NFD || !t->p->fd[fd])
        return -LX_EBADF;
    file_put(t->p->fd[fd]);
    t->p->fd[fd] = NULL;
    return 0;
}

/* first, last, flags. glibc's posix_spawn/closefrom use this and without it they want /proc/self/fd */
SYSCALL(close_range)
{
    struct process *p = t->p;

    for (uint64_t fd = a[0]; fd <= a[1] && fd < NFD; fd++) {
        if (!p->fd[fd])
            continue;
        if (a[2] & 4) {     /* CLOSE_RANGE_CLOEXEC */
            p->cloexec[fd] = true;
        } else {
            file_put(p->fd[fd]);
            p->fd[fd] = NULL;
        }
    }
    return 0;
}

SYSCALL(dup)
{
    struct file *f = fd_get(t->p, a[0]);

    if (!f)
        return -LX_EBADF;
    return fd_install(t->p, f, 0, false);   /* the ref from fd_get becomes the new fd's ref */
}

/* oldfd, newfd, flags */
SYSCALL(dup3)
{
    struct process *p = t->p;
    int newfd = a[1];

    if (newfd < 0 || newfd >= NFD || a[0] == a[1])
        return -LX_EINVAL;
    struct file *f = fd_get(p, a[0]);
    if (!f)
        return -LX_EBADF;
    if (p->fd[newfd])
        file_put(p->fd[newfd]);
    p->fd[newfd] = f;
    p->cloexec[newfd] = (a[2] & LX_O_CLOEXEC) != 0;
    return newfd;
}

/* int fds[2], flags */
SYSCALL(pipe2)
{
    struct process *p = t->p;
    int h[2], fds[2];

    if (pipe(h) < 0)
        return host_errno();

    for (int i = 0; i < 2; i++) {
        /*
         * Host side is always nonblocking. Blocking pipes are emulated in
         * file_wait(), otherwise a thread stuck in a host read()/write()
         * could not be interrupted by a guest signal.
         */
        fcntl(h[i], F_SETFL, O_NONBLOCK);
        struct file *f = file_new(F_HOST, h[i]);
        f->flags = i | (a[1] & LX_O_NONBLOCK);  /* i: 0 = O_RDONLY, 1 = O_WRONLY */
        fds[i] = fd_install(p, f, 0, a[1] & LX_O_CLOEXEC);
    }

    if (fds[0] < 0 || fds[1] < 0 || copy_to_guest(p->mm, a[0], fds, sizeof(fds)) < 0) {
        /* undo */
        for (int i = 0; i < 2; i++) {
            if (fds[i] >= 0) {
                file_put(p->fd[fds[i]]);
                p->fd[fds[i]] = NULL;
            }
        }
        if (fds[0] < 0 || fds[1] < 0)
            return -LX_EMFILE;
        return -LX_EFAULT;
    }
    return 0;
}

/* ---------- read/write ---------- */

/*
 * Wait until hfd is readable/writable (events = POLLIN/POLLOUT). Returns 0
 * when ready, -EAGAIN if the guest fd is nonblocking, -ERESTARTSYS if a
 * signal came in. Regular files are always ready.
 */
int file_wait(struct task *t, struct file *f, int hfd, short events)
{
    while (f->can_block) {
        struct pollfd pfd = { .fd = hfd, .events = events };

        /* quick check first so we don't drop the bkl when data is already there */
        if (poll(&pfd, 1, 0) != 0)
            break;      /* ready, or an error which the real read/write will report */
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (signal_pending(t))
            return -LX_ERESTARTSYS;
        task_block(t, &pfd, 1, -1);
    }
    return 0;
}

static size_t iov_total(struct lx_iovec *iov, int niov)
{
    size_t total = 0;

    for (int i = 0; i < niov; i++)
        total += iov[i].len;
    return MIN(total, IO_MAX);
}

/*
 * All I/O goes through a temporary buffer in host memory. Two reasons:
 * a user buffer is not contiguous for us (every 4k page is a different
 * frame), and we drop the bkl during the host call so the user mapping
 * could change under us.
 * XXX one malloc per read/write. A per-task buffer would be better.
 */
static long do_read(struct task *t, struct file *f, struct lx_iovec *iov, int niov, int64_t off)
{
    size_t total = iov_total(iov, niov);
    char *buf = malloc(total + 1);
    ssize_t n;
    long ret;

    for (;;) {
        ret = file_wait(t, f, f->hfd, POLLIN);
        if (ret < 0)
            goto out;

        pthread_mutex_unlock(&bkl);
        if (off < 0)
            n = read(f->hfd, buf, total);
        else
            n = pread(f->hfd, buf, total, off);
        int err = errno;
        pthread_mutex_lock(&bkl);
        errno = err;

        /* our pipes are nonblocking on the host: someone else may have emptied it first */
        if (n < 0 && errno == EAGAIN && f->can_block)
            continue;
        break;
    }
    if (n < 0) {
        ret = host_errno();
        goto out;
    }

    /* copy out to the iovecs */
    size_t copied = 0;
    for (int i = 0; i < niov && copied < (size_t)n; i++) {
        size_t chunk = MIN(iov[i].len, n - copied);
        if (copy_to_guest(t->p->mm, iov[i].base, buf + copied, chunk) < 0) {
            ret = -LX_EFAULT;
            goto out;
        }
        copied += chunk;
    }
    ret = n;
out:
    free(buf);
    return ret;
}

static long do_write(struct task *t, struct file *f, struct lx_iovec *iov, int niov, int64_t off)
{
    size_t total = iov_total(iov, niov);
    char *buf = malloc(total + 1);
    size_t done = 0;
    long ret = 0;

    /* collect everything first so a writev is one write on the host (matters for pipes) */
    size_t n = 0;
    for (int i = 0; i < niov && n < total; i++) {
        size_t chunk = MIN(iov[i].len, total - n);
        if (copy_from_guest(t->p->mm, buf + n, iov[i].base, chunk) < 0) {
            free(buf);
            return -LX_EFAULT;
        }
        n += chunk;
    }

    /* a blocking write has to write everything, so loop until done */
    while (done < total) {
        ret = file_wait(t, f, f->hfd, POLLOUT);
        if (ret < 0)
            break;

        pthread_mutex_unlock(&bkl);
        ssize_t w;
        if (off < 0)
            w = write(f->hfd, buf + done, total - done);
        else
            w = pwrite(f->hfd, buf + done, total - done, off + done);
        int err = errno;
        pthread_mutex_lock(&bkl);
        errno = err;

        if (w < 0 && errno == EAGAIN && f->can_block)
            continue;
        if (w < 0) {
            ret = host_errno();
            if (errno == EPIPE)
                signal_send(t->p, t, LX_SIGPIPE);   /* host SIGPIPE is ignored, see main() */
            break;
        }
        done += w;
    }
    free(buf);

    /* if we wrote something report that, even if we then got an error or a signal */
    if (done > 0)
        return done;
    return ret;
}

static long rw(struct task *t, int fd, struct lx_iovec *iov, int niov, int64_t off, bool wr)
{
    struct file *f = fd_get(t->p, fd);
    long ret;

    if (!f)
        return -LX_EBADF;
    if (f->type == F_EVENTFD) {
        if (wr)
            ret = eventfd_write(t, f, iov[0].base, iov[0].len);
        else
            ret = eventfd_read(t, f, iov[0].base, iov[0].len);
    } else if (f->type != F_HOST) {
        ret = -LX_EINVAL;   /* epoll fd */
    } else if (wr) {
        ret = do_write(t, f, iov, niov, off);
    } else {
        ret = do_read(t, f, iov, niov, off);
    }
    file_put(f);
    return ret;
}

#define MAX_IOV 256     /* linux allows 1024 */

/* fd, iov, iovcnt */
static long rwv(struct task *t, uint64_t *a, bool wr)
{
    struct lx_iovec iov[MAX_IOV];

    if (a[2] > MAX_IOV)
        return -LX_EINVAL;
    if (copy_from_guest(t->p->mm, iov, a[1], a[2] * sizeof(struct lx_iovec)) < 0)
        return -LX_EFAULT;
    return rw(t, a[0], iov, a[2], -1, wr);
}

SYSCALL(read)
{
    struct lx_iovec iov = { a[1], a[2] };
    return rw(t, a[0], &iov, 1, -1, false);
}

SYSCALL(write)
{
    struct lx_iovec iov = { a[1], a[2] };
    return rw(t, a[0], &iov, 1, -1, true);
}

SYSCALL(pread64)
{
    struct lx_iovec iov = { a[1], a[2] };
    return rw(t, a[0], &iov, 1, a[3], false);
}

SYSCALL(pwrite64)
{
    struct lx_iovec iov = { a[1], a[2] };
    return rw(t, a[0], &iov, 1, a[3], true);
}

SYSCALL(readv)
{
    return rwv(t, a, false);
}

SYSCALL(writev)
{
    return rwv(t, a, true);
}

/* fd, offset, whence */
SYSCALL(lseek)
{
    struct file *f = fd_get(t->p, a[0]);
    long ret;

    if (!f)
        return -LX_EBADF;
    if (f->type != F_HOST) {
        ret = -LX_ESPIPE;
    } else if (a[2] > 2) {
        ret = -LX_EINVAL;   /* SEEK_DATA/SEEK_HOLE are swapped on macOS, not worth it */
    } else if (f->dir && a[2] == 0) {
        /* rewinddir(): the DIR has its own position/buffer, lseek on the fd is not enough */
        seekdir(f->dir, a[1]);
        ret = a[1];
    } else {
        ret = lseek(f->hfd, a[1], a[2]);
        if (ret < 0)
            ret = host_errno();
    }
    file_put(f);
    return ret;
}
