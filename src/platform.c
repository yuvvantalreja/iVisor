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
