# Waveshare ESP32EMU bring-up validation

Validation date: 2026-12-20.

## Hardware

- Waveshare ESP32-P4-WIFI6-DEV-KIT.
- ESP32-P4 revision 1.3, two cores.
- 16 MiB flash, 32 MiB PSRAM.
- JD9365 MIPI-DSI panel, physical 800x1280.
- Logical display 1280x800, PPA rotation.
- GT911 touch controller.
- ES8311 audio codec and NS4150B amplifier.
- SD32G microSD, 512-byte sectors, SDMMC 4-bit at 40 MHz.

## Software baseline

- ESP-IDF 5.5.6, revision
  880a203ae603d08a94d06aa01e0d6761958e5e9e.
- Private SDK with the two versioned SDMMC error-preservation patches.
- Waveshare BSP 2.0.1.
- HX8394 dependency pinned to 2.1.0.
- esp_codec_dev 1.5.11.
- Runtime baseline: 03432ed.
- Wi-Fi, BLE and Hosted were not enabled.

## Individual hardware validation

- Boot, PSRAM memory test and UART0: PASS.
- LCD: six display patterns and orientation: PASS.
- Brightness: PASS.
- GT911: contact, release, orientation and tracking: PASS.
- SDMMC: mount, list, write, read, compare and remove: PASS.
- SDMMC repeated mount and memory stability: PASS.
- ES8311 playback, cooperative stop and reopen: PASS.
- ES8311 missing frames: zero.
- Combined sequential bring-up: 3/3 PASS.

## Concurrent peripheral validation

STRESS-01: 30 seconds.

- 143 verified SD cycles.
- 9371648 bytes written and verified.
- 663808 audio frames rendered during the test.
- Missing audio frames: 0.
- Active reporting windows: 27/27.

STRESS-02: 120 seconds.

- Successful visual, touch and audible validation.
- Zero missing audio frames.
- Stable final memory.
- Confirmed by the operator.

STRESS-03: 600 seconds.

    STRESS summary: ms=600072 lcd=4312 polls=4312 contacts=19 releases=19 invalid_xy=0 touch_fail=0
    STRESS summary: sd_cycles=2831 sd_during=2830 written_and_verified=185532416 audio_rendered_during=13231872 missing=0 windows=539/539
    stress after ACKs PSRAM free 28956024 (largest 28835840) internal free 413855 (largest 221184) DMA free 374251 (largest 221184)
    STRESS: PASS_COUNTERS

The operator confirmed correct display, touch and audio
during the complete test.

The subsequent all command also completed successfully,
as confirmed by the operator.

## Stable final heap values

All three stress durations returned the same final values:

| Heap metric | Bytes |
|-------------|------:|
| PSRAM free | 28956024 |
| Largest PSRAM block | 28835840 |
| Internal free | 413855 |
| Largest internal block | 221184 |
| Internal DMA free | 374251 |

No progressive memory loss was observed.

## Validated firmware identity

SHA256 of waveshare_bringup.bin:

    7b0f8db6963493e37a61078ca24896e906e6060a4a6c924aa0defbb8562d1700

SHA256 of the validated main.c:

    08302ef86f8fe3fa3a104d04c84ec70c1147bf1aee823e6cc8fe31ad1e15a69a

The stress firmware was installed in the application partition
only and verified by reading its contents back from flash.

## Observations and limitations

- An initial LDO voltage-zero warning was observed during
  SDMMC initialization. Mounting and subsequent I/O succeeded.
  Its cause was not independently confirmed in hardware.
- The legacy SD command's PASS result does not incorporate
  all close/remove outcomes; these were checked in its
  first hardware run. The stress command checks both.
- LCD correctness and audio quality include operator
  verification. Renderer frame counts are not direct
  measurements of I2S output or DSI panel refresh rate.
- Reporting windows measure concurrent progress, not
  exact hardware-level overlap or worst-case real-time latency.
- Native LeakSanitizer was unavailable in the test environment.
  Hardware heap stability was verified over repeated runs.
- ESP-Hosted, Wi-Fi, Bluetooth, C6 firmware and full
  emulator workloads are outside this validation scope.

## Result

WAVESHARE_BRINGUP_HARDWARE_VALIDATED

The bring-up application and its peripheral backends are
validated for the tested board, firmware and workloads.
