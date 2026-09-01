/*
 * mm.c - address spaces: page tables, vmas, page faults, user memory access
 *
 * Same split as in Linux: the vma list says what *should* be mapped, the
 * page tables say what *is* mapped. mmap() and friends only touch the vma
 * list (and remove pages that already exist). Pages get allocated lazily in
 * mm_fault() the first time they are touched.
 *
 * The page tables are real aarch64 stage 1 tables living in guest RAM, the
 * MMU walks them itself. We also walk them in software whenever the kernel
 * needs to read/write user memory (guest_ptr), and call the same fault
 * handler when a page is missing.
 */
#include "ivisor.h"
#include <libkern/OSCacheControl.h>
#include <unistd.h>

#define PROT_MASK (LX_PROT_READ | LX_PROT_WRITE | LX_PROT_EXEC)

/* ---------- page tables ---------- */

/* returns the L3 entry for va. with create, missing L2/L3 tables are allocated */
static uint64_t *pte_get(struct mm *mm, uint64_t va, bool create)
{
    uint64_t *table = ipa_to_host(mm->pgd);

    for (int shift = 30; shift > 12; shift -= 9) {
        uint64_t *e = &table[(va >> shift) & 511];
        if (!(*e & PTE_VALID)) {
            if (!create)
                return NULL;
            *e = frame_alloc() | PTE_VALID | PTE_TABLE;
        }
        table = ipa_to_host(*e & PTE_ADDR);
    }
    return &table[(va >> 12) & 511];
}

/*
 * Find the next present pte at or after *va (and below end), updates *va.
 * If an L1/L2 entry is empty we skip the whole 1G/2M at once, otherwise
 * unmapping something like a 64G PROT_NONE reservation takes forever.
 */
static uint64_t *pte_next(struct mm *mm, uint64_t *va, uint64_t end)
{
    while (*va < end) {
        uint64_t *table = ipa_to_host(mm->pgd);
        int shift;

        for (shift = 30; shift > 12; shift -= 9) {
            uint64_t e = table[(*va >> shift) & 511];
            if (!(e & PTE_VALID))
                break;
            table = ipa_to_host(e & PTE_ADDR);
        }
        if (shift == 12) {
            uint64_t *pte = &table[(*va >> 12) & 511];
            if (*pte & PTE_VALID)
                return pte;
        }
        /* nothing here, go to the next page / 2M / 1G boundary */
        *va = ((*va >> shift) + 1) << shift;
    }
    return NULL;
}

#define for_each_pte(mm, va, pte, start, end) \
    for (uint64_t va = (start), *pte; (pte = pte_next(mm, &va, end)) != NULL; va += PAGE)

/* linux prot bits -> page descriptor */
static uint64_t pte_make(uint64_t ipa, int prot)
{
    uint64_t pte = ipa | PTE_VALID | PTE_TABLE | PTE_AF | PTE_SHARED | PTE_NG | PTE_PXN;

    /* PROT_NONE: keep the page (it may have data) but EL0 can't touch it */
    if (prot != 0)
        pte |= PTE_USER;
    if (!(prot & LX_PROT_WRITE))
        pte |= PTE_RO;
    if (!(prot & LX_PROT_EXEC))
        pte |= PTE_UXN;
    return pte;
}

/* map an existing frame (takes a ref). only used for the vdso right now */
void mm_map_frame(struct mm *mm, uint64_t va, uint64_t ipa, int prot)
{
    frame_ref(ipa);
    *pte_get(mm, va, true) = pte_make(ipa, prot);
}

/*
 * Remove all pages in [start, end), returns how many there were.
 * The caller has to flush the TLB if this is the live mm. The frames are
 * already on the free list at that point, but nobody else can allocate
 * them before we flush since we still hold the bkl.
 */
static int zap_range(struct mm *mm, uint64_t start, uint64_t end)
{
    int n = 0;

    for_each_pte(mm, va, pte, start, end) {
        frame_unref(*pte & PTE_ADDR);
        *pte = 0;
        n++;
    }
    return n;
}

static void flush_if_current(struct mm *mm, int changed)
{
    /* no need when building a new mm in exec, or when nothing was mapped */
    if (changed && current && current->p->mm == mm)
        tlb_flush();
}

/* ---------- mm lifetime ---------- */

/*
 * ASIDs: 8 bit, one per mm. When an asid gets reused there can still be
 * stale TLB entries from the previous owner, so whoever creates an mm must
 * tlb_flush() before running anything on it (fork and exec do this).
 * XXX this limits us to 255 processes. Could use 16 bit asids if
 * ID_AA64MMFR0.ASIDBits says so, or do the generation thing linux does.
 */
static bool asid_used[256];

struct mm *mm_new(void)
{
    int asid;

    for (asid = 1; asid < 256; asid++)
        if (!asid_used[asid])
            break;
    if (asid == 256)
        return NULL;
    asid_used[asid] = true;

    struct mm *mm = calloc(1, sizeof(*mm));
    mm->refs = 1;
    mm->asid = asid;
    mm->pgd = frame_alloc();
    return mm;
}

void mm_put(struct mm *mm)
{
    if (--mm->refs > 0)
        return;

    while (mm->vmas) {
        struct vma *v = mm->vmas;
        mm->vmas = v->next;
        zap_range(mm, v->start, v->end);
        if (v->file)
            file_put(v->file);
        free(v);
    }

    /* free the page table pages */
    uint64_t *l1 = ipa_to_host(mm->pgd);
    for (int i = 0; i < 512; i++) {
        if (!(l1[i] & PTE_VALID))
            continue;
        uint64_t *l2 = ipa_to_host(l1[i] & PTE_ADDR);
        for (int j = 0; j < 512; j++) {
            if (l2[j] & PTE_VALID)
                frame_unref(l2[j] & PTE_ADDR);
        }
        frame_unref(l1[i] & PTE_ADDR);
    }
    frame_unref(mm->pgd);

    asid_used[mm->asid] = false;
    free(mm);
}

/*
 * fork. Copies the vma list and every page that is present. Pages that were
 * never touched stay unmapped in the child and get faulted in there.
 * MAP_SHARED vmas (and the vdso, which is marked shared) point at the same
 * frames in both.
 *
 * TODO: copy-on-write. Would need to write-protect both sides here and
 * handle the write fault in mm_fault (frame refcounts are already there).
 * Copying is fine for now, a shell is a few hundred pages.
 */
struct mm *mm_fork(struct mm *old)
{
    struct mm *mm = mm_new();
    if (!mm)
        return NULL;
    mm->brk_start = old->brk_start;
    mm->brk = old->brk;
    mm->vdso = old->vdso;

    struct vma **tail = &mm->vmas;
    for (struct vma *v = old->vmas; v; v = v->next) {
        struct vma *n = malloc(sizeof(*n));
        *n = *v;
        n->next = NULL;
        if (n->file)
            n->file->refs++;
        *tail = n;
        tail = &n->next;

        /*
         * Shared anonymous memory: there is no file behind it, so if a
         * page isn't present yet parent and child would each fault in
         * their own frame later and not share anything. Populate first.
         */
        if ((v->flags & LX_MAP_SHARED) && !v->file) {
            for (uint64_t va = v->start; va < v->end; va += PAGE)
                mm_fault(old, va, LX_PROT_READ);
        }

        for_each_pte(old, va, pte, v->start, v->end) {
            uint64_t ipa = *pte & PTE_ADDR;
            if (v->flags & LX_MAP_SHARED) {
                frame_ref(ipa);
            } else {
                uint64_t copy = frame_alloc();
                memcpy(ipa_to_host(copy), ipa_to_host(ipa), PAGE);
                ipa = copy;
            }
            *pte_get(mm, va, true) = ipa | (*pte & ~PTE_ADDR);
        }
    }
    return mm;
}
