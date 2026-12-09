/*
 * SPDX-License-Identifier: MIT
 *
 * Keeps an always-on dongle usable when its firmware dies, and leaves evidence.
 *
 * Zephyr's default fatal handler halts the chip with interrupts locked. USB stays
 * attached but nothing answers, so the host sees a dead keyboard until someone
 * presses reset. A plain reboot-on-fatal fixes that but erases the cause, so here
 * the cause is saved in no-init RAM first and shown on the OLED after the reboot.
 *
 *   F  fatal error       saved by the fatal handler, then reboot
 *   H  hung work queue   found by guard_thread, which saves the stuck thread's stack
 *   W  watchdog          nothing could run at all (interrupts locked, ISR spinning)
 *   L  CPU lockup        a fault inside the fault handler
 *
 * One press of reset clears the message; the normal screen comes back.
 */

#include <stdio.h>
#include <string.h>

#include <cmsis_core.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/reboot.h>

#include <zmk/display.h>

#include "dongle_guard.h"

#define CHECK_PERIOD_MS 2000
#define HANG_CHECKS 3 // A queue silent for this many checks counts as hung
// The watchdog keeps running through a soft reset, so a reboot has until this runs
// out to get back to guard_thread. Must stay well above the delay on that thread.
#define WATCHDOG_TIMEOUT_MS 10000
#define GUARD_START_DELAY_MS 3000

#define RECORD_NEW 0x44475231   // Not shown yet
#define RECORD_SHOWN 0x44475232 // Shown once, kept only for its count
#define TRACE_LEN 4

struct guard_record {
    uint32_t magic;
    uint32_t count; // Recoveries since power-on
    uint32_t type;
    uint32_t reason; // Fatal: K_ERR_* code. Hang: index into the queue list
    uint32_t uptime_s;
    uint32_t in_isr;
    uint32_t pc;
    uint32_t lr;
    uint32_t trace[TRACE_LEN]; // Code addresses found on the stack; decode with addr2line
    char thread[16];
    uint32_t check;
};

static __noinit struct guard_record record;

static struct guard_record report; // What this boot shows on the OLED
static uint32_t reset_cause;

enum {
    QUEUE_SYSTEM,
    QUEUE_DISPLAY,
#if IS_ENABLED(CONFIG_USB_WORKQUEUE)
    QUEUE_USB,
#endif
    QUEUE_COUNT
};

#if IS_ENABLED(CONFIG_USB_WORKQUEUE)
extern struct k_work_q z_usb_work_q;
#endif

static struct k_work_q *queue_get(int index) {
    switch (index) {
    case QUEUE_DISPLAY:
        return zmk_display_work_q();
#if IS_ENABLED(CONFIG_USB_WORKQUEUE)
    case QUEUE_USB:
        return &z_usb_work_q;
#endif
    default:
        return &k_sys_work_q;
    }
}

static uint32_t record_checksum(void) {
    const uint32_t *word = (const uint32_t *)&record;
    uint32_t sum = 0x5a5aa5a5;

    for (size_t i = 0; i < offsetof(struct guard_record, check) / sizeof(uint32_t); i++) {
        sum = ((sum << 1) | (sum >> 31)) ^ word[i];
    }
    return sum;
}

// No-init RAM holds garbage after power-on, and the bootloader runs in between
static bool record_is_valid(void) {
    return (record.magic == RECORD_NEW || record.magic == RECORD_SHOWN) &&
           record.check == record_checksum();
}

static void record_start(char type, uint32_t reason, struct k_thread *thread) {
    uint32_t count = record_is_valid() ? record.count : 0;
    const char *name = k_thread_name_get(thread);

    memset(&record, 0, sizeof(record));
    record.magic = RECORD_NEW;
    record.count = count + 1;
    record.type = type;
    record.reason = reason;
    record.uptime_s = (uint32_t)(k_uptime_get() / MSEC_PER_SEC);
    if (name != NULL) {
        strncpy(record.thread, name, sizeof(record.thread) - 1);
    }
}

// Words on the stack that look like Thumb return addresses. Not a true unwind, but
// the call chain is in there.
static void record_trace(uint32_t sp, const struct k_thread *thread) {
    uint32_t stack_start = thread->stack_info.start;
    uint32_t stack_end = stack_start + thread->stack_info.size;
    uintptr_t text_start = (uintptr_t)__text_region_start;
    uintptr_t text_end = (uintptr_t)__text_region_end;
    int found = 0;

    if (sp < stack_start || sp >= stack_end) {
        return;
    }

    // Skip the 8-word exception frame: its pc and lr are recorded on their own
    for (const uint32_t *word = (const uint32_t *)sp + 8;
         (uint32_t)word < stack_end && found < TRACE_LEN; word++) {
        if ((*word & 1) && *word >= text_start && *word < text_end) {
            record.trace[found++] = *word & ~1U;
        }
    }
}

static void reboot_with_record(void) {
    record.check = record_checksum();
    sys_reboot(SYS_REBOOT_COLD);
    CODE_UNREACHABLE;
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf) {
    struct k_thread *thread = k_current_get();

    record_start('F', reason, thread);
    if (esf != NULL) {
        record.pc = esf->basic.pc;
        record.lr = esf->basic.lr;
        record.in_isr = (esf->basic.xpsr & IPSR_ISR_Msk) != 0;
    }
    if (!record.in_isr) {
        record_trace(__get_PSP(), thread);
    }
    reboot_with_record();
}

static void reboot_for_hang(int index) {
    struct k_thread *thread = &queue_get(index)->thread;
    uint32_t psp = thread->callee_saved.psp;

    record_start('H', index, thread);
    if (psp >= thread->stack_info.start &&
        psp + 8 * sizeof(uint32_t) <= thread->stack_info.start + thread->stack_info.size) {
        const uint32_t *frame = (const uint32_t *)psp; // Saved when the thread was switched out

        record.lr = frame[5];
        record.pc = frame[6];
        record_trace(psp, thread);
    }
    reboot_with_record();
}

#if IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_GUARD_SELFTEST)

static void selftest_block_queue(struct k_work *work) { k_sleep(K_FOREVER); }

static K_WORK_DEFINE(selftest_work, selftest_block_queue);

// One failure per boot, advancing through the recovery count: fault, hang, watchdog.
static void selftest_step(void) {
    static int checks;
    uint32_t step = record_is_valid() ? record.count : 0;

    if (++checks != 10 || step > 2 || (reset_cause & RESET_WATCHDOG)) {
        return;
    }

    switch (step) {
    case 0:
        *(volatile uint32_t *)0xfffffff0 = 1;
        break;
    case 1:
        k_work_submit(&selftest_work);
        break;
    case 2:
        // The next boot has no record to advance from, so don't run this step again
        record.count = 3;
        record.check = record_checksum();
        (void)irq_lock();
        for (;;) {
        }
    }
}

#endif

static atomic_t queues_alive;
static struct k_work alive_work[QUEUE_COUNT];

static void alive_cb(struct k_work *work) {
    atomic_or(&queues_alive, BIT(ARRAY_INDEX(alive_work, work)));
}

static int watchdog_start(const struct device *watchdog) {
    // Needs to keep counting in sleep: a deadlock looks just like idling
    const struct wdt_timeout_cfg config = {
        .window = {.min = 0, .max = WATCHDOG_TIMEOUT_MS},
        .flags = WDT_FLAG_RESET_SOC,
    };
    int channel;

    if (!device_is_ready(watchdog)) {
        return -ENODEV;
    }
    channel = wdt_install_timeout(watchdog, &config);
    if (channel < 0) {
        return channel;
    }
    int err = wdt_setup(watchdog, 0);

    return err < 0 ? err : channel;
}

// Lowest priority on purpose: if this can't run for 10 s, something above it is stuck
static void guard_thread(void *p1, void *p2, void *p3) {
    const struct device *watchdog = DEVICE_DT_GET(DT_NODELABEL(wdt0));
    int channel = watchdog_start(watchdog);
    int silent_checks[QUEUE_COUNT] = {0};

    for (int i = 0; i < QUEUE_COUNT; i++) {
        k_work_init(&alive_work[i], alive_cb);
    }

    for (;;) {
        for (int i = 0; i < QUEUE_COUNT; i++) {
            k_work_submit_to_queue(queue_get(i), &alive_work[i]);
        }
        k_sleep(K_MSEC(CHECK_PERIOD_MS));

        atomic_val_t alive = atomic_clear(&queues_alive);

        for (int i = 0; i < QUEUE_COUNT; i++) {
            silent_checks[i] = (alive & BIT(i)) ? 0 : silent_checks[i] + 1;
            if (silent_checks[i] >= HANG_CHECKS) {
                reboot_for_hang(i);
            }
        }

        if (channel >= 0) {
            wdt_feed(watchdog, channel);
        }
#if IS_ENABLED(CONFIG_ZMK_DONGLE_DISPLAY_GUARD_SELFTEST)
        selftest_step();
#endif
    }
}

K_THREAD_DEFINE(dongle_guard, 1024, guard_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, GUARD_START_DELAY_MS);

static int guard_init(void) {
    hwinfo_get_reset_cause(&reset_cause);
    hwinfo_clear_reset_cause();

    if (record_is_valid() && record.magic == RECORD_NEW) {
        report = record;
        record.magic = RECORD_SHOWN;
        record.check = record_checksum();
    } else if (reset_cause & RESET_WATCHDOG) {
        report.type = 'W';
    } else if (reset_cause & RESET_CPU_LOCKUP) {
        report.type = 'L';
    }
    return 0;
}

SYS_INIT(guard_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

void zmk_dongle_guard_show(lv_obj_t *screen) {
    char text[96];

    if (report.type == 0) {
        return;
    }

    if (report.type == 'W' || report.type == 'L') {
        snprintf(text, sizeof(text), "%s\nreset to clear",
                 report.type == 'W' ? "WATCHDOG" : "CPU LOCKUP");
    } else {
        snprintf(text, sizeof(text), "%c%u x%u %um\n%s%.13s\n%06x %06x\n%06x %06x\n%06x %06x",
                 (char)report.type, (unsigned)report.reason, (unsigned)report.count,
                 (unsigned)(report.uptime_s / 60), report.in_isr ? "ISR " : "", report.thread,
                 (unsigned)report.pc, (unsigned)report.lr, (unsigned)report.trace[0],
                 (unsigned)report.trace[1], (unsigned)report.trace[2], (unsigned)report.trace[3]);
    }

    lv_obj_t *label = lv_label_create(screen);

    lv_obj_set_size(label, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(label, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(label, LV_OPA_COVER, LV_PART_MAIN);
    lv_label_set_text(label, text);
}
