# revue-kexec-loader

Userspace kexec loader for the **Logitech Revue** (Google TV v1, Intel CE4150
Sodaville, 1 GB RAM) running stock Android 3.1 / Linux 2.6.35.14. After
[`revue-nandpwn`](https://github.com/The1TrueJoe/revue-nandpwn) roots the box,
this loader uses the stock kernel's own `sys_kexec_load()` syscall to warm-
boot a modern Linux kernel + initramfs — **no trampoline module required**.

## Why this exists

The project already has a `ramboot.ko` warm-kexec trampoline (see
[`revue-ce4100`](https://github.com/The1TrueJoe/revue-ce4100)), but on the
current target (Linux 7.1.x) the handoff silently fails — ramboot hand-crafts
`boot_params` for a 2.6.35-era boot protocol and modern kernels drift. This
loader skips ramboot entirely: it feeds the target `bzImage` to the **stock
2.6.35 kernel's** own kexec code via the syscall interface, so segment layout
and `boot_params` construction are driven by the target `bzImage`'s own
`setup_header` — zero 2.6.35-vs-7.1 drift.

If the stock kernel was built with `CONFIG_KEXEC=y`, this is a strictly
smaller lift than ramboot. See `docs/KEXEC-2.6.35.md` for the preflight
checks needed to confirm that.

## How it works

1. Reads a target `bzImage` and (optional) `initrd` from disk.
2. Parses the bzImage's `setup_header` at offset `0x1F1` — the x86 boot
   protocol has been ABI-stable since 2.08 (Linux 2.6.26), so modern
   kernels still populate it.
3. Builds a 4 KB `boot_params` page with the parsed header, a cmdline
   pointer, and `ramdisk_image` / `ramdisk_size`.
4. Lays out `kexec_segment[]`:

   | seg | mem phys     | contents                                    |
   |-----|--------------|---------------------------------------------|
   |  0  | `0x00090000` | `boot_params` (0x1000) + cmdline (0x1000)   |
   |  1  | `0x00100000` | 32-bit kernel (`bzImage` minus setup)       |
   |  2  | `<varies>`   | initrd (just below `initrd_addr_max`)       |
   |  3  | `0x00080000` | 18-byte purgatory stub (the entry point)    |

5. Calls `syscall(__NR_kexec_load, 0x80000, 4, segs, KEXEC_ARCH_386)`.
6. Calls `reboot(LINUX_REBOOT_CMD_KEXEC)` to jump.

The purgatory stub is 18 bytes of hand-assembled x86_32:

```
cld
mov  $0x00090000, %esi    ; boot_params phys
mov  $0x00100000, %eax    ; 32-bit kernel entry
xor  %ebp, %ebp
xor  %ebx, %ebx
jmp  *%eax
```

That matches the state the x86 32-bit boot protocol requires at `startup_32`:
`%esi` = `&boot_params`, flat PM, IF=0, DF=0.

## Build

Don't build locally on a low-RAM Mac — use CI. The GitHub Actions workflow
cross-builds a static i686 ELF on `ubuntu-latest` with `gcc-multilib`,
verifies it's `ELF 32-bit ... statically linked`, smoke-tests it under
`qemu-user-i386`, and publishes it as a release artifact.

If you really must build locally:

```bash
sudo apt install gcc-multilib
make check
```

## Install + run on the Revue

```bash
# From your laptop, after revue-nandpwn gave you a root adb shell:
adb push revue-kexec /data/local/tmp/
adb push vmlinuz    /data/local/tmp/     # your target bzImage
adb push initrd     /data/local/tmp/     # your target initramfs
adb shell
# now inside the already-rooted shell:
chmod 755 /data/local/tmp/revue-kexec
/data/local/tmp/revue-kexec \
    /data/local/tmp/vmlinuz \
    /data/local/tmp/initrd  \
    'console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 \
     netconsole=@/,@10.0.0.10/ debug loglevel=8'
```

On success the box prints the segment table, calls `kexec_load`, then goes
silent as the stock kernel reboots into the new one. Capture the target
kernel's boot via serial or `netconsole`.

## Errors to expect

| errno  | meaning                                                     |
|--------|-------------------------------------------------------------|
| ENOSYS | Stock kernel built without `CONFIG_KEXEC=y` — fall back to  |
|        | ramboot.                                                    |
| EPERM  | Not root (need `CAP_SYS_BOOT`). You should have it from     |
|        | nandpwn; check `id`.                                        |
| EBUSY  | A previous `kexec_load` already set an image. Clear it with |
|        | `revue-kexec` passing a zero-sized `nr_segments` (TODO flag),|
|        | or reboot normally.                                         |
| EINVAL | Segment overlap, bad `boot_params`, or unsupported flags.   |
|        | Check the printed segment table against E820 (`cat          |
|        | /proc/iomem`).                                              |
| ENOMEM | Target physical pages can't be reserved. The CE4100's E820  |
|        | may have holes we're writing into — see `docs/`.            |

## Status

**2026-12-23 — verified unusable on the stock Revue.** `kexec-probe` on the
rooted Revue returns:

```
kexec_load(0,0,NULL,ARCH_386) = -1 errno=38 (Function not implemented)
```

That's ENOSYS — the stock 2.6.35 kernel was compiled with `CONFIG_KEXEC=n`,
so the syscall-based path this repo implements is a dead end. The warm-boot
job stays with the `ramboot.ko` trampoline approach in
[`revue-ce4100`](https://github.com/The1TrueJoe/revue-ce4100).

The repo is kept as reference: the setup_header-parsing code in
`src/revue-kexec.c` is still correct for building `boot_params` against a
modern target bzImage, and the 18-byte purgatory stub + segment layout
match what any pre-relocatable-high x86_32 kexec expects. The ramboot
rewrite can lift both verbatim — just skip the `sys_kexec_load` call and
copy the segments to their phys addresses directly from the trampoline.

## License

MIT. See `LICENSE`.
