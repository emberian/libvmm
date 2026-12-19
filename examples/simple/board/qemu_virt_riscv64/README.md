<!--
     Copyright 2025, UNSW
     SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Linux guest on QEMU virt (RISC-V, hypervisor extension)

Needs seL4 with `KernelRiscVHypervisorSupport` (github.com/emberian/seL4,
branch `riscv-hyp`) and a Microkit SDK built from github.com/emberian/microkit,
branch `riscv-hyp`:

    python3 build_sdk.py --sel4=<seL4> --boards qemu_virt_riscv64 --configs debug --skip-docs --skip-tar

The guest images are not in the repository.

* Kernel: Linux 6.15 with `linux_config` from this directory. The vDSO needs a
  linker with `-shared`, which `riscv64-unknown-elf-ld` lacks, so build with LLVM:

      cp linux_config <build>/.config
      make -C linux-6.15 O=<build> ARCH=riscv LLVM=-19 olddefconfig
      make -C linux-6.15 O=<build> ARCH=riscv LLVM=-19 Image

* Initial RAM disk: buildroot with `buildroot_config`, or any riscv64 cpio with
  an `/init` and a `/dev/console` node. A static busybox (Debian's
  `busybox-static` riscv64 package) with `linux-6.15/usr/gen_init_cpio` works.

Then:

    zig build -Dsdk=<sdk> -Dboard=qemu_virt_riscv64 -Dconfig=debug \
        -Dlinux=<build>/arch/riscv/boot/Image -Dinitrd=<rootfs.cpio.gz>
    qemu-system-riscv64 -machine virt -cpu rv64 -m 2G -nographic \
        -serial mon:stdio -bios default -kernel zig-out/bin/loader.img

QEMU 10.0 cannot clear `mstatus.MPV` from M-mode (regression 18645f1957,
reverted by 07cea261f0), so a trap OpenSBI redirects from a guest returns into
VS-mode and the system dies; use QEMU 11.2 or later.
