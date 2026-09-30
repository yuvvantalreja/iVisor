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
