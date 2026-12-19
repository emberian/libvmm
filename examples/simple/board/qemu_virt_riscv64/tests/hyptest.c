/*
 * Guest-side checks of the seL4 RISC-V hypervisor port and libvmm, run as a
 * user program in the Linux guest (static, rv64imac/lp64). Each check prints
 * one line starting "HYPTEST <name>:".
 *
 *   hyptest wfi <n>       n WFIs in a loop. A user-mode WFI is an illegal instruction
 *                         (SIGILL) on a hart without H; in VU-mode it is a
 *                         virtual-instruction fault to the VMM, which delivers the
 *                         illegal-instruction exception to the guest kernel
 *   hyptest wfi-straddle  the same with the WFI's two halfwords on two pages
 *   hyptest ill-straddle  a 32-bit illegal instruction (custom-0) whose halfwords are on
 *                         two pages: SIGILL, and the pc the guest kernel was given
 *   hyptest segv-straddle a lw straddling two pages from an unmapped address: the load page
 *                         fault goes to the guest kernel directly (SIGSEGV), not to seL4
 *   hyptest mmio32        lw from the emulated PLIC, the lw straddling two pages
 *   hyptest mmio16        c.lw from the emulated PLIC in the last halfword of a
 *                         page whose next page is unmapped (the load completes,
 *                         then the fetch of the next instruction faults: SIGSEGV)
 *   hyptest cbo           cbo.zero/clean/flush/inval on a 64-byte block
 *   hyptest vu-csr        csrr sstatus from user mode: without H an illegal
 *                         instruction (SIGILL); in VU-mode a virtual-instruction
 *                         fault to the VMM, which delivers the illegal-instruction
 *                         exception to the guest kernel for the same SIGILL
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define PAGE 4096UL
/* The PLIC page of the enable bits; in it, those of sources 0-31 for context 1 (hart 0 S-mode),
 * where Linux sets the UART's (10). libvmm's PLIC model reads these without side effects. */
#define PLIC_PADDR 0x0c002000UL
#define PLIC_ENABLE_CTX1 0x80

#define INSN_WFI   0x10500073u
#define INSN_CUSTOM0 0x0000000bu    /* custom-0, illegal here */
#define INSN_LW    0x0005a503u      /* lw a0, 0(a1) */
#define INSN_C_LW  0x4188u          /* c.lw a0, 0(a1) */
#define INSN_C_JR_RA 0x8082u        /* ret */

static sigjmp_buf env;
static volatile int last_sig;
static volatile uintptr_t sig_pc, sig_a0, sig_addr;

static void handler(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    last_sig = sig;
    sig_pc = uc->uc_mcontext.__gregs[0];
    sig_a0 = uc->uc_mcontext.__gregs[10];
    sig_addr = (uintptr_t)si->si_addr;
    siglongjmp(env, 1);
}

static void catch(int sig)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(sig, &sa, NULL);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Two pages; code bytes are written, then the pages become R+X. */
static uint8_t *code_pages(void)
{
    uint8_t *p = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    return p;
}

static void make_exec(uint8_t *p, size_t len)
{
    if (mprotect(p, len, PROT_READ | PROT_EXEC)) {
        perror("mprotect");
        exit(1);
    }
    /* riscv_flush_icache(start, end, flags) */
    syscall(259, p, p + len, 0);
}

/* The guest-physical frame of a page of ours (pagemap bits 54:0), or 0. */
static uint64_t pfn(void *va)
{
    uint64_t e = 0;
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd >= 0) {
        pread(fd, &e, sizeof(e), ((uintptr_t)va / PAGE) * sizeof(e));
        close(fd);
    }
    return (e >> 63) ? (e & ((1ULL << 55) - 1)) : 0;
}

static void put16(uint8_t *at, uint16_t v)
{
    memcpy(at, &v, 2);
}

static uintptr_t call(void *code, volatile void *a1_value)
{
    register uintptr_t a0 asm("a0") = 0;
    register volatile void *a1 asm("a1") = a1_value;
    asm volatile("jalr ra, 0(%2)" : "+r"(a0) : "r"(a1), "r"(code) : "ra", "memory");
    return a0;
}

static volatile uint32_t *plic(void)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("/dev/mem");
        exit(1);
    }
    void *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, PLIC_PADDR);
    if (p == MAP_FAILED) {
        perror("mmap /dev/mem");
        exit(1);
    }
    return p;
}

static int t_wfi(long n)
{
    volatile long done = 0;
    catch(SIGILL);
    last_sig = 0;
    double t0 = now();
    if (sigsetjmp(env, 1) == 0) {
        for (long i = 0; i < n; i++) {
            asm volatile("wfi");
            done++;
        }
    }
    double dt = now() - t0;
    if (last_sig) {
        printf("HYPTEST wfi: signal %d at pc %p after %ld WFIs\n", last_sig, (void *)sig_pc, (long)done);
        return last_sig == SIGILL && done == 0 ? 0 : 1;
    }
    printf("HYPTEST wfi: FAIL: %ld user-mode WFIs completed in %.3f s\n", n, dt);
    return 1;
}

static int t_wfi_straddle(void)
{
    uint8_t *p = code_pages();
    uint8_t *at = p + PAGE - 2;
    put16(at, INSN_WFI & 0xffff);
    put16(at + 2, INSN_WFI >> 16);
    put16(at + 4, INSN_C_JR_RA);
    make_exec(p, 2 * PAGE);
    printf("HYPTEST wfi-straddle: pages %p and %p are guest-physical 0x%llx and 0x%llx\n", (void *)p,
           (void *)(p + PAGE), (unsigned long long)pfn(p) * PAGE, (unsigned long long)pfn(p + PAGE) * PAGE);
    catch(SIGILL);
    catch(SIGSEGV);
    last_sig = 0;
    if (sigsetjmp(env, 1) == 0) {
        call(at, NULL);
        printf("HYPTEST wfi-straddle: FAIL: user-mode WFI at %p completed\n", (void *)at);
        return 1;
    }
    int ok = last_sig == SIGILL && sig_pc == (uintptr_t)at;
    printf("HYPTEST wfi-straddle: WFI at %p (halves on two pages): signal %d at pc %p: %s\n",
           (void *)at, last_sig, (void *)sig_pc, ok ? "as expected" : "UNEXPECTED");
    return ok ? 0 : 1;
}

static int t_ill_straddle(void)
{
    uint8_t *p = code_pages();
    uint8_t *at = p + PAGE - 2;
    put16(at, INSN_CUSTOM0 & 0xffff);
    put16(at + 2, INSN_CUSTOM0 >> 16);
    put16(at + 4, INSN_C_JR_RA);
    make_exec(p, 2 * PAGE);
    catch(SIGILL);
    catch(SIGSEGV);
    last_sig = 0;
    if (sigsetjmp(env, 1) == 0) {
        call(at, NULL);
        printf("HYPTEST ill-straddle: FAIL: the illegal instruction at %p completed\n", (void *)at);
        return 1;
    }
    int ok = last_sig == SIGILL && sig_pc == (uintptr_t)at;
    printf("HYPTEST ill-straddle: instruction at %p (halves on two pages): signal %d at pc %p: %s\n",
           (void *)at, last_sig, (void *)sig_pc, ok ? "as expected" : "UNEXPECTED");
    return ok ? 0 : 1;
}

static int t_segv_straddle(void)
{
    uint8_t *p = code_pages();
    uint8_t *at = p + PAGE - 2;
    put16(at, INSN_LW & 0xffff);
    put16(at + 2, INSN_LW >> 16);
    put16(at + 4, INSN_C_JR_RA);
    make_exec(p, 2 * PAGE);
    catch(SIGSEGV);
    last_sig = 0;
    if (sigsetjmp(env, 1) == 0) {
        call(at, (volatile void *)0x10);
        printf("HYPTEST segv-straddle: FAIL: the load from 0x10 completed\n");
        return 1;
    }
    int ok = last_sig == SIGSEGV && sig_pc == (uintptr_t)at && sig_addr == 0x10;
    printf("HYPTEST segv-straddle: lw at %p (halves on two pages) from 0x10: signal %d at pc %p, address %p: %s\n",
           (void *)at, last_sig, (void *)sig_pc, (void *)sig_addr, ok ? "as expected" : "UNEXPECTED");
    return ok ? 0 : 1;
}

static int t_mmio32(void)
{
    volatile uint32_t *r = plic();
    uint32_t direct = r[PLIC_ENABLE_CTX1 / 4];
    uint8_t *p = code_pages();
    uint8_t *at = p + PAGE - 2;
    put16(at, INSN_LW & 0xffff);
    put16(at + 2, INSN_LW >> 16);
    put16(at + 4, INSN_C_JR_RA);
    make_exec(p, 2 * PAGE);
    uintptr_t v = call(at, (volatile uint8_t *)r + PLIC_ENABLE_CTX1);
    printf("HYPTEST mmio32: lw at %p straddling two pages read 0x%lx, direct read 0x%x: %s\n",
           (void *)at, (unsigned long)v, direct, v == direct ? "match" : "MISMATCH");
    return v == direct ? 0 : 1;
}

static int t_mmio16(void)
{
    volatile uint32_t *r = plic();
    uint32_t direct = r[PLIC_ENABLE_CTX1 / 4];
    uint8_t *p = code_pages();
    uint8_t *at = p + PAGE - 2;
    put16(at, INSN_C_LW);
    make_exec(p, PAGE);
    if (munmap(p + PAGE, PAGE)) {
        perror("munmap");
        return 1;
    }
    catch(SIGSEGV);
    if (sigsetjmp(env, 1) == 0) {
        call(at, (volatile uint8_t *)r + PLIC_ENABLE_CTX1);
        printf("HYPTEST mmio16: FAIL: returned from code that runs into an unmapped page\n");
        return 1;
    }
    int ok = last_sig == SIGSEGV && sig_pc == (uintptr_t)(p + PAGE) && sig_a0 == direct;
    printf("HYPTEST mmio16: c.lw at %p (last halfword, next page unmapped) loaded 0x%lx (direct 0x%x), "
           "then signal %d at pc %p: %s\n", (void *)at, (unsigned long)sig_a0, direct, last_sig,
           (void *)sig_pc, ok ? "as expected" : "UNEXPECTED");
    return ok ? 0 : 1;
}

/* cbo.<op> (a0): MISC-MEM, funct3 2, rs1 a0, imm = 0 inval, 1 clean, 2 flush, 4 zero */
static void cbo(uint32_t insn_imm, void *block)
{
    register void *a0 asm("a0") = block;
    switch (insn_imm) {
    case 0: asm volatile(".word 0x0005200f" :: "r"(a0) : "memory"); break;
    case 1: asm volatile(".word 0x0015200f" :: "r"(a0) : "memory"); break;
    case 2: asm volatile(".word 0x0025200f" :: "r"(a0) : "memory"); break;
    case 4: asm volatile(".word 0x0045200f" :: "r"(a0) : "memory"); break;
    }
}

static int t_cbo(void)
{
    static uint8_t buf[256] __attribute__((aligned(64)));
    static const struct { const char *name; uint32_t imm; } ops[] = {
        { "cbo.zero", 4 }, { "cbo.clean", 1 }, { "cbo.flush", 2 }, { "cbo.inval", 0 },
    };
    catch(SIGILL);
    for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        memset(buf, 0xff, sizeof(buf));
        last_sig = 0;
        if (sigsetjmp(env, 1) == 0) {
            cbo(ops[i].imm, buf + 64);
        }
        if (last_sig) {
            printf("HYPTEST cbo: %s: signal %d at pc %p\n", ops[i].name, last_sig, (void *)sig_pc);
            continue;
        }
        int zeroed = 0, other = 0;
        for (int j = 0; j < 256; j++) {
            if (j >= 64 && j < 128) {
                zeroed += buf[j] == 0;
            } else {
                other += buf[j] != 0xff;
            }
        }
        printf("HYPTEST cbo: %s: executed; block bytes now zero: %d/64, bytes outside changed: %d\n",
               ops[i].name, zeroed, other);
    }
    return 0;
}

static int t_vu_csr(void)
{
    catch(SIGILL);
    last_sig = 0;
    if (sigsetjmp(env, 1) == 0) {
        uintptr_t v;
        asm volatile("csrr %0, sstatus" : "=r"(v));
        printf("HYPTEST vu-csr: FAIL: user-mode csrr sstatus read 0x%lx\n", (unsigned long)v);
        return 1;
    }
    printf("HYPTEST vu-csr: csrr sstatus from user mode: signal %d at pc %p\n", last_sig, (void *)sig_pc);
    return last_sig == SIGILL ? 0 : 1;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "wfi")) {
        return t_wfi(argc >= 3 ? atol(argv[2]) : 100000);
    } else if (argc >= 2 && !strcmp(argv[1], "wfi-straddle")) {
        return t_wfi_straddle();
    } else if (argc >= 2 && !strcmp(argv[1], "ill-straddle")) {
        return t_ill_straddle();
    } else if (argc >= 2 && !strcmp(argv[1], "segv-straddle")) {
        return t_segv_straddle();
    } else if (argc >= 2 && !strcmp(argv[1], "mmio32")) {
        return t_mmio32();
    } else if (argc >= 2 && !strcmp(argv[1], "mmio16")) {
        return t_mmio16();
    } else if (argc >= 2 && !strcmp(argv[1], "cbo")) {
        return t_cbo();
    } else if (argc >= 2 && !strcmp(argv[1], "vu-csr")) {
        return t_vu_csr();
    }
    fprintf(stderr, "usage: hyptest wfi <n> | wfi-straddle | ill-straddle | segv-straddle | mmio32 | mmio16 | cbo | vu-csr\n");
    return 2;
}
