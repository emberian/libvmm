/*
 * Copyright 2025, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <microkit.h>
#include <libvmm/vcpu.h>
#include <libvmm/util/util.h>

void vcpu_reset(size_t vcpu_id)
{
    // TODO
    assert(false);
}

void vcpu_print_regs(size_t vcpu_id)
{
    LOG_VMM("dumping VCPU (ID 0x%lx) registers:\n", vcpu_id);
    printf("    sstatus: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SSTATUS));
    printf("    sie: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SIE));
    printf("    stvec: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_STVEC));
    printf("    sepc: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SEPC));
    printf("    scause: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SCAUSE));
    printf("    stval: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_STVAL));
    printf("    sip: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SIP));
    printf("    satp: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SATP));
    printf("    sscratch: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SSCRATCH));
    printf("    scounteren: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SCOUNTEREN));
    printf("    senvcfg: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_SENVCFG));
    printf("    stimecmp: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_TIMECMP));
    printf("    htimedelta: 0x%016lx\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_TIMEDELTA));
    printf("    privilege: %s\n", microkit_vcpu_riscv_read_reg(vcpu_id, seL4_VCPUReg_PRIV) ? "VS" : "VU");
}
