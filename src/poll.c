/*
 * poll.c - ppoll/pselect, epoll, eventfd
 *
 * Since every guest fd is a host fd underneath, we let the host figure out
 * readiness:
 *
 *   ppoll/pselect -> poll() on the host fds
 *   epoll         -> a kqueue. EPOLLIN = EVFILT_READ, EPOLLOUT = EVFILT_WRITE,
 *                    EPOLLET = EV_CLEAR, EPOLLONESHOT = EV_ONESHOT. The
 *                    64 bit epoll_data is stored in the kevent's udata.
 *   eventfd       -> a counter + a host pipe that contains one byte exactly
 *                    when the counter is != 0, so that poll/kqueue on it
 *                    do the right thing
 *
 * All of them sleep in task_block() like everything else.
 *
 * Known differences from real epoll:
 *  - a fd registered for IN|OUT can produce two events instead of one
 *    combined event (two kqueue filters)
 *  - EPOLL_CTL_ADD of something already registered doesn't give EEXIST
 *  - EPOLLEXCLUSIVE, EPOLLWAKEUP are ignored, EFD_SEMAPHORE too
 */
#include "ivisor.h"
#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

#define MAX_POLLFDS 1024
#define MAX_EVENTS  64      /* per epoll_wait call */

/* read an optional timespec. *ns = -1 means no timeout */
static int get_timeout(struct mm *mm, uint64_t uts, int64_t *ns)
{
    struct lx_timespec ts;

    *ns = -1;
    if (!uts)
        return 0;
    if (copy_from_guest(mm, &ts, uts, sizeof(ts)) < 0)
        return -LX_EFAULT;
    *ns = ts.sec * 1000000000ll + ts.nsec;
    return 0;
}

/* ---------- poll / select ---------- */

static long do_poll(struct task *t, struct lx_pollfd *fds, int nfds, int64_t timeout_ns)
{
    struct pollfd hfds[nfds + 1];
    struct file *files[nfds + 1];
    int64_t deadline = -1;
    long ret = 0;

    if (timeout_ns >= 0)
        deadline = mono_ns() + timeout_ns;

    for (int i = 0; i < nfds; i++) {
        /* keep a ref so the host fd can't go away while we sleep */
        files[i] = fd_get(t->p, fds[i].fd);
        hfds[i].fd = files[i] ? files[i]->hfd : -1;     /* poll ignores negative fds */
        hfds[i].events = fds[i].events & (LX_POLLIN | LX_POLLPRI | LX_POLLOUT);
        if (fds[i].events & LX_POLLRDNORM)
            hfds[i].events |= POLLIN;
        if (fds[i].events & LX_POLLWRNORM)
            hfds[i].events |= POLLOUT;

        fds[i].revents = 0;
        if (fds[i].fd >= 0 && !files[i]) {
            fds[i].revents = LX_POLLNVAL;
            ret++;
        }
    }

    for (;;) {
        int n = poll(hfds, nfds, 0);
        if (n > 0 || ret > 0) {
            if (n > 0)
                ret += n;
            break;
        }
        int64_t left = -1;
        if (deadline >= 0) {
            left = deadline - (int64_t)mono_ns();
            if (left <= 0)
                break;
        }
        if (signal_pending(t)) {
            ret = -LX_EINTR;
            break;
        }
        task_block(t, hfds, nfds, left);
    }

    for (int i = 0; i < nfds; i++) {
        if (!files[i])
            continue;
        /* POLLIN/PRI/OUT/ERR/HUP/NVAL have the same values, the *NORM ones don't */
        fds[i].revents = hfds[i].revents & 0x3f;
        if (hfds[i].revents & POLLIN)
            fds[i].revents |= fds[i].events & LX_POLLRDNORM;
        if (hfds[i].revents & POLLOUT)
            fds[i].revents |= fds[i].events & LX_POLLWRNORM;
        file_put(files[i]);
    }
    return ret;
}

/* fds, nfds, timeout, sigmask, sigsetsize */
SYSCALL(ppoll)
{
    struct mm *mm = t->p->mm;
    struct lx_pollfd fds[MAX_POLLFDS];
    uint64_t nfds = a[1];
    int64_t timeout;

    if (nfds > MAX_POLLFDS)
        return -LX_EINVAL;
    if (copy_from_guest(mm, fds, a[0], nfds * sizeof(struct lx_pollfd)) < 0)
        return -LX_EFAULT;
    if (get_timeout(mm, a[2], &timeout) < 0)
        return -LX_EFAULT;
    if (a[3] && set_temp_sigmask(t, a[3]) < 0)
        return -LX_EFAULT;

    long ret = do_poll(t, fds, nfds, timeout);
    if (ret >= 0 && copy_to_guest(mm, a[0], fds, nfds * sizeof(struct lx_pollfd)) < 0)
        return -LX_EFAULT;
    return ret;
}

/*
 * nfds, readfds, writefds, exceptfds, timeout, sigmask
 * Implemented by converting the bitmaps to a pollfd array and back.
 * Note the 6th arg is not a sigset but a pointer to { sigset_t *, size_t }.
 */
SYSCALL(pselect6)
{
    struct mm *mm = t->p->mm;
    struct lx_pollfd fds[MAX_POLLFDS];
    uint8_t set[3][MAX_POLLFDS / 8];    /* 0 = read, 1 = write, 2 = except */
    uint64_t sig[2] = {0, 0};
    int64_t timeout;
    int nfds = a[0];
    int n = 0;

    if (nfds < 0 || nfds > MAX_POLLFDS)
        return -LX_EINVAL;
    size_t bytes = (nfds + 7) / 8;

    memset(set, 0, sizeof(set));
    for (int k = 0; k < 3; k++) {
        if (a[1 + k] && copy_from_guest(mm, set[k], a[1 + k], bytes) < 0)
            return -LX_EFAULT;
    }
    if (get_timeout(mm, a[4], &timeout) < 0)
        return -LX_EFAULT;
    if (a[5] && copy_from_guest(mm, sig, a[5], sizeof(sig)) < 0)
        return -LX_EFAULT;
    if (sig[0] && set_temp_sigmask(t, sig[0]) < 0)
        return -LX_EFAULT;

    for (int fd = 0; fd < nfds; fd++) {
        int bit = 1 << (fd % 8);
        int events = 0;
        if (set[0][fd / 8] & bit) events |= LX_POLLIN;
        if (set[1][fd / 8] & bit) events |= LX_POLLOUT;
        if (set[2][fd / 8] & bit) events |= LX_POLLPRI;
        if (events) {
            fds[n].fd = fd;
            fds[n].events = events;
            fds[n].revents = 0;
            n++;
        }
    }

    long ret = do_poll(t, fds, n, timeout);
    if (ret < 0)
        return ret;

    /* and back to bitmaps. select counts bits, not fds */
    int count = 0;
    memset(set, 0, sizeof(set));
    for (int i = 0; i < n; i++) {
        int fd = fds[i].fd;
        int bit = 1 << (fd % 8);
        int re = fds[i].revents;

        if (re & LX_POLLNVAL)
            return -LX_EBADF;
        if ((fds[i].events & LX_POLLIN) && (re & (LX_POLLIN | LX_POLLHUP | LX_POLLERR))) {
            set[0][fd / 8] |= bit;
            count++;
        }
        if ((fds[i].events & LX_POLLOUT) && (re & (LX_POLLOUT | LX_POLLERR))) {
            set[1][fd / 8] |= bit;
            count++;
        }
        if ((fds[i].events & LX_POLLPRI) && (re & LX_POLLPRI)) {
            set[2][fd / 8] |= bit;
            count++;
        }
    }
    for (int k = 0; k < 3; k++) {
        if (a[1 + k] && copy_to_guest(mm, a[1 + k], set[k], bytes) < 0)
            return -LX_EFAULT;
    }
    return count;
}
