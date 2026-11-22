/*
 * signal.c - async signals
 *
 *  1. signal a thread that is spinning in user code and never does a syscall
 *  2. signal a thread that is blocked in read(): EINTR, or restart with SA_RESTART
 *  3. kill a process that has no handler
 */
#include "lib.h"

static volatile int got_signal;
static volatile long spins;

static void handler(int sig)
{
    got_signal = sig;
}

static void spinner(void *arg)
{
    /* no syscalls, no page faults: the kernel has to force this vcpu out to deliver anything */
    while (!got_signal)
        spins++;
}

int main(int argc, char **argv, char **envp)
{
    struct sigaction sa = { .handler = handler };
    int tid, fds[2], status;
    char c;
    long pid;
    long me = sys(SYS_getpid);

    CHECK(sys(SYS_rt_sigaction, SIGUSR1, &sa, 0, 8) == 0);

    /* 1 */
    CHECK(thread_create(spinner, 0, alloc_stack(), &tid) > 0);
    sleep_ms(20);
    CHECK(got_signal == 0);
    CHECK(sys(SYS_tgkill, me, tid, SIGUSR1) == 0);
    thread_join(&tid);      /* would hang forever if the signal never arrived */
    CHECK(got_signal == SIGUSR1);
    printf("async signal: interrupted a spinning thread after %ld iterations\n", spins);

    /* 2a: handler without SA_RESTART -> read fails with EINTR */
    CHECK(sys(SYS_pipe2, fds, 0) == 0);
    got_signal = 0;
    pid = fork();
    if (pid == 0) {
        sleep_ms(20);
        sys(SYS_kill, me, SIGUSR1);
        exit(0);
    }
    CHECK(sys(SYS_read, fds[0], &c, 1) == -EINTR);
    CHECK(got_signal == SIGUSR1);
    CHECK(sys(SYS_wait4, pid, &status, 0, 0) == pid);
    printf("blocked read: EINTR\n");

    /* 2b: with SA_RESTART the read continues after the handler and gets the byte */
    sa.flags = SA_RESTART;
    CHECK(sys(SYS_rt_sigaction, SIGUSR1, &sa, 0, 8) == 0);
    got_signal = 0;
    pid = fork();
    if (pid == 0) {
        sleep_ms(20);
        sys(SYS_kill, me, SIGUSR1);
        sleep_ms(20);
        sys(SYS_write, fds[1], "!", 1);
        exit(0);
    }
    CHECK(sys(SYS_read, fds[0], &c, 1) == 1);
    CHECK(c == '!' && got_signal == SIGUSR1);
    CHECK(sys(SYS_wait4, pid, &status, 0, 0) == pid);
    printf("blocked read: restarted after the handler (SA_RESTART)\n");

    /* 3: default action of SIGTERM, on a child that's in an endless loop */
    pid = fork();
    if (pid == 0) {
        for (;;)
            spins++;
    }
    sleep_ms(20);
    CHECK(sys(SYS_kill, pid, SIGTERM) == 0);
    CHECK(sys(SYS_wait4, pid, &status, 0, 0) == pid);
    CHECK((status & 0x7f) == SIGTERM);      /* WTERMSIG */
    printf("kill: child terminated by signal %d\n", status & 0x7f);
    return 0;
}
