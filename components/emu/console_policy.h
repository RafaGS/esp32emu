#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    EMU_CONSOLE_MODE_LEGACY = 0,
    EMU_CONSOLE_MODE_MANAGED
} emu_console_mode_t;

typedef enum {
    EMU_CONSOLE_ROUTE_IGNORE = 0,
    EMU_CONSOLE_ROUTE_HID,
    EMU_CONSOLE_ROUTE_COMMON,
    EMU_CONSOLE_ROUTE_DELEGATE,
    EMU_CONSOLE_ROUTE_BLOCKED,
    EMU_CONSOLE_ROUTE_NOT_RUNNING
} emu_console_route_t;

/*
 * Pure classification, no execution.
 *
 * Input must be a complete frame.
 * Explicit length, no NUL required.
 *
 * H is reserved in both modes.
 * Dispatcher handles capabilities and mode errors.
 *
 * Initial MANAGED allowlist: i, s, L, r.
 * No opaque machine delegation in MANAGED.
 *
 * LEGACY retains common and delegated commands.
 * Optional common commands require feature flags.
 */
emu_console_route_t emu_console_policy_route(
    emu_console_mode_t mode,
    bool started,
    bool speaker_enabled,
    bool heap_enabled,
    const char *line,
    size_t length
);
