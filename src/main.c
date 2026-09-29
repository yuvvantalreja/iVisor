/*
 * main.c - option parsing, startup, forwarding host signals to the guest
 *
 *   ivisor [-r rootfs] [-m MB] [-e VAR=val] [-t] [-d] prog [args...]
 *
 * Startup: create the VM, set up the vdso frames, create pid 1 with an empty
 * mm and start its first task. That task then does a normal exec of the
 * program (see task_main), so there's no special "load the first binary"
 * code path. After that the main thread only waits for host signals and
 * turns them into guest signals.
 */
#include "ivisor.h"
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define GUEST_PATH "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
#define MAX_ENV 64

static struct termios saved_termios;
static bool have_termios;

/* a shell in the guest puts the tty in raw mode; put it back if we die without it cleaning up */
static void restore_terminal(void)
{
    if (have_termios)
        tcsetattr(0, TCSANOW, &saved_termios);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: ivisor [-r rootfs] [-m megabytes] [-e VAR=value] [-t] [-d] program [args...]\n"
            "  -r DIR   use DIR as the guest's root directory (default: the host's /)\n"
            "  -m MB    guest RAM size (default 1024)\n"
            "  -e K=V   add an environment variable\n"
            "  -t       trace system calls to stderr\n"
            "  -d       debug messages\n");
    exit(2);
}

/*
 * Convenience: with a rootfs, "ivisor -r rootfs sh" should work without
 * typing /bin/sh. Search the guest PATH for names without a slash.
 */
static char *find_program(char *name)
{
    static char found[LX_PATH_MAX];
    char host[LX_PATH_MAX];
    char path[] = GUEST_PATH;
    struct stat st;

    if (strchr(name, '/') || rootfs[0] == '\0')
        return name;
    for (char *dir = strtok(path, ":"); dir; dir = strtok(NULL, ":")) {
        snprintf(found, sizeof(found), "%s/%s", dir, name);
        snprintf(host, sizeof(host), "%s%s", rootfs, found);
        /* lstat, because it may be a symlink that only makes sense inside the rootfs */
        if (lstat(host, &st) == 0)
            return found;
    }
    return name;
}

int main(int argc, char **argv)
{
    uint64_t ram_mb = 1024;
    char *envp[MAX_ENV] = { "PATH=" GUEST_PATH, "HOME=/root" };
    int nenv = 2;
    char term[64];
    char root[LX_PATH_MAX];
    int opt;

    snprintf(term, sizeof(term), "TERM=%s", getenv("TERM") ? getenv("TERM") : "dumb");
    envp[nenv++] = term;

    /* the + stops getopt at the first non-option so the guest program keeps its own flags */
    while ((opt = getopt(argc, argv, "+r:m:e:td")) != -1) {
        switch (opt) {
        case 'r':
            if (!realpath(optarg, root))
                die("%s: no such directory", optarg);
            if (strcmp(root, "/") != 0)
                rootfs = root;
            break;
        case 'm':
            if (atoi(optarg) < 16)
                usage();
            ram_mb = atoi(optarg);
            break;
        case 'e':
            if (nenv < MAX_ENV - 1)
                envp[nenv++] = optarg;
            break;
        case 't':
            trace = true;
            break;
        case 'd':
            debug = 1;
            break;
        default:
            usage();
        }
    }
    if (optind >= argc)
        usage();
    argv[optind] = find_program(argv[optind]);

    /* each guest thread needs 2 host fds for its wake pipe, the default limit of 256 is not much */
    struct rlimit nofile = { 10240, 10240 };
    setrlimit(RLIMIT_NOFILE, &nofile);

    /* writes to a closed pipe should give EPIPE, we raise the guest's SIGPIPE ourselves */
    signal(SIGPIPE, SIG_IGN);

    if (tcgetattr(0, &saved_termios) == 0) {
        have_termios = true;
        atexit(restore_terminal);
    }

    /*
     * Signals for the guest are blocked in all threads (the mask is
     * inherited) and picked up with sigwait() below. No signal handlers,
     * so no async-signal-safety problems with the bkl.
     */
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    sigaddset(&sigs, SIGQUIT);
    sigaddset(&sigs, SIGWINCH);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);

    platform_init(ram_mb);
    vdso_init();

    pthread_mutex_lock(&bkl);
    struct process *init = process_new(NULL);
    init->mm = mm_new();
    fs_init(init);
    if (rootfs[0] == '\0') {
        /* no rootfs: guest paths are host paths, so start in the host cwd */
        if (!getcwd(init->cwd, sizeof(init->cwd)))
            strcpy(init->cwd, "/");
    }
    struct task *t = task_new(init);
    t->boot_argv = &argv[optind];
    t->boot_envp = envp;
    if (task_start(t) < 0)
        die("can't create the first vcpu (is the binary signed with the hypervisor entitlement?)");
    pthread_mutex_unlock(&bkl);

    for (;;) {
        int sig;

        sigwait(&sigs, &sig);
        DBG("host signal %d\n", sig);

        /*
         * SIGINT, SIGQUIT, SIGTERM, SIGHUP and SIGWINCH happen to have the
         * same numbers on linux, so sig can be passed on directly.
         * ^C etc. go to the foreground process group if a shell set one
         * (TIOCSPGRP), TERM/HUP go to everybody.
         */
        pthread_mutex_lock(&bkl);
        for (struct process *p = procs; p; p = p->next) {
            bool everyone = (sig == SIGTERM || sig == SIGHUP || fg_pgid == 0);
            if (everyone || p->pgid == fg_pgid)
                signal_send(p, NULL, sig);
        }
        pthread_mutex_unlock(&bkl);
    }
}
