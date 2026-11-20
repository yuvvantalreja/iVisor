/*
 * epoll.c - epoll with an eventfd and a pipe
 *
 * Main thread waits in epoll_wait, a second thread makes things happen:
 * writes the eventfd, then the pipe, then closes the pipe.
 */
#include "lib.h"

#define EPOLLIN         0x001
#define EPOLLHUP        0x010
#define EPOLL_CTL_ADD   1

/* arm64 layout (not packed like on x86) */
struct epoll_event {
    unsigned int events;
    unsigned int pad;
    unsigned long data;
};

#define TAG_EVENTFD 111
#define TAG_PIPE    222

static int efd;
static int pipefd[2];

static long now_ms(void)
{
    struct timespec ts;
    sys(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void producer(void *arg)
{
    unsigned long val = 5;

    sleep_ms(30);
    sys(SYS_write, efd, &val, 8);
    sleep_ms(30);
    sys(SYS_write, pipefd[1], "x", 1);
    sleep_ms(30);
    sys(SYS_close, pipefd[1]);
}

int main(int argc, char **argv, char **envp)
{
    struct epoll_event ev, out[4];
    unsigned long count = 0;
    int tid;
    char c;

    int ep = sys(SYS_epoll_create1, 0);
    efd = sys(SYS_eventfd2, 0, 0);
    CHECK(ep >= 0 && efd >= 0);
    CHECK(sys(SYS_pipe2, pipefd, 0) == 0);

    ev.events = EPOLLIN;
    ev.data = TAG_EVENTFD;
    CHECK(sys(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, efd, &ev) == 0);
    ev.events = EPOLLIN;
    ev.data = TAG_PIPE;
    CHECK(sys(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, pipefd[0], &ev) == 0);

    /* nothing ready: timeout 0 returns immediately, timeout 40ms takes (at least) 40ms */
    CHECK(sys(SYS_epoll_pwait, ep, out, 4, 0, 0) == 0);
    long t0 = now_ms();
    CHECK(sys(SYS_epoll_pwait, ep, out, 4, 40, 0) == 0);
    CHECK(now_ms() - t0 >= 40);

    CHECK(thread_create(producer, 0, alloc_stack(), &tid) > 0);

    /* eventfd */
    CHECK(sys(SYS_epoll_pwait, ep, out, 4, -1, 0) == 1);
    CHECK(out[0].data == TAG_EVENTFD && (out[0].events & EPOLLIN));
    /* level triggered: as long as we don't read it, it stays ready */
    CHECK(sys(SYS_epoll_pwait, ep, out, 4, 0, 0) == 1);
    CHECK(sys(SYS_read, efd, &count, 8) == 8);
    CHECK(count == 5);
    printf("epoll: eventfd fired, value %lu\n", count);

    /* pipe gets data */
    CHECK(sys(SYS_epoll_pwait, ep, out, 4, -1, 0) == 1);
    CHECK(out[0].data == TAG_PIPE);
    CHECK(sys(SYS_read, pipefd[0], &c, 1) == 1 && c == 'x');
    printf("epoll: pipe became readable\n");

    /* write end closed -> HUP, and read returns 0 */
    CHECK(sys(SYS_epoll_pwait, ep, out, 4, -1, 0) == 1);
    CHECK(out[0].data == TAG_PIPE && (out[0].events & EPOLLHUP));
    CHECK(sys(SYS_read, pipefd[0], &c, 1) == 0);
    printf("epoll: pipe writer hung up\n");

    thread_join(&tid);
    return 0;
}
