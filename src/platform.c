/*
 * platform.c - the Hypervisor.framework side: VM, guest RAM, vcpus, TLB flush
 *
 * How the trap path works (not obvious, so writing it down):
 *
 * An svc at EL0 does NOT exit the VM. It gets delivered to *guest* EL1
 * through VBAR_EL1, same as on real hardware. HVF only returns to us for
 * things that go to EL2 (hvc, stage 2 aborts, ...). We have no guest kernel,
 * so every entry of the guest's vector table is just
 *
 *      hvc #<slot>     -> VM exit, the slot number ends up in the syndrome
 *      eret            -> where we resume: back to EL0
 *
 * When the exception was taken the cpu saved the EL0 pc/pstate in ELR_EL1 /
 * SPSR_EL1, and the eret restores them. So we never really deal with PC and
 * CPSR: a stopped vcpu is always "parked" on that eret, and the user context
 * of a thread is x0-x30, SP_EL0, ELR_EL1 (pc), SPSR_EL1 (pstate). Making a
 * thread return somewhere else (signal handler, exec) = writing ELR_EL1.
 *
 * Memory: stage 2 is a single RWX hv_vm_map() of all guest RAM, done once.
 * The real work is in the stage 1 tables, which we build inside guest RAM
 * with a 4k granule (mm.c). That's how the guest gets 4k pages when the host
 * has 16k. TTBR1 maps the one page that holds the vectors and is the same
 * for all vcpus, TTBR0 is the page table of the current process.
 */
#include "ivisor.h"
#include <mach/mach_time.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <time.h>

#define HV(call) do {                                           \
        hv_return_t ret_ = (call);                              \
        if (ret_ != HV_SUCCESS)                                 \
            die("%s failed: 0x%x", #call, ret_);                \
    } while (0)

/* slot 8 = sync exception from lower EL using aarch64. the only one we expect */
#define VEC_EL0_SYNC  8
#define KVA_HVC       (KERNEL_VA + VEC_EL0_SYNC * 0x80)
#define KVA_ERET      (KVA_HVC + 4)
#define KVA_TLB_STUB  (KERNEL_VA + 0x800)   /* right after the 16 vectors */
#define HVC_TLB_DONE  0x20
#define PSTATE_EL1H   0x3c5                 /* EL1h, DAIF masked */
#define EC_HVC        0x16

uint8_t *ram;
int64_t realtime_offset;
static uint64_t kernel_pgd;     /* L1 table for TTBR1 */

void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "ivisor: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

/*
 * Frame allocator. Guest RAM is split into 4k frames, each with a refcount
 * (frames can be shared: vdso, MAP_SHARED after fork).
 *
 * Frames that were never used are still zero because the RAM is a fresh
 * anonymous mmap, so only recycled frames need a memset. This also means the
 * host only commits memory the guest actually touched.
 */
static uint64_t nframes;
static uint64_t nfresh;         /* frames >= nfresh have never been handed out */
static uint32_t *free_stack;
static uint32_t nfree;
static uint16_t *frame_refs;

uint64_t frame_alloc(void)
{
    uint32_t f;

    if (nfree > 0) {
        f = free_stack[--nfree];
        memset(ram + f * PAGE, 0, PAGE);
    } else if (nfresh < nframes) {
        f = nfresh++;
    } else {
        /* TODO: should kill the process that faulted instead of everything */
        die("out of guest memory (try a bigger -m)");
    }
    frame_refs[f] = 1;
    return RAM_IPA + f * PAGE;
}

void frame_ref(uint64_t ipa)
{
    frame_refs[(ipa - RAM_IPA) / PAGE]++;
}

void frame_unref(uint64_t ipa)
{
    uint32_t f = (ipa - RAM_IPA) / PAGE;

    if (--frame_refs[f] == 0)
        free_stack[nfree++] = f;
}

void platform_init(uint64_t ram_mb)
{
    uint64_t ram_size = ram_mb << 20;

    HV(hv_vm_create(NULL));
    ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ram == MAP_FAILED)
        die("can't allocate %llu MB of guest RAM", ram_mb);
    HV(hv_vm_map(ram, RAM_IPA, ram_size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    realtime_offset = now.tv_sec * 1000000000ll + now.tv_nsec - (int64_t)mono_ns();

    nframes = ram_size / PAGE;
    free_stack = calloc(nframes, sizeof(uint32_t));
    frame_refs = calloc(nframes, sizeof(uint16_t));

    /* the whole "guest kernel": vector table + tlb stub in one page */
    uint64_t kpage = frame_alloc();
    uint32_t *code = ipa_to_host(kpage);
    for (int slot = 0; slot < 16; slot++) {
        /* each vector slot is 0x80 bytes = 32 insns */
        code[slot * 32] = 0xd4000002 | (slot << 5);     // hvc #slot
        code[slot * 32 + 1] = 0xd69f03e0;               // eret
    }
    uint32_t *stub = code + (KVA_TLB_STUB - KERNEL_VA) / 4;
    stub[0] = 0xd508831f;                               // tlbi vmalle1is
    stub[1] = 0xd5033b9f;                               // dsb ish
    stub[2] = 0xd5033fdf;                               // isb
    stub[3] = 0xd4000002 | (HVC_TLB_DONE << 5);         // hvc #0x20

    /* TTBR1 tables: just KERNEL_VA -> kpage, readable+executable at EL1 only */
    uint64_t l2 = frame_alloc();
    uint64_t l3 = frame_alloc();
    kernel_pgd = frame_alloc();
    *(uint64_t *)ipa_to_host(kernel_pgd) = l2 | PTE_VALID | PTE_TABLE;
    *(uint64_t *)ipa_to_host(l2) = l3 | PTE_VALID | PTE_TABLE;
    *(uint64_t *)ipa_to_host(l3) = kpage | PTE_VALID | PTE_TABLE | PTE_AF | PTE_SHARED | PTE_RO | PTE_UXN;
}

/* ---------- vcpu ---------- */

uint64_t reg_get(struct task *t, hv_reg_t r)
{
    uint64_t v;
    HV(hv_vcpu_get_reg(t->vcpu, r, &v));
    return v;
}

void reg_set(struct task *t, hv_reg_t r, uint64_t v)
{
    HV(hv_vcpu_set_reg(t->vcpu, r, v));
}

uint64_t sys_get(struct task *t, hv_sys_reg_t r)
{
    uint64_t v;
    HV(hv_vcpu_get_sys_reg(t->vcpu, r, &v));
    return v;
}

void sys_set(struct task *t, hv_sys_reg_t r, uint64_t v)
{
    HV(hv_vcpu_set_sys_reg(t->vcpu, r, v));
}

/* for debugging: print everything we know about a stopped vcpu */
void dump_regs(struct task *t)
{
    fprintf(stderr, "pc=%llx cpsr=%llx\n", reg_get(t, HV_REG_PC), reg_get(t, HV_REG_CPSR));
    fprintf(stderr, "elr_el1=%llx spsr_el1=%llx esr_el1=%llx far_el1=%llx sp_el0=%llx\n",
            sys_get(t, HV_SYS_REG_ELR_EL1), sys_get(t, HV_SYS_REG_SPSR_EL1), sys_get(t, HV_SYS_REG_ESR_EL1),
            sys_get(t, HV_SYS_REG_FAR_EL1), sys_get(t, HV_SYS_REG_SP_EL0));
    for (int i = 0; i < 31; i++)
        fprintf(stderr, "x%-2d=%016llx%s", i, reg_get(t, REG_X(i)), (i % 4 == 3) ? "\n" : "  ");
    fprintf(stderr, "\n");
}

/*
 * Point TTBR0 at the task's page tables. The ASID goes in the top 16 bits.
 * All vcpus are in the same VM so their TLB entries would get mixed up
 * between processes without it.
 */
void vcpu_set_mm(struct task *t)
{
    struct mm *mm = t->p->mm;

    sys_set(t, HV_SYS_REG_TTBR0_EL1, mm->pgd | ((uint64_t)mm->asid << 48));
}

/*
 * Has to be called on the thread that will run the vcpu, HVF binds a vcpu
 * to the thread that created it.
 */
int vcpu_create(struct task *t)
{
    if (hv_vcpu_create(&t->vcpu, &t->exit, NULL) != HV_SUCCESS)
        return -1;      /* most likely hit the vcpu limit (64 on my machine) */
    t->vcpu_live = true;

    /*
     * TCR_EL1: 39 bit VAs + 4k granule for both TTBR0 and TTBR1, cacheable
     * inner-shareable table walks, IPS copied from ID_AA64MMFR0.PARange.
     * (TG0 = 0 means 4k, TG1 uses a different encoding where 2 means 4k...)
     */
    uint64_t parange = sys_get(t, HV_SYS_REG_ID_AA64MMFR0_EL1) & 7;
    uint64_t tcr = 0;
    tcr |= 25ul;                                    // T0SZ
    tcr |= (1ul << 8) | (1ul << 10) | (3ul << 12);  // IRGN0, ORGN0, SH0
    tcr |= 25ul << 16;                              // T1SZ
    tcr |= (1ul << 24) | (1ul << 26) | (3ul << 28); // IRGN1, ORGN1, SH1
    tcr |= 2ul << 30;                               // TG1 = 4k
    tcr |= parange << 32;                           // IPS
    sys_set(t, HV_SYS_REG_TCR_EL1, tcr);
    sys_set(t, HV_SYS_REG_MAIR_EL1, 0xff);          // attr 0 = normal memory, WB cacheable
    sys_set(t, HV_SYS_REG_TTBR1_EL1, kernel_pgd);
    sys_set(t, HV_SYS_REG_VBAR_EL1, KERNEL_VA);
    sys_set(t, HV_SYS_REG_CPACR_EL1, 3ul << 20);    // FPEN: no FP/SIMD traps

    /*
     * SCTLR_EL1: M (mmu), C, I (caches), and DZE/UCT/UCI so that EL0 can
     * use dc zva, read CTR_EL0 and do cache maintenance, like on linux.
     * Without the MMU everything is device memory and atomics fault.
     */
    uint64_t sctlr = sys_get(t, HV_SYS_REG_SCTLR_EL1);
    sctlr |= (1ul << 0) | (1ul << 2) | (1ul << 12);
    sctlr |= (1ul << 14) | (1ul << 15) | (1ul << 26);
    sys_set(t, HV_SYS_REG_SCTLR_EL1, sctlr);

    /*
     * For the vdso: allow EL0 to read CNTVCT_EL0 (EL0VCTEN) and make the
     * counter equal to mach_absolute_time(). hv_vcpu.h says
     * CNTVCT_EL0 = mach_absolute_time() - vtimer_offset.
     */
    sys_set(t, HV_SYS_REG_CNTKCTL_EL1, sys_get(t, HV_SYS_REG_CNTKCTL_EL1) | 2);
    HV(hv_vcpu_set_vtimer_offset(t->vcpu, 0));

    /* start out parked like any other stopped vcpu */
    reg_set(t, HV_REG_PC, KVA_ERET);
    reg_set(t, HV_REG_CPSR, PSTATE_EL1H);
    vcpu_set_mm(t);
    return 0;
}

void vcpu_destroy(struct task *t)
{
    t->vcpu_live = false;
    hv_vcpu_destroy(t->vcpu);
}

/*
 * Run guest code until something happens that the kernel has to look at.
 * Returns EV_TRAP for a sync exception from EL0 (syscall, fault, ... the
 * caller reads ESR_EL1) or EV_KICK if somebody called vcpu_kick() on us.
 * In both cases the vcpu is parked at the eret afterwards.
 */
int vcpu_run(struct task *t)
{
    for (;;) {
        HV(hv_vcpu_run(t->vcpu));

        if (t->exit->reason == HV_EXIT_REASON_EXCEPTION) {
            uint64_t syn = t->exit->exception.syndrome;
            if ((syn >> 26) == EC_HVC && (syn & 0xffff) == VEC_EL0_SYNC)
                return EV_TRAP;
            /* any other vector, or a stage 2 fault: bug on our side */
            dump_regs(t);
            die("unexpected VM exit: syndrome=%llx va=%llx", syn, t->exit->exception.virtual_address);
        }

        if (t->exit->reason == HV_EXIT_REASON_CANCELED) {
            uint64_t pc = reg_get(t, HV_REG_PC);
            uint64_t cpsr = reg_get(t, HV_REG_CPSR);

            if ((cpsr & 0xf) == 0) {
                /*
                 * Kicked while in EL0. Do by hand what an exception would
                 * have done (save pc/pstate in ELR/SPSR) and park.
                 */
                sys_set(t, USER_PC, pc);
                sys_set(t, USER_PSTATE, cpsr);
                reg_set(t, HV_REG_PC, KVA_ERET);
                reg_set(t, HV_REG_CPSR, PSTATE_EL1H);
                return EV_KICK;
            }
            if (pc == KVA_ERET)
                return EV_KICK;     /* hadn't left yet */
            /*
             * Otherwise we are at EL1 between exception entry and the hvc.
             * Can't treat that as a kick or the syscall would get lost,
             * just continue and the hvc exit comes right after.
             */
            continue;
        }

        /* HV_EXIT_REASON_VTIMER_ACTIVATED etc: don't care */
    }
}

/*
 * Force the vcpu out of hv_vcpu_run(). If it is not running right now the
 * next hv_vcpu_run() returns immediately instead (documented in hv_vcpu.h),
 * so there is no lost-kick race.
 */
void vcpu_kick(struct task *t)
{
    if (t->vcpu_live)
        hv_vcpus_exit(&t->vcpu, 1);
}

/*
 * The host can't invalidate the guest's stage 1 TLB from outside, a TLBI has
 * to be executed in the guest at EL1. So after removing or downgrading PTEs
 * we point the vcpu at the stub (tlbi vmalle1is; dsb; isb; hvc) and run it.
 * The "is" variant broadcasts to the other vcpus.
 *
 * Called with the bkl held, on the current task's vcpu.
 *
 * NB: macOS 27 has hv_vcpu_invalidate_tlb() which would probably replace
 * this, but it doesn't exist on older versions.
 * TODO: flush only the affected range/asid instead of everything
 */
void tlb_flush(void)
{
    struct task *t = current;

    reg_set(t, HV_REG_PC, KVA_TLB_STUB);
    for (;;) {
        HV(hv_vcpu_run(t->vcpu));
        if (t->exit->reason != HV_EXIT_REASON_EXCEPTION)
            continue;   /* got kicked in the middle, finish the flush first */
        uint64_t syn = t->exit->exception.syndrome;
        if ((syn >> 26) == EC_HVC && (syn & 0xffff) == HVC_TLB_DONE)
            break;
        dump_regs(t);
        die("unexpected VM exit in tlb stub: syndrome=%llx", syn);
    }
    reg_set(t, HV_REG_PC, KVA_ERET);
}

void ctx_save(struct task *t, struct cpu_ctx *c)
{
    for (int i = 0; i < 31; i++)
        c->x[i] = reg_get(t, REG_X(i));
    c->sp = sys_get(t, USER_SP);
    c->pc = sys_get(t, USER_PC);
    c->pstate = sys_get(t, USER_PSTATE);
    c->tpidr = sys_get(t, HV_SYS_REG_TPIDR_EL0);
    c->fpcr = reg_get(t, HV_REG_FPCR);
    c->fpsr = reg_get(t, HV_REG_FPSR);
    for (int i = 0; i < 32; i++)
        HV(hv_vcpu_get_simd_fp_reg(t->vcpu, HV_SIMD_FP_REG_Q0 + i, (hv_simd_fp_uchar16_t *)&c->v[i]));
}

void ctx_load(struct task *t, const struct cpu_ctx *c)
{
    for (int i = 0; i < 31; i++)
        reg_set(t, REG_X(i), c->x[i]);
    sys_set(t, USER_SP, c->sp);
    sys_set(t, USER_PC, c->pc);
    sys_set(t, USER_PSTATE, c->pstate);
    sys_set(t, HV_SYS_REG_TPIDR_EL0, c->tpidr);
    reg_set(t, HV_REG_FPCR, c->fpcr);
    reg_set(t, HV_REG_FPSR, c->fpsr);
    for (int i = 0; i < 32; i++)
        HV(hv_vcpu_set_simd_fp_reg(t->vcpu, HV_SIMD_FP_REG_Q0 + i, *(const hv_simd_fp_uchar16_t *)&c->v[i]));
}

/* ---------- time ---------- */

/*
 * CLOCK_MONOTONIC = mach_absolute_time() in ns. The guest sees the same
 * counter in CNTVCT_EL0 (vtimer offset is 0), so the vdso can do this exact
 * computation without trapping.
 */
uint64_t mono_ns(void)
{
    static mach_timebase_info_data_t tb;

    if (tb.denom == 0)
        mach_timebase_info(&tb);
    uint64_t ticks = mach_absolute_time();
    /* split the division so ticks * numer can't overflow */
    return ticks / tb.denom * tb.numer + ticks % tb.denom * tb.numer / tb.denom;
}

/*
 * CLOCK_REALTIME is monotonic + an offset sampled once in platform_init().
 * It used to call clock_gettime(CLOCK_REALTIME) here, but then the syscall
 * and the vdso (which only knows the offset) could disagree by a little and
 * the vdso test failed every now and then. Downside: we don't notice if the
 * host clock gets adjusted while we run.
 */
uint64_t real_ns(void)
{
    return mono_ns() + realtime_offset;
}
