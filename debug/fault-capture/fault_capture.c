/*
 * SPDX-License-Identifier: MIT
 *
 * Debug aid: instead of rebooting on a fatal error (which throws away Zephyr's
 * deferred fault log), record the fault and return. Zephyr then aborts only the
 * faulting thread, the rest of the firmware (USB logging included) keeps running,
 * and a low-priority thread re-logs the captured fault every 5 s so it can be
 * read whenever a serial terminal is attached.
 *
 * Besides pc/lr it records the Cortex-M fault registers, r0-r12, and a crude
 * backtrace: every word on the faulting thread's stack that looks like a Thumb
 * return address inside .text. Feed those to addr2line; the real call chain is
 * among them (a few may be stale values).
 */
#include <string.h>

#include <zephyr/fatal.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#if defined(CONFIG_CPU_CORTEX_M)
#include <cmsis_core.h>
#endif

LOG_MODULE_REGISTER(fault_capture, LOG_LEVEL_INF);

#define BACKTRACE_MAX 12
#define STACK_SCAN_WORDS 256

static struct {
    unsigned int count;
    unsigned int reason;
    int64_t uptime_ms;
    bool in_isr;
    void *thread;
    char thread_name[32];
    uint32_t stack_start;
    uint32_t stack_size;
    uint32_t r[13]; /* r0-r12 */
    uint32_t pc;
    uint32_t lr;
    uint32_t psp;
    uint32_t cfsr;
    uint32_t bfar;
    uint32_t mmfar;
    uint32_t backtrace[BACKTRACE_MAX];
    int backtrace_len;
} last_fault;

static const char *reason_str(unsigned int reason) {
    switch (reason) {
    case K_ERR_CPU_EXCEPTION:
        return "CPU exception";
    case K_ERR_SPURIOUS_IRQ:
        return "spurious IRQ";
    case K_ERR_STACK_CHK_FAIL:
        return "stack overflow";
    case K_ERR_KERNEL_OOPS:
        return "kernel oops";
    case K_ERR_KERNEL_PANIC:
        return "kernel panic";
#if defined(CONFIG_CPU_CORTEX_M)
    case K_ERR_ARM_MEM_GENERIC:
    case K_ERR_ARM_MEM_DATA_ACCESS:
        return "MPU fault: data access (stack guard or protected region)";
    case K_ERR_ARM_MEM_STACKING:
        return "MPU fault: stacking (stack overflow?)";
    case K_ERR_ARM_MEM_INSTRUCTION_ACCESS:
        return "MPU fault: instruction access";
    case K_ERR_ARM_BUS_GENERIC:
        return "bus fault";
    case K_ERR_ARM_BUS_STACKING:
        return "bus fault: stacking (stack overflow?)";
    case K_ERR_ARM_BUS_PRECISE_DATA_BUS:
        return "bus fault: precise data access (bad pointer, see bfar)";
    case K_ERR_ARM_BUS_IMPRECISE_DATA_BUS:
        return "bus fault: imprecise data access (bad pointer, write)";
    case K_ERR_ARM_BUS_INSTRUCTION_BUS:
        return "bus fault: instruction fetch (bad function pointer)";
    case K_ERR_ARM_USAGE_GENERIC:
        return "usage fault";
    case K_ERR_ARM_USAGE_DIV_0:
        return "usage fault: divide by zero";
    case K_ERR_ARM_USAGE_UNALIGNED_ACCESS:
        return "usage fault: unaligned access";
    case K_ERR_ARM_USAGE_STACK_OVERFLOW:
        return "usage fault: stack overflow";
    case K_ERR_ARM_USAGE_UNDEFINED_INSTRUCTION:
        return "usage fault: undefined instruction";
    case K_ERR_ARM_USAGE_ILLEGAL_EPSR:
        return "usage fault: illegal EPSR (bad function pointer)";
#endif
    default:
        return "unknown";
    }
}

#if defined(CONFIG_CPU_CORTEX_M)
static void capture_backtrace(uint32_t sp) {
    uintptr_t text_start = (uintptr_t)__text_region_start;
    uintptr_t text_end = (uintptr_t)__text_region_end;
    uint32_t stack_end = last_fault.stack_start + last_fault.stack_size;

    if (sp < last_fault.stack_start || sp >= stack_end) {
        return;
    }

    /* Skip the 8-word hardware exception frame (pc/lr already recorded). */
    for (uint32_t *p = (uint32_t *)sp + 8;
         (uint32_t)p < stack_end && p < (uint32_t *)sp + STACK_SCAN_WORDS &&
         last_fault.backtrace_len < BACKTRACE_MAX;
         p++) {
        uint32_t v = *p;
        if ((v & 1) && v >= text_start && v < text_end) {
            last_fault.backtrace[last_fault.backtrace_len++] = v & ~1U;
        }
    }
}
#endif

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf) {
    struct k_thread *thread = k_current_get();
    const char *name = k_thread_name_get(thread);

    last_fault.count++;
    if (last_fault.count > 1) {
        /* Keep the first fault; later ones are often fallout from it. */
        goto out;
    }

    last_fault.reason = reason;
    last_fault.uptime_ms = k_uptime_get();
    last_fault.thread = thread;
    strncpy(last_fault.thread_name, (name && name[0]) ? name : "<unnamed>",
            sizeof(last_fault.thread_name) - 1);
#if defined(CONFIG_THREAD_STACK_INFO)
    last_fault.stack_start = thread->stack_info.start;
    last_fault.stack_size = thread->stack_info.size;
#endif

#if defined(CONFIG_CPU_CORTEX_M)
    last_fault.cfsr = SCB->CFSR;
    /* Zephyr already cleared BFARVALID, but the address register keeps its value. */
    last_fault.bfar = SCB->BFAR;
    last_fault.mmfar = SCB->MMFAR;
    last_fault.psp = __get_PSP();

    if (esf != NULL) {
        last_fault.r[0] = esf->basic.r0;
        last_fault.r[1] = esf->basic.r1;
        last_fault.r[2] = esf->basic.r2;
        last_fault.r[3] = esf->basic.r3;
        last_fault.r[12] = esf->basic.r12;
        last_fault.pc = esf->basic.pc;
        last_fault.lr = esf->basic.lr;
        /* Same check as Zephyr's internal arch_is_in_nested_exception(). */
        last_fault.in_isr = (esf->basic.xpsr & IPSR_ISR_Msk) != 0;
#if defined(CONFIG_EXTRA_EXCEPTION_INFO)
        if (esf->extra_info.callee != NULL) {
            const _callee_saved_t *c = esf->extra_info.callee;
            last_fault.r[4] = c->v1;
            last_fault.r[5] = c->v2;
            last_fault.r[6] = c->v3;
            last_fault.r[7] = c->v4;
            last_fault.r[8] = c->v5;
            last_fault.r[9] = c->v6;
            last_fault.r[10] = c->v7;
            last_fault.r[11] = c->v8;
        }
#endif
    }

    if (!last_fault.in_isr) {
        capture_backtrace(last_fault.psp);
    }
#endif

out:
    if (reason == K_ERR_KERNEL_PANIC || last_fault.in_isr) {
        /* Not recoverable: halt (the board freezes instead of looping). */
        LOG_PANIC();
        LOG_ERR("fault_capture: unrecoverable %s in %s, halting", reason_str(reason),
                last_fault.in_isr ? "ISR" : "thread");
        for (;;) {
        }
    }

    /* Returning makes Zephyr abort only the faulting thread. */
}

static void log_fault(void) {
    LOG_ERR("FAULT x%u at %lld ms: %s (reason %u)", last_fault.count, last_fault.uptime_ms,
            reason_str(last_fault.reason), last_fault.reason);
    LOG_ERR("  thread %p '%s' stack 0x%08x+%u psp=0x%08x", last_fault.thread,
            last_fault.thread_name, last_fault.stack_start, last_fault.stack_size, last_fault.psp);
    LOG_ERR("  pc=0x%08x lr=0x%08x cfsr=0x%08x bfar=0x%08x mmfar=0x%08x", last_fault.pc,
            last_fault.lr, last_fault.cfsr, last_fault.bfar, last_fault.mmfar);
    LOG_ERR("  r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x", last_fault.r[0],
            last_fault.r[1], last_fault.r[2], last_fault.r[3], last_fault.r[4], last_fault.r[5],
            last_fault.r[6]);
    LOG_ERR("  r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x", last_fault.r[7],
            last_fault.r[8], last_fault.r[9], last_fault.r[10], last_fault.r[11],
            last_fault.r[12]);

    char line[BACKTRACE_MAX * 11 + 1] = {0};
    for (int i = 0; i < last_fault.backtrace_len; i++) {
        snprintf(line + i * 11, 12, " 0x%08x", last_fault.backtrace[i]);
    }
    LOG_ERR("  backtrace?%s", line);
}

/* Kernel-internal (kernel/init.c). main() returns after boot, so the thread analyzer
 * no longer lists it, but its stack keeps the INIT_STACKS fill pattern, so the
 * high-water mark can still be read. */
extern struct k_thread z_main_thread;

static void log_main_stack(void) {
#if defined(CONFIG_INIT_STACKS) && defined(CONFIG_THREAD_STACK_INFO)
    size_t unused = 0;
    size_t size = z_main_thread.stack_info.size;

    if (k_thread_stack_space_get(&z_main_thread, &unused) == 0) {
        LOG_INF("main stack: usage %u / %u (%u%%)", size - unused, size,
                (unsigned)((size - unused) * 100 / size));
    }
#endif
}

static void fault_capture_thread(void *p1, void *p2, void *p3) {
    for (;;) {
        k_sleep(K_SECONDS(5));
        log_main_stack();
        if (last_fault.count == 0) {
            LOG_INF("no fault yet, uptime %lld ms", k_uptime_get());
            continue;
        }
        log_fault();
    }
}

K_THREAD_DEFINE(fault_capture_tid, 1536, fault_capture_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
