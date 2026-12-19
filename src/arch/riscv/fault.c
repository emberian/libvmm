/*
 * Copyright 2025, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <libvmm/fault.h>
#include <libvmm/tcb.h>
#include <libvmm/vcpu.h>
#include <libvmm/util/util.h>
#include <libvmm/arch/riscv/plic.h>
#include <libvmm/arch/riscv/fault.h>
#include <libvmm/arch/riscv/sbi.h>
#include <libvmm/arch/riscv/vcpu.h>

/* Sv39/Sv48/Sv57 page-table entries */
#define PTE_V           BIT(0)
#define PTE_R           BIT(1)
#define PTE_W           BIT(2)
#define PTE_X           BIT(3)
#define PTE_PPN(pte)    (((pte) >> 10) & (BIT(44) - 1))
#define VPN(va, level)  (((va) >> (12 + 9 * (level))) & 0x1ff)

#define SATP_MODE(satp) ((satp) >> 60)
#define SATP_PPN(satp)  ((satp) & (BIT(44) - 1))
#define SATP_MODE_BARE  0
#define SATP_MODE_SV39  8
#define SATP_MODE_SV48  9
#define SATP_MODE_SV57  10

#define INSTRUCTION_WFI 0x10500073

/* Where the guest's RAM is, in guest-physical addresses and in the VMM. */
static struct {
    uintptr_t gpa;
    uintptr_t vaddr;
    size_t size;
} guest_ram;

void guest_ram_register(uintptr_t gpa, uintptr_t vaddr, size_t size)
{
    guest_ram.gpa = gpa;
    guest_ram.vaddr = vaddr;
    guest_ram.size = size;
}

void *guest_ram_ptr(uintptr_t gpa, size_t len)
{
    if (len > guest_ram.size || gpa < guest_ram.gpa || gpa - guest_ram.gpa > guest_ram.size - len) {
        return NULL;
    }
    return (void *)(guest_ram.vaddr + (gpa - guest_ram.gpa));
}

/*
 * Translate a guest virtual address through the vCPU's VS-stage table (vsatp).
 * The table and the page must be in guest RAM. On failure, say why and return false.
 */
static bool guest_virtual_physical(size_t vcpu_id, seL4_Word va, seL4_Word *gpa)
{
    seL4_RISCV_VCPU_ReadRegs_t res = seL4_RISCV_VCPU_ReadRegs(BASE_VCPU_CAP + vcpu_id, seL4_VCPUReg_SATP);
    if (res.error) {
        LOG_VMM_ERR("could not read vsatp of vCPU 0x%lx (error %d)\n", vcpu_id, (int)res.error);
        return false;
    }
    seL4_Word satp = res.value;

    int levels;
    switch (SATP_MODE(satp)) {
    case SATP_MODE_BARE:
        *gpa = va;
        return true;
    case SATP_MODE_SV39:
        levels = 3;
        break;
    case SATP_MODE_SV48:
        levels = 4;
        break;
    case SATP_MODE_SV57:
        levels = 5;
        break;
    default:
        LOG_VMM_ERR("vsatp 0x%lx has an unknown mode\n", satp);
        return false;
    }

    /* Bits above the translated ones must all equal the highest translated bit. */
    int va_bits = 12 + 9 * levels;
    seL4_Word upper = (seL4_Word)((int64_t)va >> (va_bits - 1));
    if (upper != 0 && upper != ~(seL4_Word)0) {
        LOG_VMM_ERR("guest virtual address 0x%lx is not canonical for vsatp mode %lu\n", va, SATP_MODE(satp));
        return false;
    }

    seL4_Word table = SATP_PPN(satp) << 12;
    for (int level = levels - 1; level >= 0; level--) {
        seL4_Word pte_gpa = table + 8 * VPN(va, level);
        volatile uint64_t *ptep = guest_ram_ptr(pte_gpa, sizeof(uint64_t));
        if (ptep == NULL) {
            LOG_VMM_ERR("translating 0x%lx: level-%d page-table entry at guest-physical 0x%lx is not in guest RAM\n",
                        va, level, pte_gpa);
            return false;
        }
        uint64_t pte = *ptep;
        if (!(pte & PTE_V) || ((pte & PTE_W) && !(pte & PTE_R))) {
            LOG_VMM_ERR("translating 0x%lx: level-%d page-table entry 0x%lx is invalid\n", va, level, pte);
            return false;
        }
        seL4_Word ppn = PTE_PPN(pte);
        if (pte & (PTE_R | PTE_X)) {
            /* A leaf: a superpage's PPN must be aligned to its size. */
            if (ppn & (BIT(9 * level) - 1)) {
                LOG_VMM_ERR("translating 0x%lx: misaligned level-%d superpage 0x%lx\n", va, level, pte);
                return false;
            }
            *gpa = (ppn << 12) | (va & (BIT(12 + 9 * level) - 1));
            return true;
        }
        table = ppn << 12;
    }

    LOG_VMM_ERR("translating 0x%lx: no leaf page-table entry\n", va);
    return false;
}

static bool guest_read_u16(size_t vcpu_id, seL4_Word va, uint16_t *value)
{
    seL4_Word gpa;
    if (!guest_virtual_physical(vcpu_id, va, &gpa)) {
        return false;
    }
    volatile uint16_t *p = guest_ram_ptr(gpa, sizeof(uint16_t));
    if (p == NULL) {
        LOG_VMM_ERR("guest virtual 0x%lx is guest-physical 0x%lx, which is not guest RAM\n", va, gpa);
        return false;
    }
    *value = *p;
    return true;
}

/*
 * Read the instruction at the guest's pc. Instructions are 16-bit aligned and
 * each halfword is translated on its own, so a 16-bit instruction in the last
 * halfword of a page reads nothing beyond it and a 32-bit instruction that
 * straddles two pages is read from both.
 */
static bool guest_read_instruction(size_t vcpu_id, seL4_Word pc, uint32_t *instruction)
{
    uint16_t lo, hi = 0;
    if (pc & 1) {
        LOG_VMM_ERR("guest pc 0x%lx is misaligned\n", pc);
        return false;
    }
    if (!guest_read_u16(vcpu_id, pc, &lo)) {
        return false;
    }
    if ((lo & 0x3) == 0x3 && !guest_read_u16(vcpu_id, pc + 2, &hi)) {
        return false;
    }
    *instruction = ((uint32_t)hi << 16) | lo;
    return true;
}

/*
 * A virtual-instruction fault: the kernel reports stval, the instruction's bits,
 * or 0 when the hart does not supply them; then the instruction is read here.
 */
static bool fault_handle_virtual_inst(size_t vcpu_id, seL4_UserContext *regs, seL4_Word data)
{
    uint32_t instruction = data;
    if (data == 0 && !guest_read_instruction(vcpu_id, regs->pc, &instruction)) {
        LOG_VMM_ERR("virtual-instruction fault at guest pc 0x%lx: could not read the instruction\n", regs->pc);
        return false;
    }

    switch (instruction) {
    case INSTRUCTION_WFI:
        /*
         * hstatus.VTW is set, so a guest's WFI traps here instead of stalling the
         * hart. The guest is idle: resume it after the WFI. That is a yield; the
         * kernel has the hart until the guest runs again, and the guest's own timer
         * (vstimecmp) and the interrupts this VMM injects are what it waits for.
         */
        return fault_advance_vcpu(vcpu_id, regs, false);
    default:
        LOG_VMM_ERR("unhandled virtual instruction 0x%x at guest pc 0x%lx\n", instruction, regs->pc);
        return false;
    }
}

/* Decode the load or store a guest page fault on an emulated region was made by. */
static bool decode_access(uint32_t instruction, bool compressed, bool from_htinst, seL4_Word addr,
                          fault_instruction_t *out)
{
    *out = (fault_instruction_t) {
        .addr = addr,
        .from_htinst = from_htinst,
        .compressed = compressed,
    };

    if (compressed && !from_htinst) {
        /* Quadrant 0 C.LW and C.SW, with the register in bits 4:2 (x8-x15). */
        uint16_t c = instruction;
        uint8_t c_funct3 = c >> 13;
        if ((c & 0x3) == 0 && c_funct3 == FUNCT3_CLW) {
            out->op_code = OP_CODE_LOAD;
            out->funct3 = FUNCT3_WIDTH_W;
            out->rd = (c >> 2) & 0x7;
            return true;
        }
        if ((c & 0x3) == 0 && c_funct3 == FUNCT3_CSW) {
            out->op_code = OP_CODE_STORE;
            out->funct3 = FUNCT3_WIDTH_W;
            out->rs2 = (c >> 2) & 0x7;
            return true;
        }
        LOG_VMM_ERR("compressed instruction 0x%x is not a 32-bit load or store\n", c);
        return false;
    }

    uint8_t op_code = instruction & 0x7f;
    uint8_t funct3 = (instruction >> 12) & 0x7;
    switch (op_code) {
    case OP_CODE_LOAD:
        switch (funct3) {
        case FUNCT3_WIDTH_B:
        case FUNCT3_WIDTH_H:
        case FUNCT3_WIDTH_W:
        case FUNCT3_WIDTH_BU:
        case FUNCT3_WIDTH_HU:
            break;
        default:
            LOG_VMM_ERR("load 0x%x has a width the VMM does not emulate\n", instruction);
            return false;
        }
        out->op_code = OP_CODE_LOAD;
        out->funct3 = funct3;
        out->rd = (instruction >> 7) & 0x1f;
        return true;
    case OP_CODE_STORE:
        switch (funct3) {
        case FUNCT3_WIDTH_B:
        case FUNCT3_WIDTH_H:
        case FUNCT3_WIDTH_W:
            break;
        default:
            LOG_VMM_ERR("store 0x%x has a width the VMM does not emulate\n", instruction);
            return false;
        }
        out->op_code = OP_CODE_STORE;
        out->funct3 = funct3;
        out->rs2 = (instruction >> 20) & 0x1f;
        return true;
    default:
        LOG_VMM_ERR("instruction 0x%x is not a load or store\n", instruction);
        return false;
    }
}

bool fault_decode_instruction(size_t vcpu_id, seL4_UserContext *regs, seL4_Word htinst, seL4_Word addr,
                              fault_instruction_t *out)
{
    if (htinst != 0) {
        switch (htinst & 0x3) {
        case 0x0:
            /*
             * A pseudoinstruction (0x3000/0x2000 read, 0x3020/0x2020 write): the fault
             * was the hart's own access to a VS-stage page-table entry, at addr. The
             * guest's page tables point outside its RAM; there is nothing to emulate.
             */
            LOG_VMM_ERR("guest pc 0x%lx: the VS-stage walk %s its page-table entry at guest-physical 0x%lx, "
                        "which is not guest RAM (htinst 0x%lx)\n",
                        regs->pc, (htinst & BIT(5)) ? "writing" : "reading", addr, htinst);
            return false;
        case 0x2:
            LOG_VMM_ERR("guest pc 0x%lx: htinst 0x%lx is reserved\n", regs->pc, htinst);
            return false;
        default:
            /* A transformed instruction; bit 1 clear means the original was 16-bit. */
            return decode_access(htinst | 0x2, (htinst & 0x2) == 0, true, addr, out);
        }
    }

    uint32_t instruction;
    if (!guest_read_instruction(vcpu_id, regs->pc, &instruction)) {
        LOG_VMM_ERR("guest page fault at guest pc 0x%lx: could not read the instruction\n", regs->pc);
        return false;
    }
    return decode_access(instruction, (instruction & 0x3) != 0x3, false, addr, out);
}

/* This global is valid anytime we are currently handling a virtual memory fault. */
fault_instruction_t decoded_instruction;

char *fault_to_string(seL4_Word fault_label)
{
    switch (fault_label) {
    case seL4_Fault_VMFault:
        return "virtual memory exception";
    case seL4_Fault_UnknownSyscall:
        return "unknown syscall";
    case seL4_Fault_UserException:
        return "user exception";
    case seL4_Fault_VCPUFault:
        return "vCPU";
    default:
        return "unknown fault";
    }
}

bool fault_is_read(seL4_Word fsr)
{
    return fsr == TRAP_LOAD_ACCESS;
}

bool fault_is_write(seL4_Word fsr)
{
    return fsr == TRAP_STORE_ACCESS;
}

void fault_emulate_read_access(fault_instruction_t *instruction, seL4_UserContext *regs, uint32_t data)
{
    seL4_Word reg;
    if (!instruction->from_htinst && instruction->compressed) {
        reg = fault_get_reg_compressed(regs, instruction->rd);
    } else {
        reg = fault_get_reg(regs, instruction->rd);
    }

    /* Depending on the type of load/store, we have to either sign-extend or zero-extend. */
    switch (instruction->funct3) {
    case FUNCT3_WIDTH_B:
        /* 8-bit value from memory, then sign-extends to 32-bits */
        reg |= 0xffffff00;
        reg &= 0xffffff00;
        break;
    case FUNCT3_WIDTH_BU:
    case FUNCT3_WIDTH_HU:
    case FUNCT3_WIDTH_W:
        /* All 32-bits should be zero since either we are loading a whole word
         * or zero-extending to 32-bits. */
        reg &= 0x00000000;
        break;
    case FUNCT3_WIDTH_H:
        /* First we bitwise OR to sign-extend to 32-bits, then make sure the
         * least-significant 16-bits are zero for the data. */
        reg |= 0xffff0000;
        reg &= 0xffff0000;
        break;
    default:
        LOG_VMM_ERR("invalid funct3 (0x%hhx) at PC 0x%lx\n", instruction->funct3, regs->pc);
        assert(false);
        break;
    }

    /* If the faulting address is not 4-byte aligned then we manipulate
     * the data to get the right part of it into the resulting register. */
    uint8_t data_offset = (instruction->addr & 0x3) * 8;
    reg |= data >> data_offset;

    if (!instruction->from_htinst && instruction->compressed) {
        fault_set_reg_compressed(regs, instruction->rd, reg);
    } else {
        fault_set_reg(regs, instruction->rd, reg);
    }
}

uint32_t fault_instruction_data(fault_instruction_t *instruction, seL4_UserContext *regs)
{
    uint32_t reg;
    if (!instruction->from_htinst && instruction->compressed) {
        reg = fault_get_reg_compressed(regs, instruction->rs2);
    } else {
        reg = fault_get_reg(regs, instruction->rs2);
    }

    return reg;
}

void fault_instruction_dump(fault_instruction_t *instruction, seL4_UserContext *regs) {
    LOG_VMM("decoded instruction at PC 0x%lx:\n", regs->pc);
    LOG_VMM("   fault addr: 0x%lx\n", instruction->addr);
    LOG_VMM("   derived from htinst: %s\n", instruction->from_htinst ? "true" : "false");
    LOG_VMM("   compressed: %s\n", instruction->compressed ? "true" : "false");
    LOG_VMM("   funct3: 0x%hu\n", instruction->funct3);
    LOG_VMM("   operation: ");
    switch (instruction->op_code) {
    case OP_CODE_STORE:
        printf("store");
        break;
    case OP_CODE_LOAD:
        printf("load");
        break;
    case OP_CODE_SYSTEM:
        printf("system register access");
        break;
    default:
        printf("<unknown op code>");
    }
    printf("\n");
    if (instruction->op_code == OP_CODE_STORE) {
        LOG_VMM("   rs2: 0x%hu\n", instruction->rs2);
    } else if (instruction->op_code == OP_CODE_LOAD) {
        LOG_VMM("   rd: 0x%hu\n", instruction->rd);
    }
}

void fault_emulate_write_access(fault_instruction_t *instruction, seL4_UserContext *regs, uint32_t *value, uint32_t write_data) {
    uint32_t data = write_data;
    uint8_t offset = (instruction->addr & 0x3) * 8;
    uint32_t persistent_data_mask = 0;
    switch (instruction->funct3) {
    case FUNCT3_WIDTH_B:
        persistent_data_mask = ~(0xff << offset);
        data &= 0x000000ff;
        break;
    case FUNCT3_WIDTH_H:
        /* TODO: potential UB if there's something like a write-half at offset 0x3. I don't
         * even know if that's legal or how the tf we would handle it. */
        persistent_data_mask = ~(0xffff << offset);
        data &= 0x0000ffff;
        break;
    case FUNCT3_WIDTH_W:
        persistent_data_mask = 0;
        data &= 0xffffffff;
        break;
    default:
        LOG_VMM_ERR("invalid funct3 (0x%hhx) at PC 0x%lx\n", instruction->funct3, regs->pc);
        assert(false);
        break;
    }

    /* Now we need to OR the write data with the bits of the current value we are not writing
     * to, depending on the data-width of the instruction. */

    /* Finally write out the constructed data */
    uint32_t persistent_data = *value & persistent_data_mask;
    *value = (persistent_data | data);
}

bool fault_advance_vcpu(size_t vcpu_id, seL4_UserContext *regs, bool compressed)
{
    if (compressed) {
        regs->pc += 2;
    } else {
        regs->pc += 4;
    }
    /*
     * Do not explicitly resume the TCB because we will eventually reply to the
     * fault which will result in the TCB being restarted.
     */
    seL4_Error err = seL4_TCB_WriteRegisters(BASE_VM_TCB_CAP + vcpu_id, false, 0, SEL4_USER_CONTEXT_SIZE, regs);
    assert(err == seL4_NoError);

    return (err == seL4_NoError);
}

bool fault_handle(size_t vcpu_id, microkit_msginfo msginfo)
{
    size_t label = microkit_msginfo_get_label(msginfo);
    bool success = false;
    switch (label) {
    case seL4_Fault_VMFault: {
        return fault_handle_vm_exception(vcpu_id);
    }
    case seL4_Fault_VCPUFault: {
        seL4_Word cause = seL4_GetMR(seL4_VCPUFault_Cause);
        seL4_UserContext regs;
        // TODO: potentially reading TCB registers twice with VM fault handling code
        seL4_Error err = seL4_TCB_ReadRegisters(BASE_VM_TCB_CAP + vcpu_id, false, 0, SEL4_USER_CONTEXT_SIZE, &regs);
        assert(err == seL4_NoError);
        if (cause == TRAP_ENV_CALL_VS_MODE) {
            return fault_handle_sbi(vcpu_id, &regs);
        } else if (cause == TRAP_VIRTUAL_INSTRUCTION) {
            success = fault_handle_virtual_inst(vcpu_id, &regs, seL4_GetMR(seL4_VCPUFault_Data));
        } else {
            LOG_VMM_ERR("unhandled vCPU fault cause: 0x%lx\n", seL4_GetMR(seL4_VCPUFault_Cause));
        }
        break;
    }
    default:
        LOG_VMM_ERR("unknown fault label 0x%lx\n", label);
        break;
    }

    if (!success) {
        /* Dump the TCB and vCPU registers to hopefully get information as
         * to what has gone wrong, and stop the vCPU: it is not resumed. */
        tcb_print_regs(vcpu_id);
        vcpu_print_regs(vcpu_id);
        LOG_VMM_ERR("Failed to handle %s fault, stopping vCPU 0x%lx\n", fault_to_string(label), vcpu_id);
        microkit_vcpu_stop(vcpu_id);
    }

    return success;
}
