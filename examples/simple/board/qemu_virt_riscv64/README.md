<!--
     Copyright 2025, UNSW
     SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Linux guest on QEMU virt (RISC-V, hypervisor extension)

The target is one ISA shared by QEMU, seL4, the guest and a formal model of
the machine: RV64 I M A C, Zicsr, Zifencei, Zicntr, S, U, H and Sstc, with Sv39
for the guest (Sv39x4 for the G-stage) and no F, D or V anywhere.

Needs seL4 with `KernelRiscVHypervisorSupport` (github.com/emberian/seL4,
branch `riscv-hyp`) and a Microkit SDK built from github.com/emberian/microkit,
branch `riscv-hyp`, whose `qemu_virt_riscv64` board has no F/D (everything in
the SDK is rv64imac, soft-float ABI; the VMM is built to match):

    python3 build_sdk.py --sel4=<seL4> --boards qemu_virt_riscv64 --configs debug --skip-docs --skip-tar

The kernel needs Sstc enabled by the firmware (menvcfg.STCE): QEMU's default
OpenSBI (`-bios default`, 1.8.1 with QEMU 11.2) does that.

The guest images are not in the repository.

* Kernel: Linux 6.15 with `linux_config` from this directory (CONFIG_FPU off,
  C on, V, Zb*, Zicbo*, Svpbmt, Svnapot, Zawrs, Zabha, Zacas, vendor
  extensions, SoC errata and KVM off; `hvc0` over SBI for a guest without a
  UART). The vDSO needs a linker with `-shared`, which `riscv64-unknown-elf-ld`
  lacks, so build with LLVM:

      cp linux_config <build>/.config
      make -C linux-6.15 O=<build> ARCH=riscv LLVM=-19 olddefconfig
      make -C linux-6.15 O=<build> ARCH=riscv LLVM=-19 Image

* Initial RAM disk: a static busybox for rv64imac/lp64 (distribution riscv64
  binaries are rv64gc and use the FP registers). One way: musl 1.2.5 and
  busybox 1.37.0 built with `clang --target=riscv64-unknown-linux-musl
  -march=rv64imac_zicsr_zifencei -mabi=lp64`, the Linux UAPI headers
  (`make headers`), and the compiler builtins from the `rv64imac/lp64` multilib
  of `riscv64-unknown-elf-gcc` (`-print-libgcc-file-name`); busybox with
  `CONFIG_STATIC=y` and without `TC`, `SHA1_HWACCEL` and `SHA256_HWACCEL`. Then
  a cpio with `/init` (`tests/init`), `/bin/busybox`, `/dev/console` and
  `/dev/null`, made with `linux-6.15/usr/gen_init_cpio`.

Then:

    zig build -Dsdk=<sdk> -Dboard=qemu_virt_riscv64 -Dconfig=debug \
        -Dlinux=<build>/arch/riscv/boot/Image -Dinitrd=<rootfs.cpio.gz>
    qemu-system-riscv64 -machine virt -m 2G -nographic -serial mon:stdio \
        -bios default -kernel zig-out/bin/loader.img \
        -cpu rv64i,m=true,a=true,c=true,s=true,u=true,h=true,zicsr=true,zifencei=true,zicntr=true,sstc=true,mmu=true,pmp=true,debug=false,sv39=on,priv_spec=v1.13.0

`rv64i` is QEMU's bare CPU: nothing is on unless named. `sv39=on` makes Sv39
the largest translation mode (satp, vsatp, hgatp), so Linux's probe of satp
lands on Sv39 by itself; `debug=false` removes the debug triggers (Sdtrig).
QEMU then reports `rv64imach` plus the extensions M, A and C imply (Zmmul,
Zaamo, Zalrsc, Zca) and its always-on named features (Zic64b, Ziccif, Ss*,
Sh*), which describe behaviour and add no instructions.

QEMU 10.0 cannot clear `mstatus.MPV` from M-mode (regression 18645f1957,
reverted by 07cea261f0), so a trap OpenSBI redirects from a guest returns into
VS-mode and the system dies; use QEMU 11.2 or later.

## Tests

`tests/` holds guest-side checks of the hypervisor port and the VMM:

* `hyptest.c`, a static user program for the guest (build it like busybox and
  put it in the cpio as `/bin/hyptest`): `wfi <n>` and `vu-csr` (a WFI and an
  S-mode CSR read from user mode: virtual-instruction faults from VU-mode, for
  which the VMM delivers an illegal-instruction exception to the guest kernel),
  `wfi-straddle`, `ill-straddle` and `segv-straddle` (a trapping instruction
  whose halfwords are on two pages), `mmio16` (a `c.lw` from the emulated PLIC in the last halfword of a
  page whose next page is unmapped), `mmio32` (an `lw` from the PLIC straddling
  two pages), `cbo` (`cbo.zero/clean/flush/inval`).
* In debug builds the VMM checks its own read of each trapping instruction (the
  walk of the guest's VS-stage table) against stval or htinst, logs the reads
  that cross or end at a page boundary, and counts the WFIs that reach it.
* `cbo.dts`: the guest DT with Zicbom and Zicboz, for QEMU with
  `zicbom=true,zicboz=true` (`zig build -Doverlay=<abs path>/tests/cbo.dts`).
* `-Dvmm_defines=VMM_TEST_REBIND`: the VMM binds the vCPU to its thread again on
  every 16th SBI call, every 64th WFI and every fault on emulated memory.
* `two_vms.system`: two guests, each with its own VMM, vCPU and RAM. Build the
  first as above with `-p <dir>/vm1`, the second with
  `-Doverlay=<abs path>/tests/vm2.dts -Dvmm_defines=VMM_NO_SERIAL -p <dir>/vm2`
  (no UART; its console is `hvc0` over SBI), then
  `microkit tests/two_vms.system --search-path <dir> --board qemu_virt_riscv64 --config debug -o loader.img`.
