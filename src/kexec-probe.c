/*
 * kexec-probe: minimal userspace probe that calls sys_kexec_load with
 * obviously-invalid args and reports errno.
 *
 * errno == 38 (ENOSYS)   -> stock kernel built WITHOUT CONFIG_KEXEC. Our
 *                           sys_kexec_load path is dead. Fall back to the
 *                           ramboot.ko trampoline approach.
 * errno == 22 (EINVAL)   -> syscall is wired up and kexec is compiled in.
 *                           Good news: revue-kexec will work.
 * errno == 1  (EPERM)    -> kexec is compiled in but you're not root.
 * other                  -> interesting; share the output.
 *
 * Build in CI alongside revue-kexec. No root required to establish ENOSYS
 * vs EINVAL (the syscall checks capability only after it validates args
 * enough to get a syscall-table hit).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <errno.h>
#include <string.h>

#ifndef __NR_kexec_load
#define __NR_kexec_load 283
#endif
#define KEXEC_ARCH_386 (3 << 16)

int main(void)
{
    errno = 0;
    long r = syscall(__NR_kexec_load, 0UL, 0UL, (void*)0, (unsigned long)KEXEC_ARCH_386);
    int e = errno;
    printf("kexec_load(0,0,NULL,ARCH_386) = %ld errno=%d (%s)\n",
           r, e, strerror(e));
    switch (e) {
    case 38:
        puts("-> ENOSYS: stock kernel has CONFIG_KEXEC=n. Dead end for this loader.");
        return 1;
    case 22:
        puts("-> EINVAL: kexec is built in and we reached the arg validator. Good.");
        return 0;
    case 1:
        puts("-> EPERM: kexec is built in; you need root (CAP_SYS_BOOT). Good.");
        return 0;
    case 0:
        puts("-> no error? unexpected; nr_segments=0 should fail.");
        return 2;
    default:
        printf("-> unexpected errno %d; check /proc/kallsyms for kexec_load.\n", e);
        return 3;
    }
}
