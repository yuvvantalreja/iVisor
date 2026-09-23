/*
 * task.c - threads and processes
 *
 * 1 guest thread = 1 host pthread = 1 vcpu. Each pthread sits in task_main():
 * run the vcpu, handle whatever made it stop, run it again. Guest threads
 * really do run in parallel, the bkl only covers the time spent in here.
 *
 * A process is a set of tasks sharing an mm and an fd table.
 *   clone(CLONE_THREAD)  -> new task in the same process
 *   fork                 -> new process, mm is copied
 *   vfork / posix_spawn  -> new process that borrows the parent's mm until exec
 * In all cases the child is a new pthread + vcpu and starts with a copy of
 * the parent's registers.
 */
#include "ivisor.h"
#include <fcntl.h>
#include <unistd.h>

pthread_mutex_t bkl = PTHREAD_MUTEX_INITIALIZER;
_Thread_local struct task *current;
struct process *procs;
struct task *tasks;
bool trace;
int debug;

static int next_id = 1;     /* pids and tids share one counter, like linux */
static pthread_cond_t started_cv = PTHREAD_COND_INITIALIZER;

/* ---------- sleeping ---------- */

/*
 * The one place where a task sleeps. Every blocking syscall ends up here.
 *
 * We poll() on whatever host fds the caller is interested in plus the
 * task's wake pipe, with the bkl dropped. To wake a task up (futex wake,
 * child exited, signal, ...) you write a byte into its pipe. Since the byte
 * stays in the pipe, a wakeup that arrives before we get to poll() isn't
 * lost. The flip side is spurious wakeups: callers must loop and recheck
 * their condition.
 *
 * Returns the number of ready fds in fds[] (0 = woken up or timeout).
 */
int task_block(struct task *t, struct pollfd *fds, int nfds, int64_t timeout_ns)
{
    struct pollfd pf[nfds + 1];
    int ms = -1;

    memcpy(pf, fds, nfds * sizeof(struct pollfd));
    pf[nfds].fd = t->wake_r;
    pf[nfds].events = POLLIN;
    pf[nfds].revents = 0;
    /* poll only does ms, round up so we don't spin on sub-ms timeouts */
    if (timeout_ns >= 0)
        ms = MIN((timeout_ns + 999999) / 1000000, 1 << 30);

    pthread_mutex_unlock(&bkl);
    int n = poll(pf, nfds + 1, ms);
    pthread_mutex_lock(&bkl);

    if (n > 0 && pf[nfds].revents) {
        char buf[64];
        read(t->wake_r, buf, sizeof(buf));  /* drain */
        n--;
    }
    memcpy(fds, pf, nfds * sizeof(struct pollfd));
    return n > 0 ? n : 0;
}

void task_wake(struct task *t)
{
    /* nonblocking. if the pipe is full there are plenty of wakeups pending already */
    write(t->wake_w, "", 1);
}

/* ---------- process / task bookkeeping ---------- */

struct process *process_new(struct process *parent)
{
    struct process *p = calloc(1, sizeof(*p));

    p->parent = parent;
    strcpy(p->cwd, "/");
    p->next = procs;
    procs = p;
    return p;
}

static void process_free(struct process *p)
{
    struct process **pp;

    for (pp = &procs; *pp; pp = &(*pp)->next) {
        if (*pp == p) {
            *pp = p->next;
            break;
        }
    }
    free(p);
}

/* drop the fds and the mm (the struct itself stays around as a zombie) */
static void process_release(struct process *p)
{
    for (int fd = 0; fd < NFD; fd++) {
        if (p->fd[fd])
            file_put(p->fd[fd]);
        p->fd[fd] = NULL;
    }
    mm_put(p->mm);
    p->mm = NULL;
}

struct process *process_find(int pid)
{
    for (struct process *p = procs; p; p = p->next)
        if (p->pid == pid)
            return p;
    return NULL;
}

struct task *task_new(struct process *p)
{
    int wake[2];

    if (pipe(wake) < 0)
        return NULL;
    fcntl(wake[0], F_SETFL, O_NONBLOCK);
    fcntl(wake[1], F_SETFL, O_NONBLOCK);

    struct task *t = calloc(1, sizeof(*t));
    t->tid = next_id++;
    t->p = p;
    t->wake_r = wake[0];
    t->wake_w = wake[1];
    if (p->pid == 0) {
        /* first thread: its tid is the pid */
        p->pid = t->tid;
        p->pgid = t->tid;
        p->sid = t->tid;
    }
    p->nthreads++;
    t->next = tasks;
    tasks = t;
    return t;
}

static void task_free(struct task *t)
{
    struct task **pp;

    for (pp = &tasks; *pp; pp = &(*pp)->next) {
        if (*pp == t) {
            *pp = t->next;
            break;
        }
    }
    close(t->wake_r);
    close(t->wake_w);
    t->p->nthreads--;
    free(t);
}

/* ---------- the run loop ---------- */

/* exception classes (ESR_ELx.EC) that can come from EL0 */
#define EC_WFX          0x01
#define EC_SVC64        0x15
#define EC_IABT_LOWER   0x20
#define EC_PC_ALIGN     0x22
#define EC_DABT_LOWER   0x24
#define EC_SP_ALIGN     0x26
#define EC_FP_EXC64     0x2c
#define EC_BRK64        0x3c

/* The thread took a sync exception to EL1, ESR_EL1 says what it was. */
static void handle_trap(struct task *t)
{
    uint64_t esr = sys_get(t, HV_SYS_REG_ESR_EL1);
    uint64_t pc = sys_get(t, USER_PC);
    int ec = esr >> 26;

    switch (ec) {
    case EC_SVC64:
        syscall_dispatch(t);
        break;

    case EC_IABT_LOWER:
    case EC_DABT_LOWER: {
        uint64_t far = sys_get(t, HV_SYS_REG_FAR_EL1);
        int access;

        if (ec == EC_IABT_LOWER)
            access = LX_PROT_EXEC;
        else if ((esr & (1 << 6)) && !(esr & (1 << 8)))
            access = LX_PROT_WRITE;     /* WnR set, and not a cache maintenance op (CM) */
        else
            access = LX_PROT_READ;

        int ret = mm_fault(t->p->mm, far, access);
        if (ret < 0) {
            DBG("pid %d: bad fault at %llx (pc %llx, esr %llx)\n", t->p->pid, far, pc, esr);
            signal_fault(t, LX_SIGSEGV, -ret, far);
        }
        /* else: fixed, we return to the same pc and the insn runs again */
        break;
    }

    case EC_PC_ALIGN:
    case EC_SP_ALIGN:
        signal_fault(t, LX_SIGBUS, 1 /* BUS_ADRALN */, pc);
        break;
    case EC_BRK64:
        signal_fault(t, LX_SIGTRAP, 1 /* TRAP_BRKPT */, pc);
        break;
    case EC_FP_EXC64:
        signal_fault(t, LX_SIGFPE, 0, pc);
        break;
    case EC_WFX:
        /* wfi/wfe from EL0: we have nothing to wait for, skip the insn */
        sys_set(t, USER_PC, pc + 4);
        break;
    default:
        /* undefined insn, mrs of some EL1 register, ... */
        DBG("pid %d: unhandled exception class %x at pc %llx\n", t->p->pid, ec, pc);
        signal_fault(t, LX_SIGILL, 1 /* ILL_ILLOPC */, pc);
        break;
    }
}

static const char *boot_error(int err)
{
    switch (err) {
    case -LX_ENOENT:  return "no such file (or its ELF interpreter is missing)";
    case -LX_ENOEXEC: return "not a Linux arm64 executable";
    case -LX_EACCES:  return "not executable";
    default:          return "exec failed";
    }
}

static void *task_main(void *arg)
{
    struct task *t = arg;
    current = t;

    pthread_mutex_lock(&bkl);
    bool ok = (vcpu_create(t) == 0);
    *t->started = ok ? 1 : -1;
    pthread_cond_broadcast(&started_cv);
    if (!ok) {
        /* task_start() returns an error and its caller frees the task */
        pthread_mutex_unlock(&bkl);
        return NULL;
    }

    if (t->boot_argv) {
        /* init: there is nothing to return to yet, exec the program */
        int ret = do_exec(t, t->boot_argv[0], t->boot_argv, t->boot_envp);
        if (ret < 0)
            die("cannot run %s: %s", t->boot_argv[0], boot_error(ret));
    } else {
        ctx_load(t, &t->ctx);
    }

    for (;;) {
        signal_deliver(t);
        if (t->p->exiting || t->killed)
            task_exit(t);

        pthread_mutex_unlock(&bkl);
        int ev = vcpu_run(t);       /* guest code runs in here */
        pthread_mutex_lock(&bkl);

        if (ev == EV_TRAP)
            handle_trap(t);
        /* EV_KICK: nothing to do, the checks at the top of the loop handle it */
    }
}

/*
 * Create the pthread for a new task and wait until its vcpu exists (the
 * vcpu has to be created on the thread that runs it, and it can fail).
 *
 * After this returns 0 the task may already have run and exited, so don't
 * touch t anymore! The 'started' flag used to be a field of struct task and
 * the parent would sometimes read it after the child had freed itself ->
 * parent stuck in cond_wait forever (the fork test hung every few runs). Now it
 * lives on our stack.
 */
int task_start(struct task *t)
{
    pthread_t thread;
    pthread_attr_t attr;
    int started = 0;

    t->started = &started;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&thread, &attr, task_main, t) != 0)
        return -LX_EAGAIN;
    while (started == 0)
        pthread_cond_wait(&started_cv, &bkl);
    return started > 0 ? 0 : -LX_EAGAIN;
}

/* arm64 arg order: flags, stack, parent_tid, tls, child_tid */
SYSCALL(clone)
{
    uint64_t flags = a[0], stack = a[1], ptid = a[2], tls = a[3], ctid = a[4];
    struct process *p = t->p;
    struct process *cp = p;     /* process the new task goes into */

    if (!(flags & LX_CLONE_THREAD)) {
        struct mm *mm = p->mm;

        if (flags & LX_CLONE_VM) {
            /* vfork/posix_spawn: child runs on our mm until it execs */
            mm->refs++;
        } else {
            mm = mm_fork(p->mm);
            if (!mm)
                return -LX_EAGAIN;
            tlb_flush();    /* new mm may have gotten a recycled asid */
        }

        cp = process_new(p);
        cp->mm = mm;
        for (int fd = 0; fd < NFD; fd++) {
            cp->fd[fd] = p->fd[fd];
            if (cp->fd[fd])
                cp->fd[fd]->refs++;     /* same struct file, so offsets are shared like they should be */
            cp->cloexec[fd] = p->cloexec[fd];
        }
        memcpy(cp->sigact, p->sigact, sizeof(p->sigact));
        strcpy(cp->cwd, p->cwd);
        strcpy(cp->exe, p->exe);
    }

    struct task *c = task_new(cp);
    if (!c)
        goto fail;
    if (cp != p) {
        cp->pgid = p->pgid;
        cp->sid = p->sid;
        c->altstack = t->altstack;
    }

    /* child continues from the same place as us, except clone returns 0 there */
    ctx_save(t, &c->ctx);
    c->ctx.x[0] = 0;
    if (stack)
        c->ctx.sp = stack;
    if (flags & LX_CLONE_SETTLS)
        c->ctx.tpidr = tls;
    c->sigmask = t->sigmask;
    if (flags & LX_CLONE_CHILD_CLEARTID)
        c->clear_child_tid = ctid;

    int tid = c->tid;   /* save it, c can be gone after task_start */
    if (flags & LX_CLONE_PARENT_SETTID)
        copy_to_guest(p->mm, ptid, &tid, 4);
    if (flags & LX_CLONE_CHILD_SETTID)
        copy_to_guest(cp->mm, ctid, &tid, 4);
    if (flags & LX_CLONE_VFORK) {
        cp->vfork_parent = t;
        t->vfork_wait = true;
    }
    DBG("clone: pid %d tid %d -> tid %d (flags %llx)\n", p->pid, t->tid, tid, flags);

    if (task_start(c) == 0) {
        /*
         * vfork: the child is using our memory (even our stack), so we
         * have to stay out of the way until it calls exec or exits.
         */
        while (t->vfork_wait && !p->exiting)
            task_block(t, NULL, 0, -1);
        if (t->vfork_wait) {
            /* we are being killed. make sure the child doesn't wake a dead task later */
            for (struct process *q = procs; q; q = q->next)
                if (q->vfork_parent == t)
                    q->vfork_parent = NULL;
            t->vfork_wait = false;
        }
        return tid;
    }

    /* couldn't start (no more vcpus probably), undo everything */
    t->vfork_wait = false;
    task_free(c);
fail:
    if (cp != p) {
        process_release(cp);
        process_free(cp);
    }
    return -LX_EAGAIN;
}
