CC      = clang
CFLAGS  = -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter

SRCS    = $(wildcard src/*.c)
OBJS    = $(SRCS:src/%.c=build/%.o)
HDRS    = src/ivisor.h src/linux.h src/vdso_blob.h

# Test programs are linux binaries. Apple's ld can't write ELF, so these
# need lld (brew install lld). They don't use any libc, see guests/lib.h.
GUEST_CC     = clang --target=aarch64-linux-gnu -fuse-ld=lld
GUEST_CFLAGS = -O2 -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall
GUESTS       = $(patsubst guests/%.c,build/guests/%,$(wildcard guests/*.c))

all: ivisor guests

# The binary has to be signed with the hypervisor entitlement, otherwise
# hv_vm_create() just returns HV_DENIED. Ad-hoc signing (-s -) is enough.
ivisor: $(OBJS) entitlements.plist
	$(CC) -o $@ $(OBJS) -framework Hypervisor
	codesign -s - --entitlements entitlements.plist -f $@

build/%.o: src/%.c $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -c -o $@ $<

guests: $(GUESTS)

build/guests/%: guests/%.c guests/lib.h
	@mkdir -p build/guests
	$(GUEST_CC) $(GUEST_CFLAGS) -o $@ $<

# only needed after changing vdso/vdso.c (src/vdso_blob.h is checked in)
vdso:
	./vdso/build.sh

test: all
	./tests/run.sh

clean:
	rm -rf build ivisor

.PHONY: all guests vdso test clean
