/* Crash report across a restart, see tablet_crash.h. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_private/panic_internal.h"
#include "riscv/rvruntime-frames.h"
#include "tablet_crash.h"

#define CRASH_MAGIC     0x5c0d0e01u
#define CRASH_STACK     48          /* stack words kept */

typedef struct {
    uint32_t magic;
    int core;
    uint32_t mepc, ra, sp, mcause, mtval;
    char reason[120];
    uint32_t stack[CRASH_STACK];
} crash_t;

static RTC_NOINIT_ATTR crash_t s_crash;

extern char *g_panic_abort_details;     /* esp_system panic.c: text of abort() / assert */
void __real_esp_panic_handler(panic_info_t *info);

static inline bool ram_addr(uint32_t a)
{
    return (a >= 0x4ff00000u && a < 0x4ffc0000u) ||    /* internal RAM */
           (a >= 0x48000000u && a < 0x4a000000u);      /* PSRAM */
}

static inline bool code_addr(uint32_t a)
{
    return (a >= 0x40000000u && a < 0x44000000u) ||    /* code in PSRAM (XIP) */
           (a >= 0x4ff00000u && a < 0x4ff40000u);      /* IRAM */
}

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    if (s_crash.magic != CRASH_MAGIC) {                 /* keep the first one of nested panics */
        memset(&s_crash, 0, sizeof(s_crash));
        s_crash.core = info->core;
        const RvExcFrame *f = (const RvExcFrame *)info->frame;
        if (f) {
            s_crash.mepc = f->mepc;
            s_crash.ra = f->ra;
            s_crash.sp = f->sp;
            s_crash.mcause = f->mcause;
            s_crash.mtval = f->mtval;
        }
        const char *r = g_panic_abort_details ? g_panic_abort_details : info->reason;
        if (r) {
            for (size_t i = 0; i < sizeof(s_crash.reason) - 1 && r[i]; i++) {
                s_crash.reason[i] = r[i];
            }
        }
        if ((s_crash.sp & 3) == 0 && ram_addr(s_crash.sp) && ram_addr(s_crash.sp + CRASH_STACK * 4)) {
            const uint32_t *st = (const uint32_t *)s_crash.sp;
            for (int i = 0; i < CRASH_STACK; i++) {
                s_crash.stack[i] = st[i];
            }
        }
        s_crash.magic = CRASH_MAGIC;
    }
    __real_esp_panic_handler(info);
}

bool tablet_crash_take_report(char *buf, size_t len)
{
    if (s_crash.magic != CRASH_MAGIC) {
        return false;
    }
    s_crash.magic = 0;
    if (esp_reset_reason() != ESP_RST_PANIC) {
        return false;                                   /* stale data after another kind of reset */
    }
    s_crash.reason[sizeof(s_crash.reason) - 1] = 0;
    int n = snprintf(buf, len, "Crash in the last run (core %d)\n%s\nPC %08lx  RA %08lx\ncause %lu  tval %08lx\nstack:",
                     s_crash.core, s_crash.reason[0] ? s_crash.reason : "-", (unsigned long)s_crash.mepc,
                     (unsigned long)s_crash.ra, (unsigned long)s_crash.mcause, (unsigned long)s_crash.mtval);
    int shown = 0;
    for (int i = 0; i < CRASH_STACK && n > 0 && (size_t)n < len && shown < 12; i++) {
        if (code_addr(s_crash.stack[i])) {
            n += snprintf(buf + n, len - n, "%s%08lx", (shown % 4) ? " " : "\n", (unsigned long)s_crash.stack[i]);
            shown++;
        }
    }
    return true;
}
