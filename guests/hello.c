/* hello.c - simplest test: do syscalls work, is argv on the stack where it should be */
#include "lib.h"

struct utsname {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domain[65];
};

int main(int argc, char **argv, char **envp)
{
    struct utsname u;

    CHECK(sys(SYS_uname, &u) == 0);
    printf("hello from %s/%s, pid %d\n", u.sysname, u.machine, (int)sys(SYS_getpid));
    for (int i = 0; i < argc; i++)
        printf("  argv[%d] = %s\n", i, argv[i]);

    CHECK(strcmp(u.sysname, "Linux") == 0);
    CHECK(envp[0] != NULL);
    CHECK(sys(9999) == -ENOSYS);    /* bogus syscall number must not crash anything */

    return argc - 1;    /* so the test script can check the exit code */
}
