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

/* ---------- initial stack ---------- */

/*
 * What the new program expects at sp (low to high address):
 *
 *      argc
 *      argv[0] ... argv[argc-1], NULL
 *      envp[0] ... NULL
 *      auxv (key, value) pairs ..., AT_NULL
 *      ... the strings etc. that the pointers above point to ...
 *
 * see create_elf_tables() in fs/binfmt_elf.c
 */

/* copy len bytes to the stack, returns their address or 0 if it doesn't fit */
static uint64_t push(struct mm *mm, uint64_t *sp, const void *data, size_t len)
{
    /* arbitrary limit: args + env may use up to half the stack */
    if (len > *sp - (STACK_TOP - STACK_SIZE / 2))
        return 0;
    if (copy_to_guest(mm, *sp - len, data, len) < 0)
        return 0;
    *sp -= len;
    return *sp;
}

static int build_stack(struct mm *mm, char **argv, char **envp, const struct image *main,
                       const struct image *interp, const char *execfn, uint64_t *sp_out)
{
    int argc = 0, envc = 0;
    while (argv[argc])
        argc++;
    while (envp[envc])
        envc++;

    uint64_t sp = STACK_TOP;
    uint64_t *vec = calloc(argc + envc + 64, sizeof(uint64_t));    /* 64 is plenty for the auxv */
    int n = 0;
    bool ok = true;

    uint8_t random[16];
    arc4random_buf(random, sizeof(random));
    uint64_t execfn_p = push(mm, &sp, execfn, strlen(execfn) + 1);
    uint64_t platform_p = push(mm, &sp, "aarch64", 8);
    uint64_t random_p = push(mm, &sp, random, sizeof(random));
    if (!execfn_p || !platform_p || !random_p)
        ok = false;

    vec[n++] = argc;
    for (int i = 0; i < argc; i++) {
        vec[n] = push(mm, &sp, argv[i], strlen(argv[i]) + 1);
        if (!vec[n++])
            ok = false;
    }
    vec[n++] = 0;
    for (int i = 0; i < envc; i++) {
        vec[n] = push(mm, &sp, envp[i], strlen(envp[i]) + 1);
        if (!vec[n++])
            ok = false;
    }
    vec[n++] = 0;

#define AUX(key, val) do { vec[n++] = (key); vec[n++] = (val); } while (0)
    AUX(AT_SYSINFO_EHDR, mm->vdso);
    AUX(AT_HWCAP, LX_HWCAP_BASELINE);
    AUX(AT_HWCAP2, 0);
    AUX(AT_PAGESZ, PAGE);
    AUX(AT_CLKTCK, 100);
    AUX(AT_PHDR, main->phdr);
    AUX(AT_PHENT, sizeof(Elf64_Phdr));
    AUX(AT_PHNUM, main->phnum);
    AUX(AT_ENTRY, main->entry);
    AUX(AT_BASE, interp->bias);     /* 0 if there is no interpreter */
    AUX(AT_FLAGS, 0);
    AUX(AT_UID, 0);
    AUX(AT_EUID, 0);
    AUX(AT_GID, 0);
    AUX(AT_EGID, 0);
    AUX(AT_SECURE, 0);
    AUX(AT_RANDOM, random_p);       /* glibc uses this for the stack protector canary */
    AUX(AT_EXECFN, execfn_p);
    AUX(AT_PLATFORM, platform_p);
    AUX(AT_NULL, 0);
#undef AUX

    sp = (sp - n * 8) & ~15ul;      /* sp must be 16 byte aligned at entry */
    if (copy_to_guest(mm, sp, vec, n * 8) < 0)
        ok = false;
    free(vec);

    *sp_out = sp;
    return ok ? 0 : -LX_E2BIG;
}

/* ---------- exec ---------- */

#define MAX_SHEBANG_DEPTH 4

/*
 * Builds the whole new address space first and only then throws away the
 * old one, so if anything fails we can still return an error to the caller.
 */
static int exec_at_depth(struct task *t, const char *path, char **argv, char **envp, int depth)
{
    struct process *p = t->p;
    char exe[LX_PATH_MAX];
    char head[256] = {0};
    struct file *f, *fi;
    struct stat st;
    int ret;

    ret = file_open(t, path, exe, &f);
    if (ret < 0)
        return ret;
    if (fstat(f->hfd, &st) < 0 || !S_ISREG(st.st_mode) || !(st.st_mode & 0111)) {
        file_put(f);
        return -LX_EACCES;
    }

    /* scripts: "#!interp [arg]" -> exec interp [arg] path argv[1..] */
    if (pread(f->hfd, head, sizeof(head) - 1, 0) > 2 && head[0] == '#' && head[1] == '!') {
        file_put(f);
        if (depth == MAX_SHEBANG_DEPTH)
            return -LX_ELOOP;

        head[strcspn(head, "\n")] = '\0';
        char *interp = head + 2 + strspn(head + 2, " \t");
        char *arg = interp + strcspn(interp, " \t");
        if (*arg) {
            *arg++ = '\0';
            arg += strspn(arg, " \t");
        }

        int argc = 0, n = 0;
        while (argv[argc])
            argc++;
        char **nargv = calloc(argc + 4, sizeof(char *));
        nargv[n++] = interp;
        if (*arg)
            nargv[n++] = arg;
        nargv[n++] = (char *)path;
        for (int i = 1; i < argc; i++)
            nargv[n++] = argv[i];
        ret = exec_at_depth(t, interp, nargv, envp, depth + 1);
        free(nargv);
        return ret;
    }

    struct mm *mm = mm_new();
    if (!mm) {
        file_put(f);
        return -LX_ENOMEM;
    }
    struct image main = {0}, interp = {0};
    struct cpu_ctx ctx = {0};

    ret = load_image(mm, f, PIE_BASE, &main);
    file_put(f);
    if (ret == 0 && main.interp[0]) {
        ret = file_open(t, main.interp, NULL, &fi);
        if (ret == 0) {
            ret = load_image(mm, fi, 0, &interp);
            file_put(fi);
        }
    }
    if (ret == 0) {
        mm->brk_start = mm->brk = main.end;
        mm_map(mm, STACK_TOP - STACK_SIZE, STACK_SIZE, LX_PROT_READ | LX_PROT_WRITE,
               LX_MAP_PRIVATE | LX_MAP_ANONYMOUS | LX_MAP_FIXED, NULL, 0);
        vdso_map(mm);
        ret = build_stack(mm, argv, envp, &main, &interp, path, &ctx.sp);
    }
    if (ret < 0) {
        mm_put(mm);
        return ret;
    }
    /* all other registers start as 0 */
    ctx.pc = main.interp[0] ? interp.entry : main.entry;
    DBG("exec %s: entry=%llx sp=%llx interp=%s\n", exe, ctx.pc, ctx.sp, main.interp);

    /* ---- point of no return ---- */

    kill_other_threads(t);
    if (p->nthreads > 1) {
        /* didn't get rid of them because the whole process is being killed */
        mm_put(mm);
        return -LX_EAGAIN;
    }

    struct mm *old = p->mm;
    p->mm = mm;
    mm_put(old);
    vcpu_set_mm(t);
    tlb_flush();
    vfork_done(p);      /* if we were vforked, the parent can have its mm back */

    for (int fd = 0; fd < NFD; fd++) {
        if (p->fd[fd] && p->cloexec[fd]) {
            file_put(p->fd[fd]);
            p->fd[fd] = NULL;
        }
    }
    signal_exec_reset(t);
    t->clear_child_tid = 0;
    strcpy(p->exe, exe);
    ctx_load(t, &ctx);
    return 0;
}

int do_exec(struct task *t, const char *path, char **argv, char **envp)
{
    return exec_at_depth(t, path, argv, envp, 0);
}

/* limits for argv/envp, picked more or less at random */
#define MAX_ARG_STRINGS 8192
#define MAX_ARG_STRLEN  (128 * 1024)

/* copy a NULL terminated char *[] out of the guest. caller frees with strv_free */
static char **strv_from_guest(struct mm *mm, uint64_t uptr)
{
    char **v = calloc(MAX_ARG_STRINGS + 1, sizeof(char *));
    char *buf = malloc(MAX_ARG_STRLEN);
    int i;

    for (i = 0; uptr != 0; i++) {
        uint64_t s;
        if (i == MAX_ARG_STRINGS)
            goto fail;
        if (copy_from_guest(mm, &s, uptr + 8 * i, 8) < 0)
            goto fail;
        if (s == 0)
            break;
        if (str_from_guest(mm, buf, s, MAX_ARG_STRLEN) < 0)
            goto fail;
        v[i] = strdup(buf);
    }
    free(buf);
    return v;

fail:
    for (int j = 0; j < i; j++)
        free(v[j]);
    free(v);
    free(buf);
    return NULL;
}

static void strv_free(char **v)
{
    if (!v)
        return;
    for (int i = 0; v[i]; i++)
        free(v[i]);
    free(v);
}

SYSCALL(execve)
{
    struct mm *mm = t->p->mm;
    char path[LX_PATH_MAX];
    int ret;

    ret = str_from_guest(mm, path, a[0], sizeof(path));
    if (ret < 0)
        return ret;

    /* copy argv/envp to host memory first, easier than reading them from the old mm later */
    char **argv = strv_from_guest(mm, a[1]);
    char **envp = strv_from_guest(mm, a[2]);
    if (argv && envp)
        ret = do_exec(t, path, argv, envp);
    else
        ret = -LX_EFAULT;
    strv_free(argv);
    strv_free(envp);
    return ret;
}
