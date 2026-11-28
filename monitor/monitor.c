/* SPDX-License-Identifier: Apache-2.0
 * Original experimental Spark firmware laboratory monitor.
 */
#include "nor.h"
#include "fan.h"
#include "spbm.h"
#include "ffa_memory.h"

typedef unsigned long u64;
typedef unsigned int u32;
typedef unsigned short u16;
#define READ(reg)                                                                                  \
    ({                                                                                             \
        u64 x;                                                                                     \
        __asm__ volatile("mrs %0, " #reg : "=r"(x));                                               \
        x;                                                                                         \
    })
#define WRITE(reg, x) __asm__ volatile("msr " #reg ", %0" ::"r"((u64)(x)) : "memory")
/* The SCR_EL3 this profile presents, including the enables for the newer system registers a current
 * Linux kernel programs in its early boot. Without them each write traps to EL3, and an EL3 that
 * does not answer it aborts the boot:
 *
 *   25 ENSCXT    SCXTNUM_EL0/EL1 (per-task context numbers)
 *   27 FGTEN     the fine-grained trap registers
 *   38 HXEN      HCRX_EL2
 *   39 GCSEN     GCSCR_EL1 / GCSCRE0_EL1 — guarded control stack
 *   43 TCR2EN    TCR2_EL1
 *   44 SCTLR2En  SCTLR2_EL2
 *   45 PIEN      PIR_EL1 / PIRE0_EL1 — permission indirection
 *
 * The list was found by making the traps name themselves: QEMU logs the register and the controls
 * when an access is routed to EL3 from EL1 with no visible cause. QEMU masks a bit whose feature the
 * CPU lacks, so the set is safe on a model that implements less. They belong in the value itself
 * because the monitor rewrites SCR_EL3 on the first SMC. */
#define SCR ((1UL << 10) | (1UL << 11) | (1UL << 8) | (1UL << 18) | (1UL << 25) | (1UL << 27) | \
             (1UL << 38) | (1UL << 39) | (1UL << 43) | (1UL << 44) | (1UL << 45))
#define SUCCESS 0x84000061UL
#define ERROR 0x84000060UL
#define DIRECT_REQ 0xc400006fUL
#define DIRECT_RESP 0xc4000070UL
static void console_puts(const char *s) {
    while (*s) {
        *(volatile u32 *)0x16a00000 = *s++;
    }
}
static void hex(u64 x) {
    char h[19] = "0x0000000000000000";
    for (int i = 0; i < 16; i++)
        h[17 - i] = "0123456789abcdef"[(x >> (i * 4)) & 15];
    console_puts(h);
}
static void copy(u64 *d, const u64 *s, int count) {
    for (int i = 0; i < count; i++)
        d[i] = s[i];
}
static void clear(u64 *r) {
    for (int i = 0; i < 8; i++)
        r[i] = 0;
}
static void success(u64 *r) {
    clear(r);
    r[0] = SUCCESS;
}
static void unsupported(u64 *r) {
    clear(r);
    r[0] = ERROR;
    r[2] = -1UL;
}
static void ffa_error(u64 *r, int error) {
    clear(r);
    r[0] = ERROR;
    r[2] = (u64)(long)error;
}
struct context {
    u64 r[31], pc, pstate;
    u64 SP_EL0;
    u64 SP_EL1;
    u64 SP_EL2;
    u64 ELR_EL1;
    u64 SPSR_EL1;
    u64 ELR_EL2;
    u64 SPSR_EL2;
    u64 TTBR0_EL1;
    u64 TTBR1_EL1;
    u64 TCR_EL1;
    u64 MAIR_EL1;
    u64 SCTLR_EL1;
    u64 VBAR_EL1;
    u64 CPACR_EL1;
    u64 TTBR0_EL2;
    u64 TCR_EL2;
    u64 MAIR_EL2;
    u64 SCTLR_EL2;
    u64 VBAR_EL2;
    u64 HCR_EL2;
    u64 CPTR_EL2;
    u64 VTTBR_EL2;
    u64 VTCR_EL2;
    u64 TPIDR_EL1;
    u64 TPIDR_EL0;
    u64 TPIDRRO_EL0;
    u64 CNTKCTL_EL1;
    u64 CNTHCTL_EL2;
    u64 CONTEXTIDR_EL1;
    u64 TCR2_EL1, TCR2_EL2;
    u64 PIR_EL1, PIRE0_EL1, PIR_EL2, PIRE0_EL2;
    u64 HCRX_EL2;
    u64 fp[66] __attribute__((aligned(16)));
};
static struct context secure_context, nonsecure_context;
static int ns_started, ns_pending;
static int has_tcr2, has_s1pie, has_hcrx;
#ifdef MONITOR_TRACE
/* Which direct request is waiting for the secure world, so its answer can be logged as a pair
 * with the question it answers. */
static u64 pending_direct;
#endif

/* The parked secondary's mailbox, filled by CPU_ON. Defined in start.S's .data so a core that has not
 * yet run the primary's BSS clear still sees it. */
extern volatile u64 secondary_release, secondary_entry, secondary_context;
static u64 secondary_started;
static u64 ns_rx, ns_tx, sp_rx, sp_tx;
static u64 *sp_hvc_frame;
static u64 shared_address, shared_size;
static struct ffa_memory ns_memory;
static int ns_rx_full, sp_rx_full;

/* Lab RAM only. Monitor stacks and the NOR backing are never message buffers. */
static int guest_buffer(u64 address, u64 size) {
    return size && address >= 0x80100000UL && size <= 0x3ff00000UL &&
           address <= RAM_TOP - size &&
           (address + size <= 0xa0000000UL ||
            address >= NOR_SEED_BASE + 2 * NOR_SIZE + NOR_BLOCK);
}

extern void enter(u64 ignored, u64 arg0);
extern void save_fp(u64 *p);
extern void restore_fp(u64 *p);
#ifdef MONITOR_TRACE
static void trace_context(const char *operation, const struct context *c) {
    console_puts("\nCTX ");
    console_puts(operation);
    console_puts(c == &secure_context ? " secure" : " nonsecure");
    console_puts(" scr=");
    hex(READ(SCR_EL3));
    console_puts(" pc=");
    hex(c->pc);
    console_puts(" pstate=");
    hex(c->pstate);
    console_puts(" vbar1=");
    hex(c->VBAR_EL1);
    console_puts(" live_vbar1=");
    hex(READ(VBAR_EL1));
    console_puts(" vbar2=");
    hex(c->VBAR_EL2);
    console_puts(" sctlr1=");
    hex(c->SCTLR_EL1);
    console_puts(" tcr1=");
    hex(c->TCR_EL1);
    console_puts(" ttbr0=");
    hex(c->TTBR0_EL1);
    console_puts(" hcr2=");
    hex(c->HCR_EL2);
    console_puts(" tcr2_el1=");
    hex(c->TCR2_EL1);
    console_puts(" live_tcr2_el1=");
    hex(has_tcr2 ? READ(S3_0_C2_C0_3) : 0);
    console_puts(" tcr2_el2=");
    hex(c->TCR2_EL2);
    console_puts(" live_tcr2_el2=");
    hex(has_tcr2 ? READ(S3_4_C2_C0_3) : 0);
    console_puts(" pir1=");
    hex(c->PIR_EL1);
    console_puts(" pire0_1=");
    hex(c->PIRE0_EL1);
    console_puts(" pir2=");
    hex(c->PIR_EL2);
    console_puts(" pire0_2=");
    hex(c->PIRE0_EL2);
    console_puts(" hcrx=");
    hex(c->HCRX_EL2);
    console_puts("\n");
}
#endif
static void save(struct context *c, u64 *r) {
    save_fp(c->fp);
    copy(c->r, r, 31);
    c->pc = READ(ELR_EL3);
    c->pstate = READ(SPSR_EL3);
    c->SP_EL0 = READ(SP_EL0);
    c->SP_EL1 = READ(SP_EL1);
    c->SP_EL2 = READ(SP_EL2);
    c->ELR_EL1 = READ(ELR_EL1);
    c->SPSR_EL1 = READ(SPSR_EL1);
    c->ELR_EL2 = READ(ELR_EL2);
    c->SPSR_EL2 = READ(SPSR_EL2);
    c->TTBR0_EL1 = READ(TTBR0_EL1);
    c->TTBR1_EL1 = READ(TTBR1_EL1);
    c->TCR_EL1 = READ(TCR_EL1);
    c->MAIR_EL1 = READ(MAIR_EL1);
    c->SCTLR_EL1 = READ(SCTLR_EL1);
    c->VBAR_EL1 = READ(VBAR_EL1);
    c->CPACR_EL1 = READ(CPACR_EL1);
    c->TTBR0_EL2 = READ(TTBR0_EL2);
    c->TCR_EL2 = READ(TCR_EL2);
    c->MAIR_EL2 = READ(MAIR_EL2);
    c->SCTLR_EL2 = READ(SCTLR_EL2);
    c->VBAR_EL2 = READ(VBAR_EL2);
    c->HCR_EL2 = READ(HCR_EL2);
    c->CPTR_EL2 = READ(CPTR_EL2);
    c->VTTBR_EL2 = READ(VTTBR_EL2);
    c->VTCR_EL2 = READ(VTCR_EL2);
    c->TPIDR_EL1 = READ(TPIDR_EL1);
    c->TPIDR_EL0 = READ(TPIDR_EL0);
    c->TPIDRRO_EL0 = READ(TPIDRRO_EL0);
    c->CNTKCTL_EL1 = READ(CNTKCTL_EL1);
    c->CNTHCTL_EL2 = READ(CNTHCTL_EL2);
    c->CONTEXTIDR_EL1 = READ(CONTEXTIDR_EL1);
    /* This QEMU model keeps one copy per EL, not per security state. Linux enables PIE;
     * applying its permission indices to STMM's legacy descriptors denies execution on return. */
    if (has_tcr2) {
        c->TCR2_EL1 = READ(S3_0_C2_C0_3);
        c->TCR2_EL2 = READ(S3_4_C2_C0_3);
    }
    if (has_s1pie) {
        c->PIR_EL1 = READ(S3_0_C10_C2_3);
        c->PIRE0_EL1 = READ(S3_0_C10_C2_2);
        c->PIR_EL2 = READ(S3_4_C10_C2_3);
        c->PIRE0_EL2 = READ(S3_4_C10_C2_2);
    }
    if (has_hcrx)
        c->HCRX_EL2 = READ(S3_4_C1_C2_2);
#ifdef MONITOR_TRACE
    trace_context("save", c);
#endif
}
static void restore(struct context *c, u64 *r) {
    WRITE(SCTLR_EL2, READ(SCTLR_EL2) & ~1UL);
    WRITE(SCTLR_EL1, READ(SCTLR_EL1) & ~1UL);
    __asm__ volatile("isb");
    WRITE(SP_EL0, c->SP_EL0);
    WRITE(SP_EL1, c->SP_EL1);
    WRITE(SP_EL2, c->SP_EL2);
    WRITE(ELR_EL1, c->ELR_EL1);
    WRITE(SPSR_EL1, c->SPSR_EL1);
    WRITE(ELR_EL2, c->ELR_EL2);
    WRITE(SPSR_EL2, c->SPSR_EL2);
    /* Restore the permission interpretation and its tables while both MMUs are off. Do not
     * mask the feature in SCR_EL3: the normal world's saved PIE configuration must survive. */
    if (has_tcr2) {
        WRITE(S3_0_C2_C0_3, c->TCR2_EL1);
        WRITE(S3_4_C2_C0_3, c->TCR2_EL2);
    }
    if (has_s1pie) {
        WRITE(S3_0_C10_C2_3, c->PIR_EL1);
        WRITE(S3_0_C10_C2_2, c->PIRE0_EL1);
        WRITE(S3_4_C10_C2_3, c->PIR_EL2);
        WRITE(S3_4_C10_C2_2, c->PIRE0_EL2);
    }
    if (has_hcrx)
        WRITE(S3_4_C1_C2_2, c->HCRX_EL2);
    WRITE(TTBR0_EL1, c->TTBR0_EL1);
    WRITE(TTBR1_EL1, c->TTBR1_EL1);
    WRITE(TCR_EL1, c->TCR_EL1);
    WRITE(MAIR_EL1, c->MAIR_EL1);
    WRITE(VBAR_EL1, c->VBAR_EL1);
    WRITE(CPACR_EL1, c->CPACR_EL1);
    WRITE(TTBR0_EL2, c->TTBR0_EL2);
    WRITE(TCR_EL2, c->TCR_EL2);
    WRITE(MAIR_EL2, c->MAIR_EL2);
    WRITE(VBAR_EL2, c->VBAR_EL2);
    WRITE(HCR_EL2, c->HCR_EL2);
    WRITE(CPTR_EL2, c->CPTR_EL2);
    WRITE(VTTBR_EL2, c->VTTBR_EL2);
    WRITE(VTCR_EL2, c->VTCR_EL2);
    WRITE(TPIDR_EL1, c->TPIDR_EL1);
    WRITE(TPIDR_EL0, c->TPIDR_EL0);
    WRITE(TPIDRRO_EL0, c->TPIDRRO_EL0);
    WRITE(CNTKCTL_EL1, c->CNTKCTL_EL1);
    WRITE(CNTHCTL_EL2, c->CNTHCTL_EL2);
    WRITE(CONTEXTIDR_EL1, c->CONTEXTIDR_EL1);

    WRITE(SCTLR_EL1, c->SCTLR_EL1);
    WRITE(SCTLR_EL2, c->SCTLR_EL2);
    __asm__ volatile("isb;clrex");
    restore_fp(c->fp);
    copy(r, c->r, 31);
    WRITE(ELR_EL3, c->pc);
    WRITE(SPSR_EL3, c->pstate);
#ifdef MONITOR_TRACE
    trace_context("restore", c);
#endif
}
static void yield(u64 *r, int response) {
    sp_hvc_frame = r;
    register u64 x0 __asm__("x0") = 0xc000fffeUL;
    register u64 x1 __asm__("x1") = response;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1)::"x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10",
                       "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
}
static void nor_window_seed(void);

/* In whole-device mode the boot image lives inside the flash: the harness slices it out of the image
 * for the first load, but the loader replays that file on every reset, so without this copy a code
 * byte the firmware programmed would be visible to the first boot and then silently reverted. Copy it
 * out of the live window each time the monitor starts, before the non-secure world runs. */
static void code_from_flash(void) {
#ifdef SPARK_CODE_OFFSET
#if SPARK_CODE_OFFSET + SPARK_CODE_SIZE > NOR_SIZE
#error "the boot image must fit inside the modelled part"
#endif
    const unsigned char *source = (const unsigned char *)NOR_LIVE_BASE + SPARK_CODE_OFFSET;
    unsigned char *destination = (unsigned char *)0x80800000UL;
    unsigned long words = SPARK_CODE_SIZE / 8, tail = SPARK_CODE_SIZE % 8, i;
    for (i = 0; i < words; i++)
        ((unsigned long long *)destination)[i] = ((const unsigned long long *)source)[i];
    for (i = words * 8; i < words * 8 + tail; i++)
        destination[i] = source[i];
#endif
}

/* What Standalone MM's entry point is told its memory is, in bytes: the extent its core then serves
 * its drivers and its pool from, above the package's first page. The board's partition manager gives
 * it 0x6a0000, which ends the memory where the manifest's page tables begin, so every driver image
 * lands where it does on the board. The lab's original value, 0x680000, put them all 0x20000 lower;
 * build_monitor.py's mm_memory selects it again. */
#ifndef SPARK_MM_MEM_SIZE
#define SPARK_MM_MEM_SIZE 0x6a0000UL
#endif

void boot(void) {
#ifdef SPARK_NOR_POLICY_OPEN
    nor_set_policy_armed(0);
#endif
#ifdef SPARK_GWDT_TIMEOUT_MS
    /* A board BL31 hands the non-secure world a watchdog that already carries a timeout, so the
     * firmware's own "enable" (WCS=1, no WOR write) starts a real interval rather than a
     * zero-length one. Arm WOR here and leave WCS clear: enabling stays the firmware's decision.
     */
    {
        unsigned long long ticks = (unsigned long long)SPARK_GWDT_TIMEOUT_MS * 1000000ULL;
        *(volatile u32 *)(0x1c042000UL + 0x08) = (u32)ticks;
        *(volatile u32 *)(0x1c042000UL + 0x0c) = (u32)(ticks >> 32);
    }
#endif
    nor_window_seed();
    code_from_flash();
    console_puts("\nMON: boot STMM\n");
    *(volatile u32 *)0x06880014 = 0;
    WRITE(SCR_EL3, SCR);
    u64 mmfr3 = READ(S3_0_C0_C7_3);  /* ID_AA64MMFR3_EL1 */
    has_tcr2 = (mmfr3 & 15) != 0;
    has_s1pie = ((mmfr3 >> 8) & 15) != 0;
    has_hcrx = ((READ(ID_AA64MMFR1_EL1) >> 40) & 15) != 0;
    WRITE(HCR_EL2, 1UL << 31);
    WRITE(CPTR_EL2, 0);
    WRITE(VBAR_EL2, READ(VBAR_EL3));
    WRITE(SP_EL2, 0x800e0000);
    WRITE(SCTLR_EL1, 0x30d00800);
    WRITE(SP_EL1, 0x93c00000);
    WRITE(ELR_EL3, 0x93a42000);
    WRITE(SPSR_EL3, 0x3c5);
    enter(0, SPARK_MM_MEM_SIZE);
}
/* Registers the secure world answers but does not implement. Keyed by the instruction with its
 * read/write bit and its target register removed, so a write and a later read of the same register
 * find each other. */
typedef struct {
    u32 key;
    u64 value;
    u32 accesses;
} sysreg_entry;
#define SYSREG_ENTRIES 16
static sysreg_entry sysregs[SYSREG_ENTRIES];

/* The register is named by the syndrome, not by the instruction the guest was executing: reading
 * that instruction from EL3 means dereferencing a guest virtual address with translation off, and
 * the abort that caused (FAR at a kernel address, EL3 faulting) is exactly what this avoids. */
static void sysreg_access(u64 *r, u64 esr) {
    u32 iss = (u32)(esr & 0x1ffffffu);
    unsigned op0 = (iss >> 20) & 0x3;
    unsigned op2 = (iss >> 17) & 0x7;
    unsigned op1 = (iss >> 14) & 0x7;
    unsigned crn = (iss >> 10) & 0xf;
    unsigned rt = (iss >> 5) & 0x1f;
    unsigned crm = (iss >> 1) & 0xf;
    int read = (iss >> 0) & 1;
    u32 key = ((u32)op0 << 16) | ((u32)op1 << 12) | ((u32)crn << 8) | ((u32)crm << 4) | op2;
    unsigned target = rt;
    for (int i = 0; i < SYSREG_ENTRIES; i++) {
        if (sysregs[i].key == key || sysregs[i].key == 0) {
            if (sysregs[i].key == 0) {
                sysregs[i].key = key;
                sysregs[i].value = 0;
            }
            if (read) {
                r[target] = sysregs[i].value;
            } else {
                sysregs[i].value = r[target];
            }
            if (sysregs[i].accesses++ == 0) {
                console_puts("\nMON: sysreg answered S");
                hex(op0);
                console_puts("_");
                hex(op1);
                console_puts("_C");
                hex(crn);
                console_puts("_C");
                hex(crm);
                console_puts("_");
                hex(op2);
                console_puts(read ? " read" : " write");
                if (!read) {
                    console_puts(" value=");
                    hex(r[target]);
                }
                console_puts(" hcr=");
                hex(READ(HCR_EL2));
                console_puts(" scr=");
                hex(READ(SCR_EL3));
                console_puts(" cptr3=");
                hex(READ(CPTR_EL3));
                console_puts(" vbar2=");
                hex(READ(VBAR_EL2));
                console_puts(" vbar3=");
                hex(READ(VBAR_EL3));
                console_puts(" esr2=");
                hex(READ(ESR_EL2));
                console_puts(" esr=");
                hex(READ(ESR_EL3));
                console_puts(" spsr=");
                hex(READ(SPSR_EL3));
                console_puts(" cur=");
                hex(READ(CurrentEL));
                console_puts("\n");
            }
            return;
        }
    }
    console_puts("\nMON: sysreg table full esr=");
    hex(esr);
    console_puts("\n");
}

/* Diagnostic builds: one line for each message the normal world relays to Standalone MM. An MM
 * communicate is a GUID, a length, and the message, which for Standalone MM begins with the GUID of
 * the handler it is for. The handler's GUID, the length and the first 0x100 bytes of the message are
 * printed, so that a boot's messages can be read back from the log and sent again by a lab client. */
#ifdef MONITOR_TRACE
static void mm_log(const u64 *r) {
    const unsigned char *m = (const unsigned char *)r[5];
    unsigned long length;
    int shown;
    if (!guest_buffer(r[5], 24))
        return;
    length = *(const unsigned long *)(m + 16);
    if (!guest_buffer(r[5] + 24, length))
        return;
    shown = length < 0x100 ? (int)length : 0x100;
    console_puts("\nMM-IN ");
    for (int i = 0; i < 16; i++) {             /* the header's GUID: the handler the message is for */
        char h[3] = {"0123456789abcdef"[m[i] >> 4], "0123456789abcdef"[m[i] & 15], 0};
        console_puts(h);
    }
    console_puts(" ");
    for (int i = 0; i < shown; i++) {
        char h[3] = {"0123456789abcdef"[m[24 + i] >> 4], "0123456789abcdef"[m[24 + i] & 15], 0};
        console_puts(h);
    }
    console_puts(" len=");
    hex(length);
}
#endif

static void logcall(u64 *r, u64 level, u64 esr) {
    console_puts("\nMON: EL");
    hex(level);
    console_puts(" pc=");
    hex(level == 3 ? READ(ELR_EL3) : READ(ELR_EL2));
    console_puts(" esr=");
    hex(esr);
    for (int i = 0; i < 8; i++) {
        console_puts(" ");
        hex(r[i]);
    }
    /* The instruction that trapped, so a system-register access can be named rather than guessed,
     * and the trap controls that would explain a system-register trap at all. */
    console_puts(" elr=");
    hex(level == 3 ? READ(ELR_EL3) : READ(ELR_EL2));
    console_puts(" scr=");
    hex(READ(SCR_EL3));
    console_puts(" cptr3=");
    hex(READ(CPTR_EL3));
    console_puts(" hcr=");
    hex(READ(HCR_EL2));
    console_puts(" cptr2=");
    hex(READ(CPTR_EL2));
    console_puts(" sctlr1=");
    hex(READ(SCTLR_EL1));
    console_puts(" spsr3=");
    hex(READ(SPSR_EL3));
    console_puts("\n");
}
/* The RTC the firmware reads starts at the base the harness pins, so two runs that were told to
 * share a clock really do: -DRTC_BASE carries --rtc-base through to this service. */
#ifndef RTC_BASE
#define RTC_BASE 946684800UL
#endif
/* Seed the live window from the loader's copy, once per machine.
 *
 * The latch alone would not be enough: it lives in RAM the guest can write, so a guest that cleared it
 * could force a re-seed from the loader's copy — which QEMU restores on every reset — and silently
 * discard the flash it had already programmed. The window is therefore also required to look
 * uninitialised: QEMU hands a fresh machine zeroed RAM, and an erased part reads 0xff. A guest that wants the seed to run has to erase the
 * whole live window first, which is a power it already has through the flash service. */
static int nor_window_blank(const unsigned char *window) {
    /* Uniform, not "each byte is 0x00 or 0xff": a window holding a programmed zero among erased
     * bytes is a part with something written on it, and seeding over that would undo the write. */
    unsigned char first = window[0];
    if (first != 0xff && first != 0x00)
        return 0;
    for (unsigned long i = 1; i < NOR_SIZE; i++)
        if (window[i] != first)
            return 0;
    return 1;
}

static void nor_window_seed(void) {
    u64 *state = (u64 *)NOR_STATE_BASE;
    unsigned char *seed = (unsigned char *)NOR_SEED_BASE, *live = (unsigned char *)NOR_LIVE_BASE;
    if (*state == NOR_SEEDED || !nor_window_blank(live))
        return;
    for (unsigned long i = 0; i < NOR_SIZE; i++)
        live[i] = seed[i];
    *state = NOR_SEEDED;
}

static u64 rtc_seconds = RTC_BASE, rtc_counter;
static unsigned bcd(unsigned value) { return ((value / 10) << 4) | (value % 10); }
static unsigned unbcd(unsigned value) { return (value >> 4) * 10 + (value & 15); }
static unsigned days_in_month(unsigned y, unsigned m) {
    static const unsigned days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return days[m - 1] + (m == 2 && !(y % 4) && (y % 100 || !(y % 400)));
}
static u64 rtc_now(void) {
    return rtc_seconds + (READ(CNTPCT_EL0) - rtc_counter) / READ(CNTFRQ_EL0);
}
static u64 rtc_bcd(void) {
    u64 n = rtc_now(), days = n / 86400;
    unsigned y = 1970, m = 1;
    while (days >= 365 + (!(y % 4) && (y % 100 || !(y % 400)))) {
        days -= 365 + (!(y % 4) && (y % 100 || !(y % 400)));
        y++;
    }
    while (days >= days_in_month(y, m)) {
        days -= days_in_month(y, m);
        m++;
    }
    return bcd(n % 60) | (u64)bcd(n / 60 % 60) << 8 | (u64)bcd(n / 3600 % 24) << 16 |
           (u64)bcd(days + 1) << 24 | (u64)bcd(m) << 32 | (u64)bcd(y - 2000) << 40;
}
static int rtc_set(u64 packed) {
    unsigned y = 2000 + unbcd(packed >> 8 & 255), m = unbcd(packed >> 24 & 255),
             d = unbcd(packed >> 32 & 255), h = unbcd(packed >> 40 & 255),
             min = unbcd(packed >> 48 & 255), sec = unbcd(packed >> 56 & 255);
    if (m < 1 || m > 12 || d < 1 || d > days_in_month(y, m) || h > 23 || min > 59 || sec > 59)
        return 0;
    u64 days = 0;
    for (unsigned i = 1970; i < y; i++)
        days += 365 + (!(i % 4) && (i % 100 || !(i % 400)));
    for (unsigned i = 1; i < m; i++)
        days += days_in_month(y, i);
    rtc_seconds = (days + d - 1) * 86400 + h * 3600 + min * 60 + sec;
    rtc_counter = READ(CNTPCT_EL0);
    return 1;
}
static int rtc_service(u64 *r) {
    u64 data = 0;
    if (r[2] == 0x20418532a0634a88UL && r[3] == 0x46a5a008c0eeaa83UL) {
        u64 request = r[4];
        if (request == 0x10600078e0cUL)
            data = 0;
        else if (request == 0x6060007880cUL)
            data = rtc_bcd();
        else
            return 0;
    } else if (r[2] == 0xea4693b5ed63ea23UL && r[3] == 0x2fe988df248927b0UL) {
        if ((r[4] & 255) != 3 || !rtc_set(r[4]))
            return 0;
    } else
        return 0;
    u64 endpoint = r[1];
    for (int i = 0; i < 18; i++)
        r[i] = 0;
    r[0] = 0xc400008e;
    r[1] = ((endpoint & 0xffff) << 16) | ((endpoint >> 16) & 0xffff);
    r[4] = data;
    return 1;
}
/* PSCI. Two answers have to be truthful before a caller will believe anything else: how many CPUs
 * this model has, and which of them are running. SPARK_CPU_COUNT comes from the profile's -smp, so a
 * one-CPU build reports one CPU rather than guessing.
 *
 * CPU_ON publishes the parked secondary's entry and context and releases it once.
 * CPU_OFF returns DENIED: a retired core cannot be restarted by this one-shot model.
 * PSCI_FEATURES advertises only the queries this monitor reports as supported.
 */
#ifndef SPARK_CPU_COUNT
#define SPARK_CPU_COUNT 1
#endif
#define PSCI_AFFINITY_ON   0
#define PSCI_AFFINITY_OFF  1
#define PSCI_INVALID_PARAMETERS 0xfffffffeUL
#define PSCI_NOT_SUPPORTED 0xffffffffUL
#define PSCI_DENIED        0xfffffffdUL
#define PSCI_ALREADY_ON    0xfffffffbUL

/* SMCCC TRNG 1.0 backed by QEMU RNDR and its host CSPRNG. */
static int trng_supported(u32 fid) {
    return fid == 0x84000050 || fid == 0x84000051 || fid == 0x84000052 ||
           fid == 0x84000053 || fid == 0xc4000053;
}
static void trng(u64 *r, u32 fid) {
    u64 request = fid == 0xc4000053 ? r[1] : (u32)r[1];
    for (int i = 0; i < 4; i++)
        r[i] = 0;
    if (!(READ(ID_AA64ISAR0_EL1) >> 60)) {
        r[0] = -1UL;
        return;
    }
    if (fid == 0x84000050) {
        r[0] = 0x10000;
        return;
    }
    if (fid == 0x84000051) {
        r[0] = trng_supported((u32)request) ? 0 : -1UL;
        return;
    }
    if (fid == 0x84000052) {
        /* Independent lab UUID, not a vendor entropy-service identity. */
        r[0] = 0x11f121ff; r[1] = 0x4713da74;
        r[2] = 0xafac5a92; r[3] = 0xe451ab87;
        return;
    }
    unsigned width = fid == 0xc4000053 ? 64 : 32;
    if (!request || request > width * 3) {
        r[0] = -2UL;
        return;
    }
    unsigned part = 0;
    while (request) {
        u64 entropy;
        unsigned available;
        __asm__ volatile("mrs %0, S3_3_C2_C4_0; cset %w1, ne"
                         : "=r"(entropy), "=r"(available) :: "cc");
        if (!available) {
            for (int i = 1; i < 4; i++)
                r[i] = 0;
            r[0] = -3UL;
            return;
        }
        unsigned bits = request > width ? width : request;
        r[3 - part] = bits == 64 ? entropy : entropy & ((1UL << bits) - 1);
        request -= bits;
        part++;
    }
}

#ifdef SPARK_FFA_EC
/* Linux's FF-A 1.2 discovery path. Keep the firmware's UUID-filtered STMM
 * query on the existing path; publish only services actually implemented here. */
static int ec_discovery(u64 *r)
{
    if (r[0] == 0x84000064) {
        u32 feature = r[1];
        switch (feature) {
        case 0x84000063: case 0x84000064: case 0x84000065:
        case 0xc4000066: case 0x84000067: case 0x84000068:
        case 0x84000069: case DIRECT_REQ: case DIRECT_RESP:
        case 0xc400008d: case 0xc400008e:
            if (r[2] || r[3] || r[4] || r[5] || r[6] || r[7])
                ffa_error(r, FFA_INVALID_PARAMETERS);
            else {
                success(r);
                if (feature == 0xc4000066)
                    r[2] = 1UL << 16; /* 4 KiB minimum and maximum. */
            }
            return 1;
        default:
            return 0; /* Existing memory features, or explicit NOT_SUPPORTED. */
        }
    }
    if (r[0] != 0x84000068)
        return 0;
    int all = !(r[1] || r[2] || r[3] || r[4]);
    int packet = r[1] == 0x804db078 && r[2] == 0x86491dd2 &&
                 r[3] == 0x7b46cb8a && r[4] == 0xc57a2460;
    if (!all && !packet)
        return 0;
    unsigned count = all ? 2 : 1;
    if ((r[5] & ~1UL) || r[6] || r[7]) {
        ffa_error(r, FFA_INVALID_PARAMETERS);
        return 1;
    }
    if (!(r[5] & 1)) {
        if (!ns_rx) {
            ffa_error(r, FFA_DENIED);
            return 1;
        }
        if (ns_rx_full) {
            ffa_error(r, FFA_BUSY);
            return 1;
        }
        u32 *data = (u32 *)ns_rx;
        const u32 descriptors[] = {
            0x00018003, 0x0109, 0x804db078, 0x86491dd2, 0x7b46cb8a, 0xc57a2460,
            0x00018004, 0x0603, 0x9b12fb8a, 0x6047ca64, 0x88c81886, 0x4a6caa4c,
        };
        for (unsigned i = 0; i < count * 6; i++)
            data[i] = descriptors[i];
        ns_rx_full = 1;
        __asm__ volatile("dsb sy" ::: "memory");
    }
#ifdef MONITOR_TRACE
    console_puts("\nFFA-EC partition count=");
    hex(count);
    console_puts(" count-only=");
    hex(r[5] & 1);
    console_puts(" packet=0x8003 properties=0x0109 UUID=78b04d80-d21d-4986-8acb-467b60247ac5\n");
#endif
    success(r);
    r[2] = count;
    r[3] = 24;
    return 1;
}
#endif

void handle(u64 *r, u64 level) {
    u64 esr = level == 3 ? READ(ESR_EL3) : READ(ESR_EL2);
    u32 fid = r[0];
    int ns = level == 3 && (READ(SCR_EL3) & 1);
#ifdef MONITOR_TRACE
    if (esr >> 26 == 0x17 || esr >> 26 == 0x16) {
        console_puts("\nSMC fid=");
        hex(fid);
        console_puts(" ns=");
        hex(ns);
        console_puts(" a1=");
        hex(r[1]);
        console_puts(" a2=");
        hex(r[2]);
        console_puts(" elr=");
        hex(level == 3 ? READ(ELR_EL3) : READ(ELR_EL2));
    }
#endif
    if (fid == 0xc400008a && esr >> 26 == 0x16) {
        u64 n = r[1];
        if (n > 48)
            n = 48;
        for (u64 i = 0; i < n; i++)
            *(volatile u32 *)0x16a00000 = (r[2 + i / 8] >> (8 * (i % 8))) & 255;
        r[0] = 0;
        return;
    }
    if (esr >> 26 == 0x18) {
        /* A system-register access this secure world answers rather than implements: the value a
         * read returns is what the non-secure world last wrote, and zero before that. That is what
         * an unimplemented optional feature looks like from the caller's side, it keeps the boot
         * moving, and every access is named once in the log so the list of registers a faithful
         * model would need is written down rather than guessed. */
        u64 elr = level == 3 ? READ(ELR_EL3) : READ(ELR_EL2);
        sysreg_access(r, esr);
        if (level == 3)
            WRITE(ELR_EL3, elr + 4);
        else
            WRITE(ELR_EL2, elr + 4);
        return;
    }
    if (esr >> 26 != 0x17 && esr >> 26 != 0x16) {
        logcall(r, level, esr);
        console_puts("MON: abort FAR=");
        hex(level == 3 ? READ(FAR_EL3) : READ(FAR_EL2));
        for (;;) {
        }
    }
    if (level == 3 && !ns && fid == 0xc000fffe) {
        save(&secure_context, r);
        if (!ns_started) {
            ns_started = 1;
            console_puts("MON: enter Spark UEFI\n");
            WRITE(SCR_EL3, SCR | 1);
            WRITE(HCR_EL2, 1UL << 31);
            WRITE(CPTR_EL2, 0);
            WRITE(SCTLR_EL2, 0x30c50830);
            WRITE(SP_EL2, 0x800d0000);
            WRITE(ELR_EL3, 0x80800000);
            WRITE(SPSR_EL3, 0x3c9);
            for (int i = 0; i < 31; i++)
                r[i] = 0;
            r[0] = 0x80010000;
        } else if (ns_pending) {
            copy(nonsecure_context.r, sp_hvc_frame, 8);
            WRITE(SCR_EL3, SCR | 1);
#ifdef MONITOR_TRACE
            /* What is about to be returned to: the resume address is the one value a stall after
             * the handover depends on, and the guest's own PC cannot be read once it is lost. */
            console_puts("\nRELAY-OUT pc=");
            hex(nonsecure_context.pc);
            console_puts(" w=");
            for (int i = 0; i < 8; i++) {
                hex(nonsecure_context.r[i]);
                console_puts(",");
            }
            /* Print the MM header/prefix to inspect framing, not a service verdict:
             * this 32-byte capture does not reach the variable-service ReturnStatus. */
            if (nonsecure_context.r[5] && guest_buffer(nonsecure_context.r[5], 32)) {
                const unsigned char *b = (const unsigned char *)nonsecure_context.r[5];
                console_puts(" buf=");
                for (int i = 0; i < 32; i++) {
                    hex(b[i]);
                    console_puts(" ");
                }
            }
#endif
            restore(&nonsecure_context, r);
            ns_pending = 0;
#ifdef MONITOR_TRACE
            if (pending_direct) {
                console_puts("\nDIRECT_RESP fid=");
                hex(pending_direct);
                console_puts(" a0=");
                hex(r[0]);
                console_puts(" a1=");
                hex(r[1]);
                console_puts(" a2=");
                hex(r[2]);
                console_puts(" a3=");
                hex(r[3]);
                pending_direct = 0;
            }
#endif
        } else {
            console_puts("MON: bad secure yield\n");
            for (;;) {
            }
        }
        return;
    }
#ifdef SPARK_FFA_EC
    if (ns && ec_discovery(r))
        return;
    if (ns && (fid == DIRECT_REQ || fid == 0xc400008d)) {
#ifdef MONITOR_TRACE
        u64 request = r[fid == DIRECT_REQ ? 3 : 4];
#endif
        if (fan_packet_request(r)) {
#ifdef MONITOR_TRACE
            console_puts("\nEC-PACKET request=");
            hex(request);
            console_puts(" lower-floor=");
            hex(fan_lower_floor());
            console_puts(fan_lower_floor() == 0xffff ?
                         " duty-source=unset-model-baseline" : " duty-source=inverse-estimate");
            console_puts(" model-duty-percent=");
            hex(fan_duty(0));
            console_puts("/");
            hex(fan_duty_denominator(0));
            console_puts(",");
            hex(fan_duty(1));
            console_puts("/");
            hex(fan_duty_denominator(1));
            console_puts(" model-rpm-estimate=");
            hex(fan_packet_rpm(0));
            console_puts(",");
            hex(fan_packet_rpm(1));
            console_puts("\n");
#endif
            return;
        }
    }
#endif
    if (fid == 0xc400008d && ns && (r[1] & 0xffff) == 0x8003 && rtc_service(r))
        return;
    if (fid == 0xc400008d && ns && fan_request(r))
        return;
    if (spbm_request(r))
        return;
    if (trng_supported(fid)) { trng(r, fid); return; }
    if (fid == 0x84000063) {
        r[0] = 0x10002;
        return;
    }
    if (fid == 0x80000000) {
        r[0] = 0x10002;
        return;
    }
    if (fid == 0x84000000) {
        r[0] = 0x10001;
        return;
    }
    if (fid == 0x8400000a) {
        /* Bit 0: a 32-bit variant is answered. Bit 1: a 64-bit variant is answered. Only the calls
         * this monitor really answers are advertised. */
        u32 feature = (u32)r[1];
        /* Linux asks PSCI whether SMCCC_VERSION exists before enabling its
         * SMCCC 1.2 register transport. Without this, arm_ffa never probes. */
        if (feature == 0x80000000) {
            r[0] = 0;
            return;
        }
        r[0] = (feature == 0x84000004 || feature == 0xc4000004) ? 3 : -1UL;
        return;
    }
    if (fid == 0x84000069) {
        success(r);
        r[2] = ns ? 0 : 0x8004;
        return;
    }
    if (fid == 0xc4000066) {
        u64 pages = r[3];
        if (pages != 1 || (r[1] & 4095) || (r[2] & 4095) || !guest_buffer(r[1], 4096) ||
            !guest_buffer(r[2], 4096) || r[1] == r[2] || (ns ? ns_tx : sp_tx)) {
            unsupported(r);
            return;
        }
        u64 other_tx = ns ? sp_tx : ns_tx, other_rx = ns ? sp_rx : ns_rx;
        u64 start = ns_memory.descriptor[10], end = start + ns_memory.descriptor[11] * 4096;
        if ((ns && (!ffa_ns_buffer(r[1], 4096) || !ffa_ns_buffer(r[2], 4096))) ||
            r[1] == other_tx || r[1] == other_rx || r[2] == other_tx || r[2] == other_rx ||
            (ns_memory.handle && ((r[1] < end && r[1] + 4096 > start) ||
                                  (r[2] < end && r[2] + 4096 > start)))) {
            ffa_error(r, FFA_DENIED);
            return;
        }
        if (ns) {
            ns_tx = r[1];
            ns_rx = r[2];
        } else {
            sp_tx = r[1];
            sp_rx = r[2];
        }
        success(r);
        return;
    }
    if (fid == 0x84000064) {
        u32 feature = r[1];
        int retrieve = feature == 0x84000074 || feature == 0xc4000074;
        if (!ns) {
            /* As the board's partition manager answers Standalone MM: these eleven are supported, direct
             * requests among them, and everything else is refused with the code in w2 alone. The memory
             * retrieve and reclaim this monitor serves to a secure caller are not among them: on the
             * board Standalone MM is told they are not supported. */
            int board = feature == DIRECT_REQ || feature == 0x8400006f ||   /* direct request, both forms */
                        feature == 0xc400008d || feature == 0x8400008d ||   /* direct request 2 */
                        feature == 0xc400008e || feature == 0x8400008e ||   /* direct response 2 */
                        feature == 0xc4000066 || feature == 0x84000066 ||   /* RX/TX map */
                        feature == 0x84000065 || feature == 0xc4000065 ||   /* RX release */
                        feature == 0x84000068 || feature == 0xc4000068 ||   /* partition info */
                        feature == 0x8400006b || feature == 0x8400006d ||   /* message wait; message run */
                        feature == 0x84000073 || feature == 0x84000076 ||   /* memory share, 32-bit; relinquish */
                        feature == 0x84000086 || feature == 0xc4000086;    /* message send 2 */
            if (!board) {
                unsupported(r);
                r[2] = 0xffffffffUL;
            } else if (r[2] || r[3] || r[4] || r[5] || r[6] || r[7])
                ffa_error(r, FFA_INVALID_PARAMETERS);
            else {
                success(r);
                if (feature == 0xc4000066 || feature == 0x84000066)
                    r[2] = 1UL << 16; /* 4 KiB minimum and maximum, as the board answers. */
            }
            return;
        }
        if (ns ? (feature != 0x84000073 && feature != 0xc4000073 && feature != 0x84000077)
               : (!retrieve && feature != 0x84000076 && feature != 0x84000073 && feature != 0x84000077))
            unsupported(r);
        else if ((retrieve ? r[2] & ~2UL : r[2]) || r[3] || r[4] || r[5] || r[6] || r[7])
            ffa_error(r, FFA_INVALID_PARAMETERS);
        else {
            success(r);
            if (retrieve)
                r[2] = 2; /* Non-secure attribute supported in retrieve responses. */
        }
        return;
    }
    if ((fid == 0x84000073 || fid == 0xc4000073) && ns) {
        if (!ns_tx || r[1] != 96 || r[2] != 96 || r[3] || r[4] || r[5] || r[6] || r[7]) {
            ffa_error(r, FFA_INVALID_PARAMETERS);
            return;
        }
        u64 mailboxes[] = {ns_tx, ns_rx, sp_tx, sp_rx};
        int error = ffa_memory_share(&ns_memory, (u64 *)ns_tx, mailboxes);
        if (error)
            ffa_error(r, error);
        else {
            success(r);
            r[2] = (u32)ns_memory.handle;
            r[3] = ns_memory.handle >> 32;
        }
        return;
    }
    if ((fid == 0x84000074 || fid == 0xc4000074) && !ns) {
        if (!sp_tx || !sp_rx || r[1] != 64 || r[2] != 64 || r[3] || r[4] || r[5] || r[6] || r[7]) {
            ffa_error(r, FFA_INVALID_PARAMETERS);
            return;
        }
        if (sp_rx_full) {
            ffa_error(r, FFA_BUSY);
            return;
        }
        int error = ffa_memory_retrieve(&ns_memory, (u64 *)sp_tx, (u64 *)sp_rx);
        if (error)
            ffa_error(r, error);
        else {
            sp_rx_full = 1;
            clear(r);
            r[0] = 0x84000075;
            r[1] = r[2] = 96;
        }
        return;
    }
    if (fid == 0x84000076 && !ns) {
        if (!sp_tx || r[1] || r[2] || r[3] || r[4] || r[5] || r[6] || r[7]) {
            ffa_error(r, FFA_INVALID_PARAMETERS);
            return;
        }
        int error = ffa_memory_relinquish(&ns_memory, (u64 *)sp_tx);
        if (error)
            ffa_error(r, error);
        else
            success(r);
        return;
    }
    if (fid == 0x84000077 && ns) {
        if (r[1] >> 32 || r[2] >> 32 || r[3] || r[4] || r[5] || r[6] || r[7]) {
            ffa_error(r, FFA_INVALID_PARAMETERS);
            return;
        }
        int error = ffa_memory_reclaim(&ns_memory, r[1] | r[2] << 32);
        if (error)
            ffa_error(r, error);
        else
            success(r);
        return;
    }
    if (fid == 0x84000073 && !ns) {
        u64 tx = sp_tx;
        u64 *t = (u64 *)tx;
        if (!tx || r[1] != 96 || r[2] != 96 || (u32)t[3] != 16 || (t[3] >> 32) != 1 ||
            t[4] != 48 || (t[6] >> 32) != 64 || (u16)t[6] != 0x8002 || (t[8] >> 32) != 1 ||
            t[11] > 16 || !t[11]) {
            unsupported(r);
            return;
        }
        u64 address = t[10], size = (u32)t[11] * 4096UL;
        if (!guest_buffer(address, size) || (address & 4095) || shared_address ||
            (u16)t[0] != 0x8004 || t[8] != (1UL << 32 | (u32)t[11])) {
            unsupported(r);
            return;
        }
        shared_address = address;
        shared_size = size;
        success(r);
        r[2] = 1;
        return;
    }
    if (fid == 0x84000077) { /* MEM_RECLAIM: one bounded, synchronous flash share. */
        if (ns || !shared_address || r[1] != 1 || r[2] || r[3]) {
            unsupported(r);
            return;
        }
        shared_address = shared_size = 0;
        success(r);
        return;
    }
#ifdef MONITOR_TRACE
    /* Record the direct-message protocol before dispatch. Runtime requests for 0x8004
     * are relayed to real STMM below, never answered with flash-service semantics.
     * shared_address here describes a flash share, not the MM communication buffer. */
    if (fid == DIRECT_REQ) {
        console_puts("\nDIRECT_REQ a1=");
        hex(r[1]);
        console_puts(" a2=");
        hex(r[2]);
        console_puts(" a3=");
        hex(r[3]);
        console_puts(" a4=");
        hex(r[4]);
        /* shared_address is only ever set after guest_buffer() accepted it as RAM, so reading it
         * here with translation off cannot fault — the same validation the flash service relies on. */
        if (shared_address && shared_size) {
            console_puts(" buf=");
            unsigned char *b = (unsigned char *)shared_address;
            unsigned long window = shared_size < 48 ? (unsigned long)shared_size : 48UL;
            for (unsigned long i = 0; i < window; i++) {
                hex(b[i]);
                console_puts(" ");
            }
            console_puts("size=");
            hex(shared_size);
        }
    }
#endif
    if (fid == DIRECT_REQ && (r[1] & 0xffff) == 0x8002) {
        unsigned char *b = (unsigned char *)shared_address;
        if (r[1] != 0x80048002 || !shared_address || r[3] != 1 || r[4] != shared_size) {
            unsupported(r);
            return;
        }
        /* Both worlds reach the service; the policy, not the transport,
         * decides dispatch. The board answers a denied request with 0x0A. */
        if (!nor_request((unsigned char *)NOR_LIVE_BASE, NOR_SIZE, b, shared_size, !ns)) {
            unsupported(r);
            return;
        }
        u64 endpoints = r[1];
        clear(r);
        r[0] = DIRECT_RESP;
        r[1] = ((endpoints & 0xffff) << 16) | ((endpoints >> 16) & 0xffff);
        return;
    }
    /* Default / firmware UUID-filtered PARTITION_INFO_GET path: STMM only.
     * SPARK_FFA_EC handles Linux's null/packet UUID queries above. The firmware's
     * existing UUID word order is retained here; the Linux descriptors use its
     * canonical UUID byte encoding. Do not advertise unimplemented partitions. */
    if (fid == 0x84000068) {
        u64 rx = ns ? ns_rx : sp_rx;
        if ((r[1] || r[2] || r[3] || r[4]) && (r[1] != 0x8afb129b || r[2] != 0x64ca4760 ||
                                               r[3] != 0x8618c888 || r[4] != 0x4caa6c4a)) {
            unsupported(r);
            return;
        }
        int *full = ns ? &ns_rx_full : &sp_rx_full;
        if (!rx || *full || r[5]) {
            unsupported(r);
            return;
        }
        u32 *data = (u32 *)rx;
        *full = 1;
        data[0] = 0x00018004;
        data[1] = 0x603;
        data[2] = 0x8afb129b;
        data[3] = 0x64ca4760;
        data[4] = 0x8618c888;
        data[5] = 0x4caa6c4a;
        success(r);
        r[2] = 1;
        r[3] = 24;
        return;
    }
    if (fid == 0x84000065) {
        int *full = ns ? &ns_rx_full : &sp_rx_full;
        if (!*full) {
            unsupported(r);
            return;
        }
        *full = 0;
        success(r);
        return;
    }
    if (fid == 0x84000067) {
        if (ns) {
            ns_rx = ns_tx = 0;
#ifdef SPARK_FFA_EC
            ns_rx_full = 0;
#endif
        } else {
            sp_rx = sp_tx = 0;
        }
        success(r);
        return;
    }
    if (fid == 0x8400006b && level == 2) {
        console_puts("MON: STMM waiting\n");
        yield(r, 0);
        return;
    }
    if (fid == DIRECT_RESP && level == 2) {
        yield(r, 1);
        return;
    }
    if (fid == DIRECT_REQ && ns && (r[1] & 0xffff) == 0x8004) {
        if (ns_pending || !sp_hvc_frame || r[1] >> 16) {
#ifdef MONITOR_TRACE
            console_puts("\nRELAY-REFUSED pending=");
            hex(ns_pending);
            console_puts(" frame=");
            hex((u64)(unsigned long)sp_hvc_frame);
            console_puts(" ep=");
            hex(r[1]);
            console_puts(" elr3=");
            hex(READ(ELR_EL3));
#endif
            unsupported(r);
            return;
        }
#ifdef MONITOR_TRACE
        console_puts("\nRELAY-IN ep=");
        hex(r[1]);
        console_puts(" elr3=");
        hex(READ(ELR_EL3));
        console_puts(" spsr3=");
        hex(READ(SPSR_EL3));
        console_puts(" w=");
        for (int i = 0; i < 8; i++) {
            hex(r[i]);
            console_puts(",");
        }
#endif
        save(&nonsecure_context, r);
        ns_pending = 1;
#ifdef MONITOR_TRACE
        mm_log(r);
        pending_direct = r[1];
#endif
        copy(sp_hvc_frame, r, 8);
        WRITE(SCR_EL3, SCR);
        restore(&secure_context, r);
        return;
    }
#ifdef SPARK_ACCEPT_MMAP_NOTIFY
    /* Experimental: the firmware's memory-map describer sends non-secure DRAM regions here
     * (0xc4000122). A BL31 on the board would almost certainly accept the notification; this
     * build does, so a boot can be compared against the default NOT_SUPPORTED answer. The
     * notification is not stored anywhere: this monitor enforces no isolation.
     */
    if (fid == 0xc4000122 && ns) {
        success(r);
        return;
    }
#endif
    if (fid == 0xc4000004 || fid == 0x84000004) {
        /* AFFINITY_INFO: level 0 asks about one CPU, level 1 about the cluster. */
        u64 target = r[1], level = r[2];
        if (level > 1 || (level == 1 && (target >> 8)))
            r[0] = PSCI_INVALID_PARAMETERS;
        else if (level == 1)
            r[0] = PSCI_AFFINITY_ON;
        else if ((target & ~0xffUL) || (target & 0xff) >= SPARK_CPU_COUNT)
            r[0] = PSCI_INVALID_PARAMETERS;
        else if ((READ(MPIDR_EL1) & 0xff) == (target & 0xff))
            r[0] = PSCI_AFFINITY_ON;
        else
            r[0] = secondary_started ? PSCI_AFFINITY_ON : PSCI_AFFINITY_OFF;
        return;
    }
    if (fid == 0xc4000003 || fid == 0x84000003) {   /* CPU_ON */
        u64 target = r[1], entry = r[2], context = r[3];
        if (SPARK_CPU_COUNT < 2 || (target & ~0xffUL) || (target & 0xff) != 1 || !entry) {
            r[0] = PSCI_INVALID_PARAMETERS;
            return;
        }
        if (secondary_started) {
            r[0] = PSCI_ALREADY_ON;
            return;
        }
        /* Publish the work, then tell the parked core to look: it spins on `secondary_release`
         * between WFE instructions, so one event is enough. */
        secondary_context = context;
        secondary_entry = entry;
        secondary_release = 1;
        secondary_started = 1;
        __asm__ volatile("dsb sy\n sev" ::: "memory");
        r[0] = 0;
        return;
    }
    if (fid == 0xc4000002 || fid == 0x84000002) {   /* CPU_OFF */
        /* A core that asks to be retired cannot be restarted: the model keeps one-shot CPUs. */
        r[0] = PSCI_DENIED;
        return;
    }
    if ((fid & 0xffff) >= 0x60 && (fid & 0xffff) <= 0x8f)
        unsupported(r);
    else
        r[0] = -1UL;
}
