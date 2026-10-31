/* mem.c - mmap/munmap/mprotect/brk, demand paging, SIGSEGV */
#include "lib.h"

#define PAGE 4096

static volatile int nfaults;
static char *ro_page;

/*
 * Called for the write to the read-only page below. Makes the page
 * writable again and returns, the kernel then reruns the faulting store.
 * info is a siginfo_t, si_addr is at offset 16.
 */
static void segv_handler(int sig, void **info, void *uc)
{
    CHECK(sig == SIGSEGV);
    CHECK(info[2] == ro_page + 123);
    nfaults++;
    CHECK(sys(SYS_mprotect, ro_page, PAGE, PROT_READ | PROT_WRITE) == 0);
}

int main(int argc, char **argv, char **envp)
{
    /*
     * 1. demand paging. Map 64G (way more than the VM has) and touch a
     * few pages. Must work because untouched pages don't use memory.
     */
    size_t len = 64ul << 30;
    char *p = (char *)sys(SYS_mmap, 0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK((long)p > 0);
    for (size_t off = 0; off < len; off += len / 16) {
        CHECK(p[off] == 0);     /* new anonymous memory is zero */
        p[off] = 42;
    }
    CHECK(p[len / 2] == 42);
    CHECK(sys(SYS_munmap, p, len) == 0);
    printf("demand paging: touched 16 pages of a 64 GiB mapping\n");

    /*
     * 2. page size is 4k, not the host's 16k: 4 pages next to each other
     * (= one host page), only the second one read-only.
     */
    char *q = (char *)sys(SYS_mmap, 0, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK((long)q > 0);
    for (int i = 0; i < 4; i++)
        q[i * PAGE] = 7;
    ro_page = q + PAGE;
    CHECK(sys(SYS_mprotect, ro_page, PAGE, PROT_READ) == 0);
    q[0] = 8;                   /* neighbours still writable */
    q[2 * PAGE] = 8;
    CHECK(ro_page[0] == 7);     /* and it is still readable */

    /* 3. writing to it gives SIGSEGV, the handler fixes it up */
    struct sigaction sa = { .handler = segv_handler, .flags = SA_SIGINFO };
    CHECK(sys(SYS_rt_sigaction, SIGSEGV, &sa, 0, 8) == 0);
    ro_page[123] = 9;
    CHECK(nfaults == 1);
    CHECK(ro_page[123] == 9);
    printf("4 KiB protection + SIGSEGV handler: ok\n");

    /* 4. munmap + map again at the same address must give a new zero page (TLB flush!) */
    CHECK(sys(SYS_munmap, q, PAGE) == 0);
    char *r = (char *)sys(SYS_mmap, q, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(r == q);
    CHECK(q[0] == 0);

    /* 5. brk */
    char *brk0 = (char *)sys(SYS_brk, 0);
    CHECK((char *)sys(SYS_brk, brk0 + 100000) == brk0 + 100000);
    brk0[99999] = 1;
    CHECK((char *)sys(SYS_brk, brk0) == brk0);
    printf("brk: ok\n");
    return 0;
}
