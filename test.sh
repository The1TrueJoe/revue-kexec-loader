#!/bin/sh
# test.sh - end-to-end smoke test on the Revue.
#
# Assumes:
#   - You are in adb shell on the Revue, with a root shell from nandpwn.
#   - The compiled `revue-kexec` binary is at /data/local/tmp/revue-kexec
#     (push it with: adb push revue-kexec /data/local/tmp/)
#   - A target bzImage is at /data/local/tmp/vmlinuz
#   - An initrd is at /data/local/tmp/initrd (optional - omit arg to skip)
#
# Usage on the box, as root:
#
#   # chmod 755 /data/local/tmp/revue-kexec
#   # /data/local/tmp/revue-kexec \
#       /data/local/tmp/vmlinuz \
#       /data/local/tmp/initrd  \
#       'console=ttyS0,115200 netconsole=@/,@10.0.0.10/ earlyprintk=serial,ttyS0,115200 debug loglevel=8'
#
# On success the loader prints the segment table, calls kexec_load, then
# reboot(LINUX_REBOOT_CMD_KEXEC) - the box goes silent as the stock kernel
# tears down and the target kernel starts. netconsole/serial should pick up
# the new kernel's boot messages within a few seconds.
#
# If sys_kexec_load returns ENOSYS the stock kernel was built without
# CONFIG_KEXEC and this approach is dead; fall back to the ramboot.ko path.

set -eu

: "${BIN:=./revue-kexec}"
: "${KERNEL:=/data/local/tmp/vmlinuz}"
: "${INITRD:=/data/local/tmp/initrd}"
: "${CMDLINE:=console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 debug loglevel=8}"

if [ ! -x "$BIN" ]; then
    echo "$BIN not found or not executable" >&2
    exit 1
fi
if [ ! -r "$KERNEL" ]; then
    echo "$KERNEL not readable" >&2
    exit 1
fi

if [ -r "$INITRD" ]; then
    exec "$BIN" "$KERNEL" "$INITRD" $CMDLINE
else
    exec "$BIN" "$KERNEL" "" $CMDLINE
fi
