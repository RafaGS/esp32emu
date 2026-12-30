#pragma once

/*
 * Line commands on the serial console (tools/emu_console.py):
 *
 *   s                  dump the machine's screen (RGB565, base64; the presenter
 *                      held off meanwhile: the lines rendered here)
 *   L                  dump the whole panel as shown (landscape: 1024x600, 1280x720)
 *   r                  cold reset
 *   F <drive> [name]   insert <name> from the disk folder into drive 0, 1, ...;
 *                      eject without a name, "+" for a new blank disk
 *   t <x> <y> [ms]     touch the screen there (default 150 ms)
 *   t <x> <y> <ms> <x2> <y2>  drag from there to x2, y2 (scrolls the setup
 *                      screen's choices)
 *   i                  print the machine state
 *   x <ms>             hold off core 0's interrupts for 1-100 ms, as a flash
 *                      write does (a test of the RGB panel's recovery)
 *   p [samples] [core] sample a core's program counter at 20 kHz (default
 *                      8000 samples, up to 32000; core 1, the emulation, or
 *                      0: the presenter, WiFi, ...): "EMUPROF <hex> ..."
 *                      lines, "EMUPROF END"
 *   v [0-100|m]        the speaker's volume (the setup screen's slider), set
 *                      it, or m: mute or unmute; saved (with a speaker only)
 *   u [seconds]        until the machine has typed what its T gave it (at
 *                      most 60 s): "typed", "still typing after <n> s", or
 *                      "no typing" (emu_machine_t.typing)
 *   h 1|2|0            a measurement build's heap trace (heap_watch.c: needs
 *                      CONFIG_HEAP_TRACING_STANDALONE): 1 starts it, 2 prints
 *                      the internal DMA-capable allocations made since and
 *                      still held, 0 stops and prints those held at the
 *                      lowest point: "HEAPGRP <bytes> <count> <size>
 *                      <callers>" lines (tools/heap_decode.py names them)
 *
 * Console mode is selected at build time:
 *
 * LEGACY:
 *   Common commands above remain available according to feature and
 *   machine state. Other commands are delegated to the machine,
 *   except for the reserved H namespace.
 *
 * MANAGED:
 *   Only i, s, L, r and H commands are admitted.
 *   Opaque machine commands, including legacy keyboard and mouse,
 *   are blocked. Managed mouse support is not implemented yet.
 *
 * Virtual HID protocol version 1:
 *   H ?                    report protocol version and console mode
 *   H B                    begin a managed keyboard session
 *   H D <token> <usage>    press a HID keyboard usage
 *   H U <token> <usage>    release a HID keyboard usage
 *   H P <token>            renew the session lease
 *   H R <token>            release virtual keys
 *   H E <token>            end the session
 *
 * Token: 32 hexadecimal digits. Usage: two hexadecimal digits.
 * Session operations are available only in MANAGED mode.
 * A successful HID response does not guarantee guest delivery.
 * Boot identity is probabilistic, not authentication.
 *
 * Framing: LF or CRLF, maximum 127 payload bytes.
 * Invalid frames are discarded through the next LF.
 *
 * Screen dumps: "EMUSCREEN <width> <height> <row repeat>", base64 lines of
 * big-endian RGB565, "EMUSCREEN END". Row repeat 2 means the pixels are
 * twice as tall as wide (ST medium resolution).
 */

/* Printf to the console (for the machine's console commands) */
void emu_console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
