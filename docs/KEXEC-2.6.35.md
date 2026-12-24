# Research notes: kexec on Linux 2.6.35.14 (i686, CE4100)

What we know, what we assume, what we need to verify on the live box.

## Primary source

Linux 2.6.35.14 source: `https://cdn.kernel.org/pub/linux/kernel/v2.6/linux-2.6.35.14.tar.xz`

Key files:
- `kernel/kexec.c`                       — `sys_kexec_load()` entry point
- `arch/x86/kernel/machine_kexec_32.c`   — x86_32 machine_kexec backend
- `arch/x86/kernel/relocate_kernel_32.S` — the "trampoline" that copies
                                            segments to final phys addresses
                                            and jumps to `entry`
- `arch/x86/include/asm/kexec.h`         — arch limits (max segments, etc.)

## sys_kexec_load signature (2.6.35)

```c
asmlinkage long sys_kexec_load(unsigned long entry,
                               unsigned long nr_segments,
                               struct kexec_segment __user *segments,
                               unsigned long flags);

struct kexec_segment {
    const void __user *buf;
    size_t bufsz;
    const void *mem;
    size_t memsz;
};
```

Syscall numbers (i386): `__NR_kexec_load = 283` (unchanged since 2.6.13).

## Flags

From `include/linux/kexec.h`:

```c
#define KEXEC_ON_CRASH         0x00000001
#define KEXEC_PRESERVE_CONTEXT 0x00000002
#define KEXEC_ARCH_MASK        0xffff0000
#define KEXEC_ARCH_DEFAULT  (0 << 16)
#define KEXEC_ARCH_386      (3 << 16)   /* i386 */
#define KEXEC_ARCH_X86_64  (62 << 16)
```

We pass `KEXEC_ARCH_386`. `KEXEC_ARCH_DEFAULT` also works on an i386 kernel
but is explicit-is-better.

## Segment constraints

- `KEXEC_SEGMENT_MAX = 16` (2.6.35 arch/x86). We use 4.
- Each segment: `mem` must be page-aligned, `memsz` page-aligned, `bufsz <=
  memsz`. Our Makefile and loader round all `memsz` up to the next 0x1000.
- Segments must not overlap each other **and must not clobber the kernel
  currently running**. On x86_32 the running 2.6.35 kernel lives at
  `0xC0000000` virtual / `0x00100000` physical and up — we are *writing*
  into physical `0x100000` (for the target kernel) but that's OK because
  the running kernel's pages are *source* for relocate_kernel, which copies
  everything to a staging area first, reboots, then does the final copy.

That staging step is what makes "kexec yourself from a kernel whose own
code lives at the same phys addr" safe. It's also why `/proc/iomem` holes
matter: the kernel reserves pages for the staging copy out of normal RAM.
On a 1 GB CE4100 this hasn't been a problem in practice.

## x86 boot protocol - what the TARGET kernel expects

Reference: `Documentation/x86/boot.txt` in any post-2.6 tree.

- **32-bit entry (`startup_32`)** is at offset 0 of the "kernel32" blob
  (everything in the bzImage past `(setup_sects+1)*512`).
- On entry:
  - CPU in flat 32-bit PM, A20 on, paging off, interrupts off.
  - `%esi` = linear address of `boot_params`.
  - `%ebp`, `%edi`, `%ebx` zeroed.
  - `%eflags`: `DF=0`, `IF=0`.
- `boot_params` layout: 4 KB struct. Offsets we care about are inside the
  embedded `setup_header` at `0x1F1`:
  - `0x202` `"HdrS"` magic
  - `0x206` boot protocol version (u16)
  - `0x210` type_of_loader (u8) — we set `0xFF`
  - `0x228` cmd_line_ptr (u32, absolute phys)
  - `0x218` ramdisk_image (u32)
  - `0x21C` ramdisk_size  (u32)
  - `0x22C` initrd_addr_max (u32) — **we read this from the target's own
    bzImage** to place initrd correctly.

This is why parsing the target bzImage (rather than our own baked-in
assumptions) matters: a kernel built with `CONFIG_RELOCATABLE=y` and large
`pref_address` would have us relocate differently; a kernel with a smaller
`initrd_addr_max` would require placing initrd lower.

## Purgatory - why we don't use one from kexec-tools

kexec-tools ships a "purgatory" ELF that (on x86) does SHA256 verification
of each segment post-copy, then sets up the boot-protocol register state
and jumps to kernel. We don't verify (we're warm-booting from RAM, nothing
got corrupted on the wire), and we don't need relocation. Our 18-byte
purgatory stub:

```
cld
mov  $BOOT_PARAMS_PHYS, %esi
mov  $KERNEL32_PHYS,    %eax
xor  %ebp, %ebp
xor  %ebx, %ebx
jmp  *%eax
```

…is sufficient to satisfy the boot protocol. Interrupts are already off
when `relocate_kernel_32.S` hands control to `entry`, so no explicit `cli`.

Open question: does 2.6.35's `relocate_kernel_32.S` clear `%cr0.PG` before
jumping to `entry`? Reading the 2.6.35 source should confirm this.

## Open questions to verify on the live box

Everything below needs `cat` / `grep` / `/proc` queries from the already-
rooted shell. Ask the parent session to run them and paste the output.

### 1. Is `CONFIG_KEXEC=y` in the stock Revue kernel?

```sh
# Three independent checks:

# (a) kallsyms has kexec_load symbols:
grep -cE '^[0-9a-f]+ [TtWw] (sys_)?kexec_load' /proc/kallsyms

# (b) kexec_load syscall returns something other than ENOSYS when called
#     with obviously-bad args (we expect EINVAL/EPERM, NOT ENOSYS):
cat > /tmp/kexec-probe.c <<'EOF'
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <errno.h>
int main(void){
    long r = syscall(283, 0, 0, 0, 3<<16);
    printf("r=%ld errno=%d\n", r, errno);
    return 0;
}
EOF
# ...build and push separately

# (c) /proc/config.gz exists on some builds:
zcat /proc/config.gz 2>/dev/null | grep -i kexec
cat /proc/config 2>/dev/null | grep -i kexec
ls /proc/sys/kernel | grep -i kexec     # kexec_load_disabled on newer, absent on 2.6.35
```

Expected: `(a)` returns `>0`, `(b)` returns `errno=22` (EINVAL) not `38`
(ENOSYS). If both fail → the stock kernel was built without CONFIG_KEXEC
and this entire approach is dead; the ramboot.ko fix in the parallel
session is the only path forward.

### 2. E820 / iomem layout

```sh
cat /proc/iomem
cat /proc/meminfo | head -5
dmesg | grep -E 'e820|BIOS-provided|Memory:' | head -20
```

We want to confirm:
- `0x00080000..0x0009FFFF` is "System RAM" (for our purgatory + boot_params)
- `0x00100000..0x08FFFFFF` (at least) is "System RAM" (for kernel32 + initrd)
- No reserved/ACPI region is overlapping our planned segments

### 3. Is the vDSO SYSENTER thing still a problem here?

Not really — this binary uses `syscall()` which on static glibc goes through
`int 0x80` for small-numbered calls, bypassing vDSO. The nandpwn-era
SYSENTER bug (musl via vDSO corruption post-DMA) doesn't apply because by
the time we run, we're a clean shell exec after the exploit, not inside
the exploit process. Quick check: `cat /proc/self/maps | grep vdso` — if
`[vdso]` maps, the kernel still supports it, but we don't care.

### 4. kexec-tools behavior on 2.6.35 as a sanity reference

The stock `kexec-tools` 2.0.0 (contemporary with 2.6.35) is the reference
for what 2.6.35 accepts. Its `kexec-x86.c` and `x86-linux-setup.c` are
what we're reimplementing in-process. If anything surprises us,
**read those** rather than guessing.

## TODO

- [ ] Add `-u` flag to unload a staged image (`sys_kexec_load(NULL, 0,
      NULL, flags)` with `nr_segments=0`).
- [ ] Add `-v` to just parse bzImage and dump the planned segment table
      without actually calling the syscall (safe dry run on the box).
- [ ] Figure out whether the CE4100 needs any platform-specific boot_params
      fields (ACPI pointer? e820 copy?) — the running kernel's own
      `boot_params` can be read from `/sys/kernel/boot_params/data`
      (2.6.32+ if `CONFIG_DEBUG_BOOT_PARAMS=y`, not guaranteed).
- [ ] Test path: build a trivial "hello world" bzImage with just serial
      printk and no init, kexec it, confirm serial output. That's the
      smallest possible end-to-end validation.
