/*
 * Copyright 2023, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <microkit.h>
#include <libvmm/guest.h>
#include <libvmm/virq.h>
#include <libvmm/util/util.h>
#if defined(CONFIG_ARCH_AARCH64)
#include <libvmm/arch/aarch64/linux.h>
#include <libvmm/arch/aarch64/fault.h>
#endif
#if defined(CONFIG_ARCH_RISCV)
#include <libvmm/arch/riscv/linux.h>
#include <libvmm/arch/riscv/fault.h>
#include <libvmm/arch/riscv/sbi.h>
#endif

/*
 * As this is just an example, for simplicity we just make the size of the
 * guest's "RAM" the same for all platforms. For just booting Linux with a
 * simple user-space, 0x10000000 bytes (256MB) is plenty.
 */
#define GUEST_RAM_SIZE 0x10000000

#if defined(BOARD_qemu_virt_aarch64)
#define GUEST_DTB_VADDR 0x4f000000
#define GUEST_INIT_RAM_DISK_VADDR 0x4d000000
#elif defined(BOARD_qemu_virt_riscv64) || defined(BOARD_hifive_p550)
#define GUEST_DTB_VADDR 0x8f000000
#define GUEST_INIT_RAM_DISK_VADDR 0x8c000000
#elif defined(BOARD_odroidc4)
#define GUEST_DTB_VADDR 0x2f000000
#define GUEST_INIT_RAM_DISK_VADDR 0x2d700000
#elif defined(BOARD_maaxboard)
#define GUEST_DTB_VADDR 0x4f000000
#define GUEST_INIT_RAM_DISK_VADDR 0x4c000000
#else
#error Need to define guest kernel image address and DTB address
#endif

/* For simplicity we just enforce the serial IRQ channel number to be the same
 * across platforms. */
#define SERIAL_IRQ_CH 1

#if defined(BOARD_qemu_virt_aarch64)
#define SERIAL_IRQ 33
#elif defined(BOARD_qemu_virt_riscv64)
#define SERIAL_IRQ 10
#elif defined(BOARD_odroidc4)
#define SERIAL_IRQ 225
#elif defined(BOARD_maaxboard)
#define SERIAL_IRQ 58
#elif defined(BOARD_hifive_p550)
#define SERIAL_IRQ 100
#else
#error Need to define serial interrupt
#endif

/* Data for the guest's kernel image. */
extern char _guest_kernel_image[];
extern char _guest_kernel_image_end[];
/* Data for the device tree to be passed to the kernel. */
extern char _guest_dtb_image[];
extern char _guest_dtb_image_end[];
/* Data for the initial RAM disk to be passed to the kernel. */
extern char _guest_initrd_image[];
extern char _guest_initrd_image_end[];
/* Microkit will set this variable to the start of the guest RAM memory region. */
uintptr_t guest_ram_vaddr;

void init(void)
{
    /* Initialise the VMM, the VCPU(s), and start the guest */
    LOG_VMM("starting \"%s\"\n", microkit_name);
    /* Place all the binaries in the right locations before starting the guest */
    size_t kernel_size = _guest_kernel_image_end - _guest_kernel_image;
    size_t dtb_size = _guest_dtb_image_end - _guest_dtb_image;
    size_t initrd_size = _guest_initrd_image_end - _guest_initrd_image;
    uintptr_t kernel_pc = linux_setup_images(guest_ram_vaddr,
                                             GUEST_RAM_SIZE,
                                             (uintptr_t) _guest_kernel_image,
                                             kernel_size,
                                             (uintptr_t) _guest_dtb_image,
                                             GUEST_DTB_VADDR,
                                             dtb_size,
                                             (uintptr_t) _guest_initrd_image,
                                             GUEST_INIT_RAM_DISK_VADDR,
                                             initrd_size
                                            );
    if (!kernel_pc) {
        LOG_VMM_ERR("Failed to initialise guest images\n");
        return;
    }
#if defined(CONFIG_ARCH_RISCV)
    /* Guest RAM is at the same address in guest-physical memory and in the VMM. */
    guest_ram_register(guest_ram_vaddr, guest_ram_vaddr, GUEST_RAM_SIZE);
#endif
    /* Interrupt setup */
    bool success = virq_controller_init(GUEST_VCPU_ID);
    if (!success) {
        LOG_VMM_ERR("Failed to initialise emulated interrupt controller\n");
        return;
    }
#if !defined(VMM_NO_SERIAL)
    success = virq_register_passthrough(GUEST_VCPU_ID, SERIAL_IRQ, SERIAL_IRQ_CH);
    assert(success);
    /* Just in case there is already an interrupt available to handle, we ack it here. */
    microkit_irq_ack(SERIAL_IRQ_CH);
#endif
    /* Finally start the guest */
    guest_start(GUEST_VCPU_ID, kernel_pc, GUEST_DTB_VADDR, GUEST_INIT_RAM_DISK_VADDR);
}

void notified(microkit_channel ch)
{
    switch (ch) {
    case SERIAL_IRQ_CH: {
        bool success = virq_handle_passthrough(SERIAL_IRQ_CH);
        if (!success) {
            LOG_VMM_ERR("IRQ %d dropped on vCPU %d\n", SERIAL_IRQ, GUEST_VCPU_ID);
        }
        break;
    }
    default:
        printf("Unexpected channel, ch: 0x%lx\n", ch);
    }
}

/*
 * The primary purpose of the VMM after initialisation is to act as a fault-handler.
 * Whenever our guest causes an exception, it gets delivered to this entry point for
 * the VMM to handle.
 */
#if defined(VMM_TEST_REBIND) && defined(CONFIG_ARCH_RISCV)
/*
 * Test: bind the vCPU to its thread again on every 16th SBI call, every 64th WFI
 * and every fault on emulated memory (which guest user programs take too). The
 * guest must carry on as if nothing happened: the kernel keeps the vCPU's state
 * across the rebinding. The guest's privilege is its thread's (sstatus.SPP in
 * seL4_UserContext), which unbinding resets to VU-mode as a thread without a vCPU
 * must be: the thread's registers are written back afterwards.
 */
static void test_rebind(microkit_child child, bool vs_ecall, bool wfi, bool vm_fault)
{
    static uint64_t ecalls, wfis, rebinds;
    if (!(vs_ecall && ++ecalls % 16 == 0) && !(wfi && ++wfis % 64 == 0) && !vm_fault) {
        return;
    }
    seL4_UserContext regs;
    seL4_Error err = seL4_TCB_ReadRegisters(BASE_VM_TCB_CAP + child, false, 0, SEL4_USER_CONTEXT_SIZE, &regs);
    if (err == seL4_NoError) {
        err = seL4_RISCV_VCPU_SetTCB(BASE_VCPU_CAP + child, BASE_VM_TCB_CAP + child);
    }
    if (err == seL4_NoError) {
        err = seL4_TCB_WriteRegisters(BASE_VM_TCB_CAP + child, false, 0, SEL4_USER_CONTEXT_SIZE, &regs);
    }
    if (err != seL4_NoError) {
        LOG_VMM_ERR("rebinding vCPU 0x%lx failed: %d\n", child, err);
        return;
    }
    rebinds++;
    if ((rebinds & (rebinds - 1)) == 0) {
        LOG_VMM("vCPU 0x%lx rebound to its thread %lu times\n", child, rebinds);
    }
}
#endif

seL4_Bool fault(microkit_child child, microkit_msginfo msginfo, microkit_msginfo *reply_msginfo)
{
#if defined(VMM_TEST_REBIND) && defined(CONFIG_ARCH_RISCV)
    bool vcpu_fault = microkit_msginfo_get_label(msginfo) == seL4_Fault_VCPUFault;
    bool vs_ecall = vcpu_fault && seL4_GetMR(seL4_VCPUFault_Cause) == TRAP_ENV_CALL_VS_MODE;
    bool wfi = vcpu_fault && seL4_GetMR(seL4_VCPUFault_Cause) == TRAP_VIRTUAL_INSTRUCTION
               && seL4_GetMR(seL4_VCPUFault_Data) == 0x10500073;
    bool vm_fault = microkit_msginfo_get_label(msginfo) == seL4_Fault_VMFault;
#endif
    bool success = fault_handle(child, msginfo);
#if defined(VMM_TEST_REBIND) && defined(CONFIG_ARCH_RISCV)
    if (success) {
        test_rebind(child, vs_ecall, wfi, vm_fault);
    }
#endif
    if (success) {
        /* Now that we have handled the fault successfully, we reply to it so
         * that the guest can resume execution. */
        *reply_msginfo = microkit_msginfo_new(0, 0);
        return seL4_True;
    }

    return seL4_False;
}
