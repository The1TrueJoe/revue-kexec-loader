CC      ?= gcc
CFLAGS  ?= -m32 -static -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu99
LDFLAGS ?= -m32 -static

all: revue-kexec kexec-probe

revue-kexec: src/revue-kexec.c
	$(CC) $(CFLAGS) -o $@ src/revue-kexec.c $(LDFLAGS)

kexec-probe: src/kexec-probe.c
	$(CC) $(CFLAGS) -o $@ src/kexec-probe.c $(LDFLAGS)

# Verify the output is a static i686 ELF - we run on the Revue's 2.6.35 kernel
# with Android bionic userspace, so dynamic linking against glibc would miss
# /lib/ld-linux.so.2. Static is non-negotiable.
check: revue-kexec kexec-probe
	@for bin in revue-kexec kexec-probe; do \
	  file $$bin | tee /dev/stderr | grep -Eq 'ELF 32-bit.*Intel (80386|i386).*statically linked' || exit 1; \
	  test "$$(stat -c%s $$bin)" -lt 2000000 \
		  && echo "$$bin size OK ($$(stat -c%s $$bin) B)" \
		  || (echo "$$bin too big"; exit 1); \
	done

clean:
	rm -f revue-kexec kexec-probe

.PHONY: all check clean
