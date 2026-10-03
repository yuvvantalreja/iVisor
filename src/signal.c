/*
 * signal.c - signals
 *
 * Sending a signal only sets a bit in a pending mask. All the real work
 * happens in signal_deliver(), which every thread calls right before it
 * goes back to user mode. So for async signals the only problem is getting
 * the target thread to that point soon:
 *   - running guest code -> vcpu_kick() forces a VM exit
 *   - sleeping in a syscall -> byte in the wake pipe, syscall returns
 *     EINTR/ERESTARTSYS
 *
 * To run a handler we save all registers in a frame on the user stack and
 * set pc to the handler. x30 points at a trampoline that does rt_sigreturn,
 * which restores the registers from the frame. Frame layout is ABI, see
 * arch/arm64/kernel/signal.c and uapi/asm/sigcontext.h in Linux.
 *
 * Not implemented: queued/realtime signals (only one pending per signal
 * number), proper siginfo for kill(), stop/continue, sigtimedwait, timers.
 */
#include "ivisor.h"
#include "vdso_blob.h"

#define SIGBIT(sig)     (1ul << ((sig) - 1))
#define UNBLOCKABLE     (SIGBIT(LX_SIGKILL) | SIGBIT(LX_SIGSTOP))

/* default action "ignore". job control stop signals are in here too since we don't do stopping */
static bool default_ignored(int sig)
{
    switch (sig) {
    case LX_SIGCHLD:
    case LX_SIGURG:
    case LX_SIGWINCH:
    case LX_SIGCONT:
    case LX_SIGSTOP:
    case LX_SIGTSTP:
    case LX_SIGTTIN:
    case LX_SIGTTOU:
        return true;
    }
    return false;
}

/* should a sleeping syscall give up? */
bool signal_pending(struct task *t)
{
    if (t->p->exiting || t->killed)
        return true;
    return ((t->pending | t->p->pending) & ~t->sigmask) != 0;
}

/* t == NULL: signal for the whole process, whichever thread gets to it first takes it */
void signal_send(struct process *p, struct task *t, int sig)
{
    uint64_t handler = p->sigact[sig].handler;

    /*
     * Drop signals that would be ignored anyway right here. Otherwise e.g.
     * every SIGCHLD would kick the parent out of whatever it is blocked in.
     * (Not quite right if the signal is blocked and the handler changes
     * before it gets unblocked, linux keeps it pending in that case.)
     */
    if (p->zombie || handler == LX_SIG_IGN)
        return;
    if (handler == LX_SIG_DFL && default_ignored(sig))
        return;

    if (t)
        t->pending |= SIGBIT(sig);
    else
        p->pending |= SIGBIT(sig);

    for (struct task *o = tasks; o; o = o->next) {
        if (o->p != p || (t && o != t))
            continue;
        if (o->sigmask & SIGBIT(sig))
            continue;       /* blocked, it will see it when it unblocks */
        task_wake(o);
        vcpu_kick(o);
    }
}

/* push the signal frame and make the thread continue in the handler */
static void setup_frame(struct task *t, int sig, const struct lx_siginfo *info)
{
    static struct lx_rt_sigframe frame;     /* 4.5k, too big for the stack imo. bkl protects it */
    struct process *p = t->p;
    struct lx_sigaction sa = p->sigact[sig];
    struct cpu_ctx c;

    ctx_save(t, &c);

    /*
     * Which mask to go back to after the handler. Normally the current
     * one, but sigsuspend/ppoll/epoll_pwait run with a temporary mask and
     * the handler has to return to the original.
     */
    uint64_t oldmask = t->sigmask;
    if (t->have_saved_sigmask) {
        oldmask = t->saved_sigmask;
        t->have_saved_sigmask = false;
    }

    uint64_t sp = c.sp;
    bool on_altstack = t->altstack.size && sp - t->altstack.sp <= t->altstack.size;
    if ((sa.flags & LX_SA_ONSTACK) && t->altstack.size && !on_altstack)
        sp = t->altstack.sp + t->altstack.size;
    sp = (sp - sizeof(frame)) & ~15ul;

    memset(&frame, 0, sizeof(frame));
    frame.info = *info;
    frame.uc.stack = t->altstack;
    if (on_altstack)
        frame.uc.stack.flags = 1;   /* SS_ONSTACK */
    else if (t->altstack.size == 0)
        frame.uc.stack.flags = LX_SS_DISABLE;
    else
        frame.uc.stack.flags = 0;
    frame.uc.sigmask = oldmask;

    struct lx_sigcontext *mc = &frame.uc.mcontext;
    memcpy(mc->regs, c.x, sizeof(c.x));
    mc->sp = c.sp;
    mc->pc = c.pc;
    mc->pstate = c.pstate;
    mc->fault_address = info->addr;

    /* fp/simd regs go into the __reserved area as a record, followed by a zero terminator record */
    struct lx_fpsimd_context *fp = (void *)mc->reserved;
    fp->magic = LX_FPSIMD_MAGIC;
    fp->size = sizeof(*fp);
    fp->fpsr = c.fpsr;
    fp->fpcr = c.fpcr;
    memcpy(fp->vregs, c.v, sizeof(c.v));

    if (copy_to_guest(p->mm, sp, &frame, sizeof(frame)) < 0) {
        /* stack is bad, can't run the handler */
        process_kill(p, LX_SIGSEGV);
        return;
    }

    /* handler(sig, siginfo *, ucontext *) */
    reg_set(t, REG_X(0), sig);
    reg_set(t, REG_X(1), sp + offsetof(struct lx_rt_sigframe, info));
    reg_set(t, REG_X(2), sp + offsetof(struct lx_rt_sigframe, uc));
    /*
     * Return address for the handler. glibc does NOT set SA_RESTORER on
     * arm64 and expects the kernel to use __kernel_rt_sigreturn in the vdso.
     */
    if (sa.flags & LX_SA_RESTORER)
        reg_set(t, REG_X(30), sa.restorer);
    else
        reg_set(t, REG_X(30), p->mm->vdso + VDSO_RT_SIGRETURN);
    sys_set(t, USER_SP, sp);
    sys_set(t, USER_PC, sa.handler);

    uint64_t mask = oldmask | sa.mask;
    if (!(sa.flags & LX_SA_NODEFER))
        mask |= SIGBIT(sig);
    t->sigmask = mask & ~UNBLOCKABLE;
    if (sa.flags & LX_SA_RESETHAND)
        p->sigact[sig].handler = LX_SIG_DFL;
}

/*
 * Synchronous signal caused by the thread itself (segfault, illegal insn,
 * ...). Delivered right away to this thread, no pending bit.
 */
void signal_fault(struct task *t, int sig, int code, uint64_t addr)
{
    uint64_t handler = t->p->sigact[sig].handler;

    if (handler == LX_SIG_DFL || handler == LX_SIG_IGN || (t->sigmask & SIGBIT(sig))) {
        /* can't be handled -> dies. print something, otherwise this is impossible to debug */
        fprintf(stderr, "ivisor: pid %d killed by signal %d (pc %#llx, address %#llx)\n",
                t->p->pid, sig, sys_get(t, USER_PC), addr);
        if (debug)
            dump_regs(t);
        process_kill(t->p, sig);
        return;
    }

    struct lx_siginfo info = { .signo = sig, .code = code, .addr = addr };
    setup_frame(t, sig, &info);
}

/* called before every return to user mode */
void signal_deliver(struct task *t)
{
    struct process *p = t->p;

    while (!p->exiting && !t->killed) {
        uint64_t ready = (t->pending | p->pending) & ~t->sigmask;
        int sig = 0;
        if (ready)
            sig = __builtin_ctzl(ready) + 1;    /* lowest numbered first */
        struct lx_sigaction *sa = &p->sigact[sig];
        bool has_handler = sig && sa->handler != LX_SIG_DFL && sa->handler != LX_SIG_IGN;

        /*
         * Syscall restart. The syscall we are returning from got
         * interrupted (-ERESTARTSYS). Rerun it by moving pc back onto the
         * svc and restoring x0, unless we are about to run a handler that
         * was installed without SA_RESTART: then it fails with EINTR.
         * Note that we also restart if there is no signal at all, that
         * happens when another thread took it.
         */
        if (t->restart) {
            t->restart = false;
            if (has_handler && !(sa->flags & LX_SA_RESTART)) {
                reg_set(t, REG_X(0), -LX_EINTR);
            } else {
                reg_set(t, REG_X(0), t->restart_x0);
                sys_set(t, USER_PC, sys_get(t, USER_PC) - 4);
            }
        }

        if (sig == 0)
            break;
        t->pending &= ~SIGBIT(sig);
        p->pending &= ~SIGBIT(sig);

        if (has_handler) {
            struct lx_siginfo info = { .signo = sig };
            setup_frame(t, sig, &info);
        } else if (sa->handler == LX_SIG_DFL && !default_ignored(sig)) {
            DBG("pid %d: fatal signal %d\n", p->pid, sig);
            process_kill(p, sig);
        }
        /* loop: there can be more than one, the frames just stack up */
    }

    /* temporary mask from sigsuspend & co and no handler ran: put the old one back */
    if (t->have_saved_sigmask) {
        t->sigmask = t->saved_sigmask;
        t->have_saved_sigmask = false;
    }
}

/* exec: handlers point into the old binary so they go back to default. SIG_IGN stays */
void signal_exec_reset(struct task *t)
{
    for (int sig = 1; sig <= LX_NSIG; sig++) {
        if (t->p->sigact[sig].handler != LX_SIG_IGN)
            memset(&t->p->sigact[sig], 0, sizeof(struct lx_sigaction));
    }
    memset(&t->altstack, 0, sizeof(t->altstack));
}

/* used by sigsuspend, ppoll, pselect, epoll_pwait: mask that is only valid for this one syscall */
int set_temp_sigmask(struct task *t, uint64_t umask)
{
    uint64_t mask;

    if (copy_from_guest(t->p->mm, &mask, umask, sizeof(mask)) < 0)
        return -LX_EFAULT;
    t->saved_sigmask = t->sigmask;
    t->have_saved_sigmask = true;
    t->sigmask = mask & ~UNBLOCKABLE;
    return 0;
}

/* ---------- syscalls ---------- */

SYSCALL(rt_sigreturn)
{
    static struct lx_rt_sigframe frame;
    struct cpu_ctx c;

    /* the frame is at sp, that's where setup_frame left it */
    if (copy_from_guest(t->p->mm, &frame, sys_get(t, USER_SP), sizeof(frame)) < 0) {
        process_kill(t->p, LX_SIGSEGV);
        return 0;
    }

    struct lx_sigcontext *mc = &frame.uc.mcontext;
    ctx_save(t, &c);    /* for the things that are not in the frame (tpidr) */
    memcpy(c.x, mc->regs, sizeof(c.x));
    c.sp = mc->sp;
    c.pc = mc->pc;
    /*
     * Only take NZCV from the saved pstate. The frame is user controlled,
     * and pstate also contains the exception level...
     */
    c.pstate = mc->pstate & 0xf0000000;

    struct lx_fpsimd_context *fp = (void *)mc->reserved;
    if (fp->magic == LX_FPSIMD_MAGIC) {
        c.fpsr = fp->fpsr;
        c.fpcr = fp->fpcr;
        memcpy(c.v, fp->vregs, sizeof(c.v));
    }
    ctx_load(t, &c);
    t->sigmask = frame.uc.sigmask & ~UNBLOCKABLE;

    /* syscall_dispatch() puts our return value in x0, so return the restored x0 */
    return c.x[0];
}

/* sig, act, oldact, sigsetsize */
SYSCALL(rt_sigaction)
{
    int sig = a[0];
    struct lx_sigaction new;

    if (sig < 1 || sig > LX_NSIG)
        return -LX_EINVAL;
    struct lx_sigaction *sa = &t->p->sigact[sig];

    /* read the new one before writing the old one, they may be the same buffer */
    if (a[1] && copy_from_guest(t->p->mm, &new, a[1], sizeof(new)) < 0)
        return -LX_EFAULT;
    if (a[2] && copy_to_guest(t->p->mm, a[2], sa, sizeof(*sa)) < 0)
        return -LX_EFAULT;
    if (a[1]) {
        if (sig == LX_SIGKILL || sig == LX_SIGSTOP)
            return -LX_EINVAL;
        *sa = new;
    }
    return 0;
}

/* how, set, oldset, sigsetsize */
SYSCALL(rt_sigprocmask)
{
    uint64_t set, old = t->sigmask;

    if (a[1]) {
        if (copy_from_guest(t->p->mm, &set, a[1], sizeof(set)) < 0)
            return -LX_EFAULT;
        switch (a[0]) {
        case 0: t->sigmask |= set; break;       /* SIG_BLOCK */
        case 1: t->sigmask &= ~set; break;      /* SIG_UNBLOCK */
        case 2: t->sigmask = set; break;        /* SIG_SETMASK */
        default:
            return -LX_EINVAL;
        }
        t->sigmask &= ~UNBLOCKABLE;
    }
    if (a[2] && copy_to_guest(t->p->mm, a[2], &old, sizeof(old)) < 0)
        return -LX_EFAULT;
    /* if this unblocked something pending, signal_deliver picks it up on the way out */
    return 0;
}

SYSCALL(rt_sigpending)
{
    uint64_t set = (t->pending | t->p->pending) & t->sigmask;

    if (copy_to_guest(t->p->mm, a[0], &set, sizeof(set)) < 0)
        return -LX_EFAULT;
    return 0;
}

SYSCALL(rt_sigsuspend)
{
    if (set_temp_sigmask(t, a[0]) < 0)
        return -LX_EFAULT;
    while (!signal_pending(t))
        task_block(t, NULL, 0, -1);
    return -LX_EINTR;
}

/* new, old */
SYSCALL(sigaltstack)
{
    struct lx_stack old = t->altstack, new;

    old.flags = old.size ? 0 : LX_SS_DISABLE;
    if (a[1] && copy_to_guest(t->p->mm, a[1], &old, sizeof(old)) < 0)
        return -LX_EFAULT;
    if (a[0]) {
        if (copy_from_guest(t->p->mm, &new, a[0], sizeof(new)) < 0)
            return -LX_EFAULT;
        if (new.flags & LX_SS_DISABLE)
            memset(&t->altstack, 0, sizeof(t->altstack));
        else
            t->altstack = new;
    }
    return 0;
}

SYSCALL(kill)
{
    int pid = a[0], sig = a[1];
    int found = 0;

    if (sig < 0 || sig > LX_NSIG)
        return -LX_EINVAL;

    for (struct process *p = procs; p; p = p->next) {
        bool match;
        if (pid > 0)
            match = (p->pid == pid);
        else if (pid == 0)
            match = (p->pgid == t->p->pgid);
        else if (pid == -1)
            match = (p->pid != 1 && p != t->p);     /* everybody except init and ourselves */
        else
            match = (p->pgid == -pid);
        if (!match)
            continue;
        found++;
        if (sig != 0)       /* sig 0 = only check that the process exists */
            signal_send(p, NULL, sig);
    }
    return found ? 0 : -LX_ESRCH;
}

static long kill_thread(int tid, int sig)
{
    if (sig < 0 || sig > LX_NSIG)
        return -LX_EINVAL;
    for (struct task *o = tasks; o; o = o->next) {
        if (o->tid != tid)
            continue;
        if (sig != 0)
            signal_send(o->p, o, sig);
        return 0;
    }
    return -LX_ESRCH;
}

SYSCALL(tkill)
{
    return kill_thread(a[0], a[1]);
}

/* tgid, tid, sig. we don't check the tgid */
SYSCALL(tgkill)
{
    return kill_thread(a[1], a[2]);
}
