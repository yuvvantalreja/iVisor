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

/* ---------- vmas ---------- */

/*
 * First vma with end > addr. NOT necessarily one that contains addr, the
 * caller has to check v->start (this is the same convention as linux's
 * find_vma and yes it is easy to get wrong).
 */
struct vma *mm_find(struct mm *mm, uint64_t addr)
{
    struct vma *v = mm->vmas;

    while (v && v->end <= addr)
        v = v->next;
    return v;
}

/* first fit in the mmap area. linear scan, fine for a few hundred vmas */
uint64_t mm_find_gap(struct mm *mm, uint64_t len)
{
    uint64_t addr = MMAP_BASE;

    for (struct vma *v = mm_find(mm, addr); v && v->start < addr + len; v = v->next)
        addr = v->end;
    if (addr + len > USER_VA_END)
        return 0;
    return addr;
}

/* if a vma crosses addr, cut it in two there */
static void vma_split(struct mm *mm, uint64_t addr)
{
    struct vma *v = mm_find(mm, addr);

    if (!v || v->start >= addr)
        return;
    struct vma *hi = malloc(sizeof(*hi));
    *hi = *v;
    hi->start = addr;
    hi->file_off += addr - v->start;
    if (hi->file)
        hi->file->refs++;
    v->end = addr;
    v->next = hi;
}

static void mm_unmap(struct mm *mm, uint64_t start, uint64_t end)
{
    /* after splitting, every vma is either completely inside or outside */
    vma_split(mm, start);
    vma_split(mm, end);

    struct vma **pp = &mm->vmas;
    while (*pp && (*pp)->start < end) {
        struct vma *v = *pp;
        if (v->start < start) {
            pp = &v->next;
            continue;
        }
        *pp = v->next;
        if (v->file)
            file_put(v->file);
        free(v);
    }
    flush_if_current(mm, zap_range(mm, start, end));
}

/*
 * Guts of mmap: just adds a vma, nothing gets mapped here.
 * Returns the address or -errno.
 * TODO: merge with neighbouring vmas. Right now the list only ever grows
 * (e.g. one vma per brk() call).
 */
long mm_map(struct mm *mm, uint64_t addr, uint64_t len, int prot, int flags, struct file *f, uint64_t off)
{
    len = PAGE_UP(len);
    if (len == 0 || len > USER_VA_END)
        return -LX_EINVAL;

    if (flags & (LX_MAP_FIXED | LX_MAP_FIXED_NOREPLACE)) {
        if ((addr & (PAGE - 1)) || addr + len > USER_VA_END)
            return -LX_EINVAL;
        struct vma *v = mm_find(mm, addr);
        if (v && v->start < addr + len) {
            if (flags & LX_MAP_FIXED_NOREPLACE)
                return -LX_EEXIST;
            mm_unmap(mm, addr, addr + len);
        }
    } else {
        /* addr is only a hint, use it if that range happens to be free */
        addr = PAGE_DOWN(addr);
        struct vma *v = mm_find(mm, addr);
        if (addr == 0 || addr + len > USER_VA_END || (v && v->start < addr + len))
            addr = mm_find_gap(mm, len);
        if (addr == 0)
            return -LX_ENOMEM;
    }

    struct vma *n = calloc(1, sizeof(*n));
    n->start = addr;
    n->end = addr + len;
    n->file_end = n->end;
    n->prot = prot & PROT_MASK;
    n->flags = flags;
    n->file = f;
    n->file_off = off;
    if (f)
        f->refs++;

    /* sorted insert */
    struct vma **pp = &mm->vmas;
    while (*pp && (*pp)->start < addr)
        pp = &(*pp)->next;
    n->next = *pp;
    *pp = n;
    return addr;
}

/* ---------- page faults ---------- */

/*
 * access is one of LX_PROT_READ/WRITE/EXEC.
 * Returns 0 if the fault was fixed and the access should be retried,
 * otherwise -SEGV_MAPERR / -SEGV_ACCERR (the si_code for the SIGSEGV).
 */
int mm_fault(struct mm *mm, uint64_t va, int access)
{
    if (va >= USER_VA_END)
        return -LX_SEGV_MAPERR;
    struct vma *v = mm_find(mm, va);
    if (!v || v->start > va)
        return -LX_SEGV_MAPERR;

    /* on arm anything that is accessible at all is readable */
    bool ok = (v->prot & access) || (access == LX_PROT_READ && v->prot != 0);
    if (!ok)
        return -LX_SEGV_ACCERR;

    uint64_t *pte = pte_get(mm, va, true);
    if (*pte & PTE_VALID) {
        /*
         * Already mapped. Happens when two threads fault on the same page,
         * or from guest_ptr(). If the pte is what it should be just retry.
         */
        if (*pte == pte_make(*pte & PTE_ADDR, v->prot))
            return 0;
        return -LX_SEGV_ACCERR;
    }

    uint64_t page = PAGE_DOWN(va);
    uint64_t ipa = frame_alloc();
    if (v->file && page < v->file_end) {
        /* file backed: read the page (or what's left of the file part) */
        size_t n = MIN(PAGE, v->file_end - page);
        off_t off = v->file_off + (page - v->start);
        if (pread(v->file->hfd, ipa_to_host(ipa), n, off) < 0) {
            frame_unref(ipa);
            return -LX_SEGV_ACCERR;     /* XXX should be SIGBUS */
        }
    }

    /*
     * The frame might have contained other code earlier. Not 100% sure that
     * invalidating through the host mapping is enough for the guest's view
     * of the icache, but I haven't seen stale instructions with this.
     */
    if (v->prot & LX_PROT_EXEC)
        sys_icache_invalidate(ipa_to_host(ipa), PAGE);

    *pte = pte_make(ipa, v->prot);
    return 0;
}

/* ---------- access to user memory from the kernel ---------- */

/*
 * Translate a user address to a host pointer, like the MMU would (and fault
 * the page in if needed). The pointer is only good until the end of that 4k
 * page! The next page can be anywhere.
 */
void *guest_ptr(struct mm *mm, uint64_t va, bool write)
{
    for (int try = 0; try < 2; try++) {
        uint64_t *pte = NULL;
        if (va < USER_VA_END)
            pte = pte_get(mm, va, false);
        if (pte && (*pte & PTE_VALID) && (*pte & PTE_USER)) {
            if (!write || !(*pte & PTE_RO))
                return (uint8_t *)ipa_to_host(*pte & PTE_ADDR) + (va & (PAGE - 1));
        }
        if (mm_fault(mm, va, write ? LX_PROT_WRITE : LX_PROT_READ) < 0)
            return NULL;
    }
    return NULL;
}

static int guest_copy(struct mm *mm, uint64_t va, void *buf, size_t n, bool write)
{
    char *b = buf;

    while (n > 0) {
        size_t chunk = MIN(n, PAGE - (va & (PAGE - 1)));
        void *p = guest_ptr(mm, va, write);
        if (!p)
            return -LX_EFAULT;
        if (write)
            memcpy(p, b, chunk);
        else
            memcpy(b, p, chunk);
        va += chunk;
        b += chunk;
        n -= chunk;
    }
    return 0;
}

int copy_from_guest(struct mm *mm, void *dst, uint64_t va, size_t n)
{
    return guest_copy(mm, va, dst, n, false);
}

int copy_to_guest(struct mm *mm, uint64_t va, const void *src, size_t n)
{
    return guest_copy(mm, va, (void *)src, n, true);
}

/* returns strlen or -errno. slow (one translation per byte) but simple */
int str_from_guest(struct mm *mm, char *dst, uint64_t va, size_t max)
{
    for (size_t i = 0; i < max; i++) {
        char *p = guest_ptr(mm, va + i, false);
        if (!p)
            return -LX_EFAULT;
        dst[i] = *p;
        if (*p == '\0')
            return i;
    }
    return -LX_ENAMETOOLONG;
}

/* ---------- syscalls ---------- */

SYSCALL(mmap)
{
    uint64_t addr = a[0], len = a[1], off = a[5];
    int prot = a[2], flags = a[3], fd = a[4];
    struct file *f = NULL;

    if (!(flags & LX_MAP_ANONYMOUS)) {
        f = fd_get(t->p, fd);
        if (!f)
            return -LX_EBADF;
        if (f->type != F_HOST || (off & (PAGE - 1))) {
            file_put(f);
            return -LX_EINVAL;
        }
    }
    long ret = mm_map(t->p->mm, addr, len, prot, flags, f, off);
    if (f)
        file_put(f);    /* the vma has its own ref */
    return ret;
}

SYSCALL(munmap)
{
    uint64_t addr = a[0], len = a[1];

    if ((addr & (PAGE - 1)) || len == 0 || addr + len > USER_VA_END)
        return -LX_EINVAL;
    mm_unmap(t->p->mm, addr, addr + PAGE_UP(len));
    return 0;
}

SYSCALL(mprotect)
{
    struct mm *mm = t->p->mm;
    uint64_t start = a[0], end = start + PAGE_UP(a[1]);
    int prot = a[2] & PROT_MASK;
    int n = 0;

    if ((start & (PAGE - 1)) || end > USER_VA_END)
        return -LX_EINVAL;

    vma_split(mm, start);
    vma_split(mm, end);
    for (struct vma *v = mm_find(mm, start); v && v->start < end; v = v->next)
        v->prot = prot;
    /* FIXME: should return ENOMEM if part of the range isn't mapped */

    /* pages that are already there need their pte changed now */
    for_each_pte(mm, va, pte, start, end) {
        *pte = pte_make(*pte & PTE_ADDR, prot);
        n++;
    }
    flush_if_current(mm, n);
    return 0;
}

/* heap. starts right after the binary, the program moves the end ("break") */
SYSCALL(brk)
{
    struct mm *mm = t->p->mm;
    uint64_t new_brk = a[0];
    uint64_t old_end = PAGE_UP(mm->brk), new_end = PAGE_UP(new_brk);

    /* brk(0) is how libc asks for the current value. errors also return it */
    if (new_brk < mm->brk_start || new_end > MMAP_BASE)
        return mm->brk;

    if (new_end > old_end) {
        struct vma *v = mm_find(mm, old_end);
        if (v && v->start < new_end)
            return mm->brk;     /* something is in the way */
        mm_map(mm, old_end, new_end - old_end, LX_PROT_READ | LX_PROT_WRITE,
               LX_MAP_PRIVATE | LX_MAP_ANONYMOUS | LX_MAP_FIXED, NULL, 0);
    } else if (new_end < old_end) {
        mm_unmap(mm, new_end, old_end);
    }
    mm->brk = new_brk;
    return new_brk;
}

SYSCALL(madvise)
{
    struct mm *mm = t->p->mm;
    uint64_t start = a[0], end = start + PAGE_UP(a[1]);
    int advice = a[2];
    int n = 0;

    /* everything except DONTNEED really is just advice */
    if (advice != LX_MADV_DONTNEED || end > USER_VA_END)
        return 0;

    /*
     * MADV_DONTNEED has to actually drop the pages, malloc implementations
     * depend on getting zeroed memory back afterwards.
     */
    for (struct vma *v = mm_find(mm, start); v && v->start < end; v = v->next) {
        if (v->flags & LX_MAP_SHARED)
            continue;
        n += zap_range(mm, MAX(start, v->start), MIN(end, v->end));
    }
    flush_if_current(mm, n);
    return 0;
}
