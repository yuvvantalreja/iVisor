/*
 * vdso.c - find the vdso like libc would, call it, compare with the syscall
 */
#include "lib.h"

#define AT_SYSINFO_EHDR 33
#define PT_DYNAMIC      2
#define DT_HASH         4
#define DT_STRTAB       5
#define DT_SYMTAB       6

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

/* just enough ELF */
typedef struct {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Phdr;

typedef struct {
    int64_t d_tag;
    uint64_t d_val;
} Dyn;

typedef struct {
    uint32_t st_name;
    unsigned char st_info, st_other;
    uint16_t st_shndx;
    uint64_t st_value, st_size;
} Sym;

typedef int (*gettime_fn)(int, struct timespec *);

/*
 * phdrs -> PT_DYNAMIC -> symtab/strtab. The symbol count comes from the
 * sysv hash table (nchain). Linear search, we don't bother with the hash
 * itself or with symbol versions.
 */
static void *vdso_sym(char *base, const char *name)
{
    Ehdr *eh = (Ehdr *)base;
    Phdr *ph = (Phdr *)(base + eh->e_phoff);
    Dyn *dyn = NULL;
    Sym *symtab = NULL;
    char *strtab = NULL;
    uint32_t *hash = NULL;

    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC)
            dyn = (Dyn *)(base + ph[i].p_vaddr);
    }
    if (!dyn)
        return NULL;
    for (; dyn->d_tag != 0; dyn++) {
        if (dyn->d_tag == DT_HASH)
            hash = (uint32_t *)(base + dyn->d_val);
        else if (dyn->d_tag == DT_STRTAB)
            strtab = base + dyn->d_val;
        else if (dyn->d_tag == DT_SYMTAB)
            symtab = (Sym *)(base + dyn->d_val);
    }
    if (!hash || !strtab || !symtab)
        return NULL;

    uint32_t nsyms = hash[1];
    for (uint32_t i = 0; i < nsyms; i++) {
        if (strcmp(strtab + symtab[i].st_name, name) == 0)
            return base + symtab[i].st_value;
    }
    return NULL;
}

static long to_ns(struct timespec *ts)
{
    return ts->tv_sec * 1000000000 + ts->tv_nsec;
}

#define N 200000

int main(int argc, char **argv, char **envp)
{
    char *base = NULL;

    for (unsigned long *av = auxv; av[0] != 0; av += 2) {
        if (av[0] == AT_SYSINFO_EHDR)
            base = (char *)av[1];
    }
    CHECK(base != NULL);
    CHECK(base[0] == 0x7f && base[1] == 'E' && base[2] == 'L' && base[3] == 'F');

    gettime_fn vdso_gettime = vdso_sym(base, "__kernel_clock_gettime");
    CHECK(vdso_gettime != NULL);
    printf("vDSO mapped at %p, __kernel_clock_gettime at %p\n", base, vdso_gettime);

    /*
     * vdso and syscall have to agree. Take vdso, syscall, vdso and check
     * that the three timestamps are in order (and not far apart).
     */
    for (int clock = CLOCK_REALTIME; clock <= CLOCK_MONOTONIC; clock++) {
        struct timespec t1, t2, t3;
        CHECK(vdso_gettime(clock, &t1) == 0);
        CHECK(sys(SYS_clock_gettime, clock, &t2) == 0);
        CHECK(vdso_gettime(clock, &t3) == 0);
        CHECK(to_ns(&t1) <= to_ns(&t2));
        CHECK(to_ns(&t2) <= to_ns(&t3));
        CHECK(to_ns(&t3) - to_ns(&t1) < 50000000);     /* 50ms, very generous */
    }

    /* how much faster is it */
    struct timespec start, mid, end, tmp;
    vdso_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < N; i++)
        vdso_gettime(CLOCK_MONOTONIC, &tmp);
    vdso_gettime(CLOCK_MONOTONIC, &mid);
    for (int i = 0; i < N; i++)
        sys(SYS_clock_gettime, CLOCK_MONOTONIC, &tmp);
    vdso_gettime(CLOCK_MONOTONIC, &end);

    long vdso_ns = (to_ns(&mid) - to_ns(&start)) / N;
    long trap_ns = (to_ns(&end) - to_ns(&mid)) / N;
    printf("clock_gettime: %ld ns via the vDSO, %ld ns via a real syscall\n", vdso_ns, trap_ns);
    CHECK(vdso_ns * 4 < trap_ns);   /* if not, the "vdso" is probably trapping */
    return 0;
}
