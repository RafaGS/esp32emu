# Waveshare native SDMMC backend

The Waveshare ESP32-P4 baseline uses:

- Native SDMMC slot 0, four-bit SDR, up to 40 MHz.
- Dedicated IO MUX pins.
- On-chip LDO channel 4.
- Caller-owned PSRAM DMA buffer: 8192 bytes, aligned to 128 bytes.
- Transactional mounting through esp_vfs_fat_sdmmc_mount_ex().
- One mount attempt per boot; repeated calls are idempotent.
- No automatic formatting, physical TRIM on native slot 0, or hotplug.

## Failure policy

A clean failure releases backing resources.

An uncertain failure or inconsistent mount result preserves DMA and LDO
resources, prevents retry, and stops runtime or bring-up startup before
further storage consumers are admitted.

Card information is published after successful mounting with release /
acquire atomic state transitions.

## Regression tests

Native tests:

    python3 tools/test_waveshare_sd.py

Target integration after activating ESP-IDF 5.5.6:

    python3 tools/test_waveshare_sd.py --integration

FatFs regression:

    python3 tools/test_fatfs_transaction.py

The native harness directly compiles the actual SD backend and extracts
the actual SDMMC DiskIO ioctl implementation.

Validation includes 35 ownership and TRIM tests, a separate build with
TRIM disabled, and AddressSanitizer / UndefinedBehaviorSanitizer.

The target integration project links the actual backend but never
mounts a card or performs storage operations.

The native tests and target compilation do not demonstrate electrical
LDO operation, physical DMA quiescence, real media integrity, or full
runtime startup. Those remain hardware integration requirements.

No ESP32-C6 firmware modification is required.
