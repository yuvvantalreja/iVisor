/* fork.c - fork, pipe, wait4, execve */
#include "lib.h"

static int value = 1;

int main(int argc, char **argv, char **envp)
{
    int fds[2];
    int status = 0;
    char buf[8];
    long pid;

    /* part 2 below execs this same binary again with "child" as argument */
    if (argc > 1 && strcmp(argv[1], "child") == 0) {
        printf("  exec'd child: pid %d, parent %d, got argument \"%s\"\n",
               (int)sys(SYS_getpid), (int)sys(SYS_getppid), argv[2]);
        return 7;
    }

    /*
     * 1. fork. The child gets a copy of the memory (its write to 'value'
     * must not be visible here), but shares the pipe.
     */
    CHECK(sys(SYS_pipe2, fds, 0) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        value = 2;
        sys(SYS_close, fds[0]);
        sys(SYS_write, fds[1], "ping", 4);
        exit(3);
    }
    sys(SYS_close, fds[1]);
    CHECK(sys(SYS_read, fds[0], buf, sizeof(buf)) == 4);
    CHECK(buf[0] == 'p');
    /* child is gone and we closed our write end -> EOF */
    CHECK(sys(SYS_read, fds[0], buf, sizeof(buf)) == 0);
    CHECK(sys(SYS_wait4, pid, &status, 0, 0) == pid);
    CHECK((status & 0x7f) == 0);    /* WIFEXITED */
    CHECK((status >> 8) == 3);      /* WEXITSTATUS */
    CHECK(value == 1);
    printf("fork: child %d wrote through the pipe and exited 3; our memory is untouched\n", (int)pid);

    /* 2. fork + exec */
    pid = fork();
    if (pid == 0) {
        char *args[] = { argv[0], "child", "hello", NULL };
        sys(SYS_execve, argv[0], args, envp);
        exit(99);   /* exec failed */
    }
    CHECK(sys(SYS_wait4, pid, &status, 0, 0) == pid);
    CHECK((status >> 8) == 7);
    printf("execve: child %d exited 7\n", (int)pid);

    /* 3. a bunch of children at once, wait4(-1) collects them in any order */
    int sum = 0;
    for (int i = 1; i <= 8; i++) {
        if (fork() == 0)
            exit(i);
    }
    for (int i = 0; i < 8; i++) {
        CHECK(sys(SYS_wait4, -1, &status, 0, 0) > 0);
        sum += status >> 8;
    }
    CHECK(sum == 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8);
    CHECK(sys(SYS_wait4, -1, &status, 0, 0) == -ECHILD);
    printf("wait4: reaped 8 children\n");
    return 0;
}
