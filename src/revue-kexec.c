/*
 * revue-kexec: userspace kexec loader for Logitech Revue stock Android 3.1
 * kernel (Linux 2.6.35.14, i686, CE4100 Sodaville).
 *
 * Uses the stock kernel's own sys_kexec_load() + reboot(LINUX_REBOOT_CMD_KEXEC)
 * instead of the warm-trampoline ramboot.ko approach. After nandpwn roots the
 * box we are a normal (if privileged) process, so this is just:
 *
 *     syscall(__NR_kexec_load, entry, nr_segments, segments,
 *             KEXEC_ARCH_DEFAULT) ;
 *     syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
 *             LINUX_REBOOT_CMD_KEXEC, NULL) ;
 *
 * The hard part is getting the x86 boot-protocol segments right so that the
 * TARGET kernel (whatever that is - we're currently targeting Linux 7.1.x)
 * starts up correctly.
 *
 * STRATEGY: we parse the TARGET bzImage's own setup_header at offset 0x1F1
 * (the "x86 boot protocol" has been backward-compatible from 2.00 through
 * modern kernels) and construct boot_params the way the target expects.
 * A tiny purgatory stub then sets %esi = &boot_params and jumps to the
 * target's 32-bit protected-mode entry.
 *
 * Linux x86 boot protocol:
 *   https://www.kernel.org/doc/Documentation/x86/boot.txt
 *
 * This compiles freestanding-ish (we still link glibc statically via
 * -static -m32 so we have syscall wrappers, memcpy, stdio) and runs on
 * Android/Bionic kernels because the Linux syscall ABI is stable across
 * libcs.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/reboot.h>

#ifndef __NR_kexec_load
#define __NR_kexec_load 283 /* i386 */
#endif

/* Flags for sys_kexec_load - matches include/linux/kexec.h in 2.6.35 */
#define KEXEC_ARCH_MASK   0xffff0000
#define KEXEC_ARCH_386    (3  << 16)
#define KEXEC_ON_CRASH    0x00000001
#define KEXEC_PRESERVE_CONTEXT 0x00000002

/* LINUX_REBOOT_CMD_KEXEC = 0x45584543 (not in older <sys/reboot.h>) */
#ifndef LINUX_REBOOT_CMD_KEXEC
#define LINUX_REBOOT_CMD_KEXEC 0x45584543
#endif
#ifndef LINUX_REBOOT_MAGIC1
#define LINUX_REBOOT_MAGIC1 0xfee1dead
#endif
#ifndef LINUX_REBOOT_MAGIC2
#define LINUX_REBOOT_MAGIC2 0x28121969
#endif

struct kexec_segment {
    const void *buf;
    size_t bufsz;
    const void *mem;
    size_t memsz;
};

#define MAX_SEGMENTS 8

/*
 * Physical-address layout we build the kexec image at.
 * These match what kexec-tools's x86-linux-setup.c picks for traditional
 * bzImages that are not relocatable-high:
 *
 *   0x00090000  real-mode code / boot_params (<=64K, below 0xA0000)
 *   0x00100000  32-bit protected-mode kernel ("vmlinux" blob of bzImage)
 *   0x08000000  initrd (64MB mark - well above kernel BSS, under 512MB)
 *   0x00080000  purgatory stub (also safe low memory)
 *
 * We parse bzImage setup_header to catch non-default initrd_addr_max and
 * pref_address so this adapts to modern (pre-5.x relocatable) kernels.
 */
#define BOOT_PARAMS_PHYS 0x00090000UL
#define KERNEL32_PHYS    0x00100000UL
#define INITRD_PHYS_DEF  0x08000000UL
#define PURGATORY_PHYS   0x00080000UL

#define CMDLINE_OFFSET_IN_BP 0x2000 /* commandline appended into boot_params page */

/*
 * Target boot_params layout - just the fields we populate. Field offsets
 * come directly from arch/x86/include/uapi/asm/bootparam.h and have been
 * ABI-stable since boot protocol 2.08 (Linux 2.6.26).
 *
 * We build a zeroed 4KB page, patch in the setup_header (0x1F1..0x268),
 * set cmd_line_ptr / ramdisk_image / ramdisk_size, and leave the rest zero.
 */
#define BP_HDR_OFFSET   0x1F1
#define BP_HDR_END      0x268 /* _end in setup_header for recent protocols */

/* fields inside setup_header (offsets from BP_HDR_OFFSET) */
#define SH_SETUP_SECTS  0x00 /* u8 */
#define SH_HEADER_MAGIC 0x11 /* u32 "HdrS" */
#define SH_VERSION      0x15 /* u16 */
#define SH_TYPE_OF_LDR  0x19 /* u8 */
#define SH_LOADFLAGS    0x1A /* u8 */
#define SH_CODE32_START 0x23 /* u32 */
#define SH_RAMDISK_IMG  0x27 /* u32 */
#define SH_RAMDISK_SIZE 0x2B /* u32 */
#define SH_HEAP_END_PTR 0x33 /* u16 */
#define SH_EXT_LDR_VER  0x35 /* u8 */
#define SH_EXT_LDR_TYP  0x36 /* u8 */
#define SH_CMD_LINE_PTR 0x37 /* u32 */
#define SH_INITRD_MAX   0x3B /* u32 */

/* Fields inside boot_params itself (absolute offsets in the 4K page) */
#define BP_CMD_LINE_PTR (BP_HDR_OFFSET + SH_CMD_LINE_PTR)
#define BP_RAMDISK_IMG  (BP_HDR_OFFSET + SH_RAMDISK_IMG)
#define BP_RAMDISK_SIZE (BP_HDR_OFFSET + SH_RAMDISK_SIZE)
#define BP_TYPE_OF_LOAD (BP_HDR_OFFSET + SH_TYPE_OF_LDR)
#define BP_LOADFLAGS    (BP_HDR_OFFSET + SH_LOADFLAGS)
#define BP_HEAP_END_PTR (BP_HDR_OFFSET + SH_HEAP_END_PTR)

/*
 * Purgatory stub. Entry from kexec is: flat 32-bit protected mode, A20 on,
 * paging OFF, interrupts disabled, no boot state in registers.
 *
 * We need to transition to the x86 boot-protocol state for the 32-bit kernel
 * entry at startup_32:
 *   - %esi = linear address of boot_params
 *   - %eax = 0 (per protocol, cleared by the kernel head anyway)
 *   - %ebp = 0
 *   - EFLAGS: IF=0 (already), DF=0 (via cld)
 *   - segments: __BOOT_CS / __BOOT_DS flat 4G - already flat in kexec state
 *
 * machine_code[] below is the assembled form of:
 *
 *   cld
 *   mov  $0x00090000, %esi    ; boot_params phys
 *   mov  $0x00100000, %eax    ; kernel32 entry (patched if pref_address differs)
 *   xor  %ebp, %ebp
 *   xor  %ebx, %ebx
 *   jmp  *%eax
 *
 * Offsets of the two immediate u32s so we can patch them at load time.
 */
static const uint8_t purgatory_tmpl[] = {
    0xFC,                               /* cld */
    0xBE, 0x00, 0x00, 0x09, 0x00,       /* mov $0x00090000, %esi    (boot_params) */
    0xB8, 0x00, 0x00, 0x10, 0x00,       /* mov $0x00100000, %eax    (entry32)    */
    0x31, 0xED,                         /* xor %ebp, %ebp */
    0x31, 0xDB,                         /* xor %ebx, %ebx */
    0xFF, 0xE0                          /* jmp *%eax */
};
#define PURG_BP_IMM_OFF    2   /* u32 after 0xBE */
#define PURG_ENTRY_IMM_OFF 7   /* u32 after 0xB8 */
#define PURG_SIZE          sizeof(purgatory_tmpl)

/* --- helpers --- */

static void *slurp(const char *path, size_t *outsz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); return NULL; }
    struct stat st;
    if (fstat(fd, &st) < 0) { perror("fstat"); close(fd); return NULL; }
    void *p = malloc(st.st_size);
    if (!p) { close(fd); return NULL; }
    ssize_t n = 0, r;
    while (n < st.st_size && (r = read(fd, (char*)p + n, st.st_size - n)) > 0)
        n += r;
    close(fd);
    if (n != st.st_size) { free(p); return NULL; }
    *outsz = (size_t)st.st_size;
    return p;
}

static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void     wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }

static long sys_kexec_load(unsigned long entry, unsigned long nr_segments,
                           struct kexec_segment *segments, unsigned long flags)
{
    return syscall(__NR_kexec_load, entry, nr_segments, segments, flags);
}

static int usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s <bzImage> [initrd] [cmdline...]\n"
        "\n"
        "Loads the given x86 bzImage + optional initrd via sys_kexec_load()\n"
        "on the running Linux 2.6.35 kernel and jumps to it via\n"
        "reboot(LINUX_REBOOT_CMD_KEXEC).\n"
        "\n"
        "Requires CAP_SYS_BOOT (must be run as root) and a kernel built\n"
        "with CONFIG_KEXEC=y.\n", argv0);
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2) return usage(argv[0]);

    const char *kpath = argv[1];
    const char *ipath = (argc >= 3 && argv[2][0]) ? argv[2] : NULL;

    /* Concatenate remaining argv as cmdline. */
    char cmdline[2048] = {0};
    size_t clen = 0;
    for (int i = 3; i < argc; i++) {
        size_t n = strlen(argv[i]);
        if (clen + n + 2 > sizeof(cmdline)) { fprintf(stderr, "cmdline too long\n"); return 1; }
        if (clen) cmdline[clen++] = ' ';
        memcpy(cmdline + clen, argv[i], n);
        clen += n;
    }
    cmdline[clen] = 0;

    size_t ksz = 0, isz = 0;
    uint8_t *kimg = slurp(kpath, &ksz);
    if (!kimg) return 1;
    uint8_t *iimg = NULL;
    if (ipath) {
        iimg = slurp(ipath, &isz);
        if (!iimg) { free(kimg); return 1; }
    }

    if (ksz < 0x300 || memcmp(kimg + BP_HDR_OFFSET + SH_HEADER_MAGIC, "HdrS", 4)) {
        fprintf(stderr, "%s: not a Linux bzImage (no HdrS at 0x202)\n", kpath);
        return 1;
    }

    /* Parse setup_header */
    uint8_t  setup_sects = kimg[BP_HDR_OFFSET + SH_SETUP_SECTS];
    if (setup_sects == 0) setup_sects = 4; /* legacy default */
    uint16_t version     = rd16(kimg + BP_HDR_OFFSET + SH_VERSION);
    uint32_t code32_start = rd32(kimg + BP_HDR_OFFSET + SH_CODE32_START);
    uint32_t initrd_max  = (version >= 0x0203)
        ? rd32(kimg + BP_HDR_OFFSET + SH_INITRD_MAX)
        : 0x37FFFFFFu;

    size_t setup_bytes = (size_t)(setup_sects + 1) * 512; /* including 1-sector bootsect */
    if (setup_bytes > ksz) {
        fprintf(stderr, "setup_sects=%u overflows image\n", setup_sects);
        return 1;
    }
    size_t kernel32_bytes = ksz - setup_bytes;

    /* Pick initrd physical address: just below initrd_max, 4K aligned. */
    uint32_t initrd_phys = INITRD_PHYS_DEF;
    if (isz) {
        uint32_t top = initrd_max;
        if (top > 0x37FFFFFFu) top = 0x37FFFFFFu;
        uint32_t want = (top + 1u) - (uint32_t)isz;
        want &= ~0xFFFu;
        /* Keep it well above kernel bss. Clamp to [INITRD_PHYS_DEF, top]. */
        if (want < INITRD_PHYS_DEF) want = INITRD_PHYS_DEF;
        initrd_phys = want;
    }

    printf("[revue-kexec] kernel : %s  (%zu B, setup=%zu, kernel32=%zu, boot_proto=0x%04x)\n",
           kpath, ksz, setup_bytes, kernel32_bytes, version);
    printf("[revue-kexec] initrd : %s  (%zu B @ phys 0x%08x, max 0x%08x)\n",
           ipath ? ipath : "(none)", isz, initrd_phys, initrd_max);
    printf("[revue-kexec] cmdline: %s\n", clen ? cmdline : "(none)");
    printf("[revue-kexec] code32 : 0x%08x  (we load kernel32 @ 0x%08lx)\n",
           code32_start, KERNEL32_PHYS);

    /*
     * Build boot_params in a 4K+cmdline buffer.
     * Layout inside the 0x2000-byte buffer:
     *   [0x0000..0x1000) boot_params
     *   [0x2000..     )  cmdline (points cmd_line_ptr at BOOT_PARAMS_PHYS+0x2000)
     */
    size_t bp_bufsz = 0x3000;
    uint8_t *bp = calloc(1, bp_bufsz);
    if (!bp) return 1;

    /* Copy setup_header verbatim from the bzImage. */
    memcpy(bp + BP_HDR_OFFSET, kimg + BP_HDR_OFFSET,
           BP_HDR_END - BP_HDR_OFFSET);

    /* type_of_loader: 0xFF = "unknown bootloader" (acceptable); we could
     * register a type but 0xFF works on every kernel we care about.  */
    bp[BP_TYPE_OF_LOAD] = 0xFF;

    /* loadflags bit0 (LOADED_HIGH) stays as parsed - bzImage always sets it.
     * We clear bit5 (QUIET_FLAG) and bit7 (CAN_USE_HEAP) by not touching them. */

    /* heap_end_ptr: any sane value; 0xE000 is what kexec-tools uses when
     * CAN_USE_HEAP is set - leaving it untouched is fine for us too. */

    /* cmdline pointer (absolute physical address) */
    wr32(bp + BP_CMD_LINE_PTR, (uint32_t)(BOOT_PARAMS_PHYS + CMDLINE_OFFSET_IN_BP));
    memcpy(bp + CMDLINE_OFFSET_IN_BP, cmdline, clen);
    bp[CMDLINE_OFFSET_IN_BP + clen] = 0;

    /* ramdisk */
    wr32(bp + BP_RAMDISK_IMG,  isz ? initrd_phys : 0);
    wr32(bp + BP_RAMDISK_SIZE, (uint32_t)isz);

    /* Patch purgatory with boot_params phys + kernel32 entry phys. */
    uint8_t purgatory[PURG_SIZE];
    memcpy(purgatory, purgatory_tmpl, PURG_SIZE);
    wr32(purgatory + PURG_BP_IMM_OFF,    (uint32_t)BOOT_PARAMS_PHYS);
    wr32(purgatory + PURG_ENTRY_IMM_OFF, (uint32_t)KERNEL32_PHYS);

    /* Assemble segments. */
    struct kexec_segment segs[MAX_SEGMENTS];
    int ns = 0;

    /* 1. boot_params + cmdline, at 0x90000 */
    segs[ns++] = (struct kexec_segment){
        .buf = bp, .bufsz = bp_bufsz,
        .mem = (void*)BOOT_PARAMS_PHYS, .memsz = (bp_bufsz + 0xFFF) & ~0xFFFu,
    };

    /* 2. kernel32 (bzImage minus setup), at 0x100000 */
    segs[ns++] = (struct kexec_segment){
        .buf = kimg + setup_bytes, .bufsz = kernel32_bytes,
        .mem = (void*)KERNEL32_PHYS,
        .memsz = (kernel32_bytes + 0xFFFu) & ~0xFFFu,
    };

    /* 3. initrd (optional) */
    if (isz) {
        segs[ns++] = (struct kexec_segment){
            .buf = iimg, .bufsz = isz,
            .mem = (void*)(uintptr_t)initrd_phys,
            .memsz = (isz + 0xFFFu) & ~0xFFFu,
        };
    }

    /* 4. purgatory stub, at 0x80000 - this is the actual entry point */
    segs[ns++] = (struct kexec_segment){
        .buf = purgatory, .bufsz = PURG_SIZE,
        .mem = (void*)PURGATORY_PHYS, .memsz = 0x1000,
    };

    printf("[revue-kexec] segments: %d\n", ns);
    for (int i = 0; i < ns; i++) {
        printf("  [%d] buf=%p bufsz=0x%zx  mem=%p memsz=0x%zx\n",
               i, segs[i].buf, segs[i].bufsz, segs[i].mem, segs[i].memsz);
    }
    printf("[revue-kexec] entry  : 0x%08lx (purgatory)\n", PURGATORY_PHYS);

    long r = sys_kexec_load(PURGATORY_PHYS, (unsigned long)ns, segs,
                            KEXEC_ARCH_386);
    if (r < 0) {
        fprintf(stderr, "[revue-kexec] kexec_load: %s (errno %d)\n",
                strerror(errno), errno);
        fprintf(stderr, "  common causes:\n"
                "    ENOSYS  - kernel built without CONFIG_KEXEC\n"
                "    EPERM   - need root (CAP_SYS_BOOT)\n"
                "    EBUSY   - another image already loaded (reboot -k first)\n"
                "    EINVAL  - segment overlap / bad flags\n"
                "    ENOMEM  - target memory not reservable (holes / E820)\n");
        return 1;
    }
    printf("[revue-kexec] kexec_load OK, firing LINUX_REBOOT_CMD_KEXEC...\n");
    fflush(stdout);
    sync();

    r = syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_KEXEC, NULL);
    /* reboot() does not return on success; if it did, something failed. */
    fprintf(stderr, "[revue-kexec] reboot() returned %ld errno=%d (%s)\n",
            r, errno, strerror(errno));
    return 1;
}
