/*
 * threads.c - clone() threads + futex
 *
 * A few threads increment a shared counter protected by a futex mutex.
 * The counter++ is not atomic, so the total is only right if the mutex
 * (and therefore FUTEX_WAIT/WAKE) works.
 */
#include "lib.h"

#define NTHREADS 4
#define NLOOPS   20000

/*
 * Mutex from Ulrich Drepper's "Futexes Are Tricky" (the 3 state version):
 *   0 = unlocked, 1 = locked, 2 = locked and somebody may be waiting
 * No syscall at all as long as there's no contention.
 */
static int mutex;
static long counter;
static long nwaits;     /* how often we really had to sleep, just for info */

static void lock(void)
{
    int c = 0;

    if (__atomic_compare_exchange_n(&mutex, &c, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return;
    if (c != 2)
        c = __atomic_exchange_n(&mutex, 2, __ATOMIC_SEQ_CST);
    while (c != 0) {
        __atomic_fetch_add(&nwaits, 1, __ATOMIC_RELAXED);
        sys(SYS_futex, &mutex, FUTEX_WAIT, 2, 0);
        c = __atomic_exchange_n(&mutex, 2, __ATOMIC_SEQ_CST);
    }
}

static void unlock(void)
{
    if (__atomic_fetch_sub(&mutex, 1, __ATOMIC_SEQ_CST) != 1) {
        /* was 2: there might be waiters */
        __atomic_store_n(&mutex, 0, __ATOMIC_SEQ_CST);
        sys(SYS_futex, &mutex, FUTEX_WAKE, 1);
    }
}

static void worker(void *arg)
{
    for (int i = 0; i < NLOOPS; i++) {
        lock();
        counter++;
        unlock();
    }
}

int main(int argc, char **argv, char **envp)
{
    int tids[NTHREADS];

    for (int i = 0; i < NTHREADS; i++)
        CHECK(thread_create(worker, 0, alloc_stack(), &tids[i]) > 0);
    for (int i = 0; i < NTHREADS; i++)
        thread_join(&tids[i]);

    printf("%d threads x %d increments = %ld (slept in futex %ld times)\n", NTHREADS, NLOOPS, counter, nwaits);
    CHECK(counter == NTHREADS * NLOOPS);
    return 0;
}
