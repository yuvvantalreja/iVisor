/*
 * elf.c - ELF loader, initial stack, vdso mapping, execve
 *
 * Loading a binary is just a bunch of mmaps: each PT_LOAD becomes a file
 * backed vma (+ an anonymous one for bss) and the pages come in through
 * mm_fault() when they are first used.
 *
 * Dynamic linking needs surprisingly little from the kernel. If the binary
 * has a PT_INTERP we also map that file (ld.so) and jump to *its* entry
 * point. ld.so finds the actual program via the auxv (AT_PHDR, AT_ENTRY,
 * AT_BASE) and loads the libraries itself with normal open/mmap syscalls.
 *
 * Mostly follows fs/binfmt_elf.c in Linux, minus all the corner cases.
 */
#include "ivisor.h"
#define VDSO_WANT_IMAGE
#include "vdso_blob.h"
#include <mach/mach_time.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------- vdso ---------- */

/*
 * The vdso (vdso/vdso.c, built into vdso_blob.h) is a small .so that gets
 * mapped into every process, libc finds it through AT_SYSINFO_EHDR.
 * Layout: one data page that we fill in here, then the code right after it.
 * All processes map the same frames.
 */

/* must match vdso/vdso.c */
struct vdso_data {
    uint64_t numer, denom;      /* mach timebase: ticks * numer / denom = ns */
    int64_t realtime_offset;
};

#define VDSO_MAX_PAGES 8
static uint64_t vdso_data_frame;
static uint64_t vdso_code_frame[VDSO_MAX_PAGES];
static int vdso_pages;

void vdso_init(void)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);

    vdso_data_frame = frame_alloc();
    struct vdso_data *d = ipa_to_host(vdso_data_frame);
    d->numer = tb.numer;
    d->denom = tb.denom;
    d->realtime_offset = realtime_offset;

    vdso_pages = PAGE_UP(vdso_so_len) / PAGE;
    if (vdso_pages > VDSO_MAX_PAGES)
        die("vdso image too big");
    for (int i = 0; i < vdso_pages; i++) {
        vdso_code_frame[i] = frame_alloc();
        memcpy(ipa_to_host(vdso_code_frame[i]), vdso_so + i * PAGE, MIN(PAGE, vdso_so_len - i * PAGE));
    }
}

static void vdso_map(struct mm *mm)
{
    /* MAP_SHARED so that fork shares the frames instead of copying them */
    int flags = LX_MAP_SHARED | LX_MAP_ANONYMOUS | LX_MAP_FIXED;
    uint64_t base = mm_find_gap(mm, (1 + vdso_pages) * PAGE);

    mm_map(mm, base, PAGE, LX_PROT_READ, flags, NULL, 0);
    mm_map_frame(mm, base, vdso_data_frame, LX_PROT_READ);

    mm->vdso = base + PAGE;
    mm_map(mm, mm->vdso, vdso_pages * PAGE, LX_PROT_READ | LX_PROT_EXEC, flags, NULL, 0);
    for (int i = 0; i < vdso_pages; i++)
        mm_map_frame(mm, mm->vdso + i * PAGE, vdso_code_frame[i], LX_PROT_READ | LX_PROT_EXEC);
}

/* ---------- loading ---------- */

struct image {
    uint64_t bias;      /* load addr - link addr. 0 for ET_EXEC */
    uint64_t entry;
    uint64_t phdr;      /* where the program headers ended up in memory */
    uint64_t end;
    int phnum;
    char interp[LX_PATH_MAX];
};

#define MAX_PHDRS 64

/*
 * Map one ELF file into mm. ET_DYN images go to dyn_base, or anywhere in
 * the mmap area if dyn_base is 0 (that's what we do for ld.so).
 */
static int load_image(struct mm *mm, struct file *f, uint64_t dyn_base, struct image *im)
{
    Elf64_Ehdr eh;
    Elf64_Phdr ph[MAX_PHDRS];

    if (pread(f->hfd, &eh, sizeof(eh), 0) != sizeof(eh))
        return -LX_ENOEXEC;
    /* magic, ELFCLASS64, little endian */
    if (memcmp(eh.e_ident, "\177ELF\2\1", 6) != 0 || eh.e_machine != EM_AARCH64)
        return -LX_ENOEXEC;
    if (eh.e_type != ET_EXEC && eh.e_type != ET_DYN)
        return -LX_ENOEXEC;
    if (eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phnum == 0 || eh.e_phnum > MAX_PHDRS)
        return -LX_ENOEXEC;
    ssize_t phsize = eh.e_phnum * sizeof(Elf64_Phdr);
    if (pread(f->hfd, ph, phsize, eh.e_phoff) != phsize)
        return -LX_ENOEXEC;

    /* first pass: how much address space does the whole thing need */
    uint64_t lo = ~0ul, hi = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_vaddr + ph[i].p_memsz > USER_VA_END)
            return -LX_ENOEXEC;
        /* vaddr and file offset have to be congruent mod page size or we can't mmap it */
        if ((ph[i].p_vaddr - ph[i].p_offset) & (PAGE - 1))
            return -LX_ENOEXEC;
        lo = MIN(lo, PAGE_DOWN(ph[i].p_vaddr));
        hi = MAX(hi, PAGE_UP(ph[i].p_vaddr + ph[i].p_memsz));
    }
    if (hi <= lo)
        return -LX_ENOEXEC;

    if (eh.e_type == ET_DYN) {
        uint64_t base = dyn_base ? dyn_base : mm_find_gap(mm, hi - lo);
        if (!base)
            return -LX_ENOMEM;
        im->bias = base - lo;
    }

    for (int i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];

        if (p->p_type == PT_INTERP) {
            if (p->p_filesz >= sizeof(im->interp))
                return -LX_ENOEXEC;
            if (pread(f->hfd, im->interp, p->p_filesz, p->p_offset) != (ssize_t)p->p_filesz)
                return -LX_ENOEXEC;
        }
        if (p->p_type != PT_LOAD)
            continue;

        int prot = 0;
        if (p->p_flags & PF_R) prot |= LX_PROT_READ;
        if (p->p_flags & PF_W) prot |= LX_PROT_WRITE;
        if (p->p_flags & PF_X) prot |= LX_PROT_EXEC;

        /*
         *  start        file_end      end
         *    |--- from file ---|--- zero (bss) ---|
         * The page containing file_end is still file backed, mm_fault
         * only reads up to vma->file_end so the rest of it stays zero.
         */
        uint64_t start = PAGE_DOWN(im->bias + p->p_vaddr);
        uint64_t file_end = im->bias + p->p_vaddr + p->p_filesz;
        uint64_t end = PAGE_UP(im->bias + p->p_vaddr + p->p_memsz);
        uint64_t bss = start;
        long ret;

        if (p->p_filesz > 0) {
            bss = PAGE_UP(file_end);
            ret = mm_map(mm, start, bss - start, prot, LX_MAP_PRIVATE | LX_MAP_FIXED, f, PAGE_DOWN(p->p_offset));
            if (ret < 0)
                return ret;
            mm_find(mm, start)->file_end = file_end;
        }
        if (end > bss) {
            ret = mm_map(mm, bss, end - bss, prot, LX_MAP_PRIVATE | LX_MAP_ANONYMOUS | LX_MAP_FIXED, NULL, 0);
            if (ret < 0)
                return ret;
        }

        /* the segment that contains the phdr table tells us its address (for AT_PHDR) */
        if (eh.e_phoff >= p->p_offset && eh.e_phoff < p->p_offset + p->p_filesz)
            im->phdr = im->bias + p->p_vaddr + (eh.e_phoff - p->p_offset);
    }

    im->entry = im->bias + eh.e_entry;
    im->end = im->bias + hi;
    im->phnum = eh.e_phnum;
    return 0;
}
