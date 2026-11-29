/*
 * Crash report across a restart: a wrapper of the panic handler (linker --wrap=esp_panic_handler)
 * keeps the reason (assert text), PC, RA, cause and code addresses from the stack in RTC memory.
 * After the restart the report is shown on the display and logged, because board v1.2 has no
 * console during the early boot and a crash loop restarts too fast to attach one.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Formats the report of a crash in the previous run (only after a panic reset) into buf and
 * forgets it. False if there is none. */
bool tablet_crash_take_report(char *buf, size_t len);

#ifdef __cplusplus
}
#endif
