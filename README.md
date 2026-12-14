# iVisor-proto

A gVisor-style user-space kernel that runs unmodified Linux arm64 binaries on Apple silicon, with no
guest kernel. The program uses Apple's Hypervisor.framework to trap every syscall 
through an EL1 trampoline to the host which are then serviced in user space. 


```
$ make && scripts/fetch-rootfs.sh        # build; download a 4 MB Alpine Linux root
$ ./ivisor -r rootfs /bin/sh             # an interactive Linux shell
/ # uname -sm
Linux aarch64
/ # echo hello | tr a-z A-Z
HELLO
```

## Building and running

Requirements: an Apple silicon Mac, the Xcode command line tools, and `ld.lld`
(`brew install lld`) to link the Linux test programs.

```sh
make                      # builds ./ivisor (signed) and the test guests in build/guests/
make test                 # runs the test suite
scripts/fetch-rootfs.sh   # optional: Alpine mini root filesystem into ./rootfs

./ivisor build/guests/hello a b c        # a static Linux binary, straight from the host
./ivisor -r rootfs /bin/sh -c 'ls /'     # dynamically linked programs need a root filesystem
./ivisor -t build/guests/fork            # -t: trace every system call
```

`ivisor [-r rootfs] [-m megabytes] [-e VAR=value] [-t] program [args...]`


## How it works


### 1. Trapping

The guest program runs at EL0 of a virtual CPU. When it executes
`svc #0`, the CPU does what it always does, it switches to EL1
and jumps to the exception vector. 
```

The CPU saved the user pc and flags in `ELR_EL1` when it handles the 
exception, and `eret` restores them. 


### 2. Memory: 4 KiB pages on a 16 KiB host

There are two translation stages. Stage 2 (guest-physical to host memory) is
what Hypervisor.framework gives us, in 16 KiB pages, we map one block of RAM
read/write/execute once and never touch it again. Stage 1 (guest-virtual to
guest-physical) belongs to the guest, so we build those page tables, as
ordinary data inside guest RAM, with a 4 KiB pages. 

- The upper half of the address space maps the one kernel page and
  is shared by all vCPUs. The lower half  is the current process.
- Guest RAM is handed out as 4 KiB **frames**
- Each process's translations are tagged with an **ASID**, because all vCPUs
  share one VM and therefore one TLB namespace.
- The host cannot flush the guest's TLB from outside. After unmapping or
  write-protecting pages it runs a **stub** that lives in the gues

### 3. Demand paging

`mmap` doesn't allocate anything on boot. What it deoes, is it simply it records a VMA ("this range should look like
this"). The first touch of each page faults `mm_fault` finds the VMA,
allocates a frame, fills it with zeros or with a page of the backing file,
installs the page-table entry, and the instruction is re-executed. Loading a
program is the same thing — an ELF segment is a file-backed VMA — so a 100 MB
binary starts instantly and only reads the pages it runs. When the kernel
itself needs guest memory (`copy_to_guest`), it walks the same tables in
software and takes the same faults.

### 4. Programs: ELF, dynamic linking, the stack

`do_exec` builds a complete new address space the program's segments, a
stack . For a dynamically linked program, wemap the *interpreter* named in the file (`ld.so`) as well and start there. The
initial stack carries `argc`, `argv`, `envp` and the **auxiliary vector**,
through which `ld.so` learns where the real program is. It then loads the shared libraries itself simply with `openat` and
`mmap` syscalls.

### 5. Threads and processes

One guest thread is one host pthread with its own vCPU, looping in
`task_main. We run guest code, handle the trap, and then repeat. Guest threads run truly
in parallel. A single kernel lock serializes the time they spend in here. (Yes, this is not a great design choice!)

- `clone(CLONE_THREAD)` adds a task to the process `fork` creates a process
  with a **copy** of the address space. `vfork` lends its address space to the Child until it calls `execve`
- Every blocking syscall sleeps in one place, `task_block`: a host `poll()` on
  the fds it wants plus the task's own *wake pipe*. Waking a task — for a
  futex, a child's exit, a signal  is writing a byte to that pipe.


