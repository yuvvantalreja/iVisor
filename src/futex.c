/*
 * futex.c - futexes (what every mutex/condvar/pthread_join in libc is built on)
 *
 * The lock itself is a 32 bit word in user memory that is taken with atomic
 * instructions. The kernel is only involved when somebody has to wait:
 *
 *   FUTEX_WAIT(addr, val): sleep, but only if *addr == val
 *   FUTEX_WAKE(addr, n):   wake up to n threads waiting on addr
 *
 * The compare in WAIT is what makes it race free: check + going to sleep
 * are atomic wrt. wakers because both sides hold the bkl. If the wake comes
 * in between the userspace check and the syscall, the value has changed and
 * WAIT returns EAGAIN.
 *
 * The key for the wait queue is the host address of the word, i.e. the
 * physical page. That way it also works between processes that share the
 * memory, and two processes using the same va for different pages don't
 * collide. (Linux has to distinguish private/shared futexes because pages
 * can move around, ours can't.)
 *
 * Missing: PI futexes, WAKE_OP, robust lists (set_robust_list is a no-op).
 */
#include "ivisor.h"

/* all waiters in one list, in arrival order. fine for a handful of threads */
static struct task *waiters;

static void enqueue(struct task *t, uint32_t *key)
{
    struct task **pp = &waiters;

    while (*pp)
        pp = &(*pp)->futex_next;
    t->futex_key = key;
    t->futex_next = NULL;
    *pp = t;
}

static void dequeue(struct task *t)
{
    struct task **pp;

    for (pp = &waiters; *pp; pp = &(*pp)->futex_next) {
        if (*pp == t) {
            *pp = t->futex_next;
            break;
        }
    }
    t->futex_key = NULL;
}

int futex_wake(uint32_t *key, int n)
{
    int woken = 0;
    struct task *t = waiters;

    while (t && woken < n) {
        struct task *next = t->futex_next;
        if (t->futex_key == key) {
            dequeue(t);     /* futex_key == NULL is how the waiter knows it was woken */
            task_wake(t);
            woken++;
        }
        t = next;
    }
    return woken;
}

/* deadline is absolute in mono_ns() time, or -1 */
static long futex_wait(struct task *t, uint32_t *key, uint32_t val, int64_t deadline)
{
    if (__atomic_load_n(key, __ATOMIC_SEQ_CST) != val)
        return -LX_EAGAIN;

    enqueue(t, key);
    while (t->futex_key != NULL) {
        int64_t left = -1;
        if (deadline >= 0) {
            left = deadline - (int64_t)mono_ns();
            if (left <= 0) {
                dequeue(t);
                return -LX_ETIMEDOUT;
            }
        }
        if (signal_pending(t)) {
            dequeue(t);
            /* without a timeout the wait can simply be restarted */
            return deadline < 0 ? -LX_ERESTARTSYS : -LX_EINTR;
        }
        task_block(t, NULL, 0, left);
    }
    return 0;
}

/* uaddr, op, val, timeout (or val2), uaddr2, val3 */
SYSCALL(futex)
{
    struct mm *mm = t->p->mm;
    uint64_t uaddr = a[0];
    int op = a[1] & ~(LX_FUTEX_PRIVATE_FLAG | LX_FUTEX_CLOCK_REALTIME);
    uint32_t val = a[2];

    if (uaddr & 3)
        return -LX_EINVAL;
    uint32_t *key = guest_ptr(mm, uaddr, false);
    if (!key)
        return -LX_EFAULT;

    switch (op) {
    case LX_FUTEX_WAIT:
    case LX_FUTEX_WAIT_BITSET: {
        int64_t deadline = -1;
        if (a[3]) {
            struct lx_timespec ts;
            if (copy_from_guest(mm, &ts, a[3], sizeof(ts)) < 0)
                return -LX_EFAULT;
            deadline = ts.sec * 1000000000ll + ts.nsec;
            /*
             * FUTEX_WAIT has a relative timeout, WAIT_BITSET an absolute
             * one (which glibc uses for all timed waits), either on
             * CLOCK_MONOTONIC or CLOCK_REALTIME.
             */
            if (op == LX_FUTEX_WAIT)
                deadline += mono_ns();
            else if (a[1] & LX_FUTEX_CLOCK_REALTIME)
                deadline += (int64_t)mono_ns() - (int64_t)real_ns();
        }
        return futex_wait(t, key, val, deadline);
    }

    case LX_FUTEX_WAKE:
    case LX_FUTEX_WAKE_BITSET:      /* bitset itself is ignored */
        return futex_wake(key, val);

    case LX_FUTEX_CMP_REQUEUE:
        if (*key != (uint32_t)a[5])
            return -LX_EAGAIN;
        /* fallthrough */
    case LX_FUTEX_REQUEUE: {
        /* wake val waiters, move up to val2 of the remaining ones over to uaddr2 */
        if (a[4] & 3)
            return -LX_EINVAL;
        uint32_t *key2 = guest_ptr(mm, a[4], false);
        if (!key2)
            return -LX_EFAULT;
        int n = futex_wake(key, val);
        int moved = 0;
        for (struct task *w = waiters; w && moved < (int)a[3]; w = w->futex_next) {
            if (w->futex_key == key) {
                w->futex_key = key2;
                moved++;
            }
        }
        return n + moved;
    }
    }

    DBG("futex: unsupported op %d\n", op);
    return -LX_ENOSYS;
}
