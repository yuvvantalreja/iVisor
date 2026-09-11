/*
 * Linker script for the vdso, based on arch/arm64/kernel/vdso/vdso.lds.S
 *
 * Everything goes into one r-x PT_LOAD starting at 0. The data page is
 * mapped one page *below* the image, so _vdso_data = base - 0x1000. Since
 * that's a fixed distance from the code it is reached pc-relative and the
 * .so needs no relocations at all (check with readelf -r).
 */
OUTPUT_FORMAT("elf64-littleaarch64")

PHDRS {
    text    PT_LOAD    FLAGS(5) FILEHDR PHDRS;      /* r-x */
    dynamic PT_DYNAMIC FLAGS(4);
}

/* glibc and musl look the symbols up with exactly this version */
VERSION {
    LINUX_2.6.39 {
        global:
            __kernel_clock_gettime;
            __kernel_gettimeofday;
            __kernel_clock_getres;
            __kernel_rt_sigreturn;
        local: *;
    };
}

SECTIONS {
    PROVIDE(_vdso_data = . - 0x1000);
    . = SIZEOF_HEADERS;

    /* musl only understands the sysv .hash, so build with --hash-style=both */
    .hash           : { *(.hash) }              :text
    .gnu.hash       : { *(.gnu.hash) }
    .dynsym         : { *(.dynsym) }
    .dynstr         : { *(.dynstr) }
    .gnu.version    : { *(.gnu.version) }
    .gnu.version_d  : { *(.gnu.version_d) }
    .dynamic        : { *(.dynamic) }           :text :dynamic
    .rodata         : { *(.rodata*) }           :text
    . = ALIGN(16);
    .text           : { *(.text*) }             :text

    /DISCARD/       : { *(.note*) *(.comment) *(.eh_frame*) *(.data*) *(.bss*) *(.got*) }
}
