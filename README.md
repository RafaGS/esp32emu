# ESP32EMU — Shared Emulator Runtime for Waveshare ESP32-P4

**[English Version](#english-version) | [Versión en Español](#versión-en-español)**

---

<img src="./tools/linux_controller/docs/images/demo-es-dark.png" alt="Linux Controller demonstration interface / Interfaz de demostración Linux Controller" width="640">

*Linux Controller demonstration interface (not a physical-board screenshot) / Interfaz de demostración de Linux Controller (no es una captura de la placa física).*

<a id="english-version"></a>

## English Version

ESP32EMU is the shared embedded runtime originally developed by [Robert Lucencic](https://github.com/rlucencic/esp32emu) for the Makerfabs MaTouch ESP32-S3 and M5Stack Tab5. This fork adapts it to the **Waveshare ESP32-P4-WIFI6-DEV-KIT**, keeping the machine-independent emulator cores and common interfaces wherever possible.

The runtime is part of the ESP32P4 emu project: each machine remains a separate application (consumer), with its own ROM handling, machine logic and configuration. It links against this shared runtime and passes an `emu_machine_t` to `emu_run()`. ESP32EMU is not a standalone emulator firmware. The hardware bring-up application is a separate diagnostic consumer.

The reference consumer is [ESP32Mac3 for Waveshare](https://github.com/RafaGS/esp32mac3/tree/waveshare), which emulates Macintosh LC II/III. Other original ESP32EMU consumers are not automatically compatible with this branch. Their CPU/chip cores remain available, but each consumer needs its own build integration and hardware qualification.

### Architectural Changes Compared with Upstream

The fork is based on upstream commit [f17b29f](https://github.com/RafaGS/esp32emu/commit/f17b29fca78450ed4c59bd55e11d83d96d2f2e1d). The comparison to the reference Waveshare code revision [df42297](https://github.com/RafaGS/esp32emu/commit/df42297a9f0d9d6555842931b1f12103393043ae) includes 12 commits and 432 changed tracked file paths (274 added, 32 modified, 126 removed, counted from the two Git trees). See the [complete source comparison](https://github.com/RafaGS/esp32emu/compare/f17b29fca78450ed4c59bd55e11d83d96d2f2e1d...df42297a9f0d9d6555842931b1f12103393043ae) and the [commit history below](#changeset--historial-de-cambios). These counts exclude later documentation-only changes.

- **Build and board specialization:** `components.cmake` and `components/emu/CMakeLists.txt` require ESP-IDF 5.5.6 and target ESP32-P4. The MaTouch/Tab5 board profiles and specific LCD, USB HID host, keyboard, charging and board support files are removed from this branch. The IDF 6 overrides and local legacy `esp_lcd` component are removed; the official IDF 5.5.6 LCD driver and the repository's local FatFs override are used. The Waveshare BSP owns the board-specific pin mapping. Build constraints and consumer locks retain the validated BSP/dependency graph; the HX8394 pin is part of dependency resolution, not the physical panel selection.
- **Display:** `lcd_waveshare.c` replaces the old board backends for the JD9365 800×1280 MIPI-DSI panel. It retains the upstream presenter and PPA paths, with logical 1280×800 landscape RGB565, one BSP framebuffer, rotated flushes/strips, strip-completion synchronization and LCD readback. The upstream RGB bounce-buffer recovery metric does not apply to DSI. Display initialization, orientation, brightness and flush regression coverage were added.
- **Touch:** GT911 acquisition, coordinate transformation and controller identification are adapted to the panel. The experimental managed guest-touch route uses strict report acquisition and single-contact handling: no-data is not finger-up, only ready reports are consumed, invalid/unsupported reports are not delivered as valid contacts, and an uncertain acquisition is not treated as normal input. It is separate from the legacy route and does not qualify every touch/BLE combination.
- **Storage / SDMMC:** native slot 0, exclusive four-bit SDR up to 40 MHz, dedicated IO MUX, on-chip LDO channel 4 and a caller-owned 8192-byte PSRAM DMA bounce buffer aligned to 128 bytes. One mount attempt per boot; no blind retry, hotplug, format-on-failure or physical TRIM on native slot 0. Card information is published after successful mounting. Uncertain mount/cleanup retains potentially reachable DMA/LDO resources and prevents further admission.
- **SDK error preservation:** two independent reversible patches preserve the original transaction error across cache synchronization and preserve the original multi-block write error across diagnostic queries. They belong to a separate build SDK, never the pristine reference SDK. See [SDMMC patches](patches/esp-idf/5.5.6/README.md).
- **Transactional FatFs:** checked DiskIO/VFS registration and withdrawal, explicit SDMMC mount ownership, reverse-order rollback and retention when cleanup is uncertain. The runtime uses `esp_vfs_fat_sdmmc_mount_ex()` and stops startup on an uncertain SD lifecycle. The third patch is already integrated in `components/fatfs`; do not apply it again. Disk folder construction uses bounded copies while preserving the original length limit. See [FatFs patch](patches/fatfs/README.md) and [SD backend](tools/waveshare_sd_harness/README.md).
- **Audio:** ES8311/NS4150B replaces the previous board audio backends. BSP-owned I2S/I2C/codec resources are reused; the worker resamples to 22050 Hz, 16-bit dual mono, maintains frame pacing and volume/mute in NVS, and acknowledges cooperative stop before reuse. Failure does not authorize deleting a live worker or freeing its resources. The consumer must respect the audio lifecycle; for Mac3 the sample ring is cleared only when producer and consumer are quiescent.
- **Runtime lifecycle:** NVS is preserved on initialization failure (no automatic erase). Startup, pause, presenter holds, restart and audio stop have explicit readiness/ACK and failure paths; the console task stack stays in internal memory for NVS operations. A partial failure stops the machine rather than blindly starting again. `emu_restart()` now returns a boolean. Status/persistence work is excluded during restart. This is a fail-closed design, not proof of recovery from every hardware failure.
- **Console and USB:** UART diagnostics are separated from the native USB Serial/JTAG command channel. Screen/LCD dump error handling and console tooling are updated for Waveshare. Strict bounded LF/CRLF framing (127-byte payload), reserved HID namespace and explicit legacy/managed routing prevent malformed commands from falling through to machine-specific handlers. Managed mode admits only the documented common commands (`i`, `s`, `L`, `r`) and the managed `H` protocol; legacy disk/model commands are blocked.
- **Managed virtual input:** shared keyboard/mouse dispatcher, adapter, session/lease, ownership, boot identity, request, physical source and bundle components are integrated into the runtime. Keyboard and relative mouse input are delivered through existing machine callbacks, without adding a Mac-specific USB implementation. Session invalidation, ordering, release and ACK handling are distinct from guest-visible input confirmation; failure is not a reason to replay old input into a new session. The GT911 route, BLE bridge code and portable fixtures are present, but BLE and physical USB-A HID host support are not enabled. The native USB channel is a virtual input protocol, not a USB HID host.
- **Firmware identity and Linux Controller:** optional `H I` query returns EMUID v1 (project name, request nonce and boot identity); this checks consistency/freshness, not cryptographic authentication. Linux Controller was imported from RafaGS's original Linux controller, integrated with native libusb transport, ordered input ownership, managed capture and session handling. RC4 introduced the identity-required managed workflow; RC5 adds automatic profile admission and lifetime-bound UI. Mac3 is the only physically qualified registered profile. See [Linux Controller](tools/linux_controller/README.md) and [provenance](tools/linux_controller/PROVENANCE.md).
- **Radio and legacy board services:** Wi-Fi and BLE Kconfig paths are disabled; web management, network setup, NTP and network debugger access are therefore not part of this deployment. The legacy network/GUI sources are retained where appropriate, not advertised as available. ESP-Hosted/C6 integration is separate work in progress, not a released feature. Do not reset or reflash the ESP32-C6.
- **Validation infrastructure:** hardware bring-up consumer, host regression runners for display, SDMMC, FatFs, SD backend, disk folders and speaker, target compile/link harnesses, native HID bridge and extensive Linux Controller tests. The original host cores and tools remain, but the upstream multi-board build matrix is not a validated Waveshare release matrix.

### System Architecture

| Layer | Responsibility |
| --- | --- |
| Separate emulator consumer | Machine state, ROMs, RAM, emulated chips and model-specific input/display/disk callbacks |
| `components/emu` | Board startup, scheduling/pacing, presenter, input routing, console, disk image manager, storage and audio lifecycle |
| `components/musashi`, `z80`, `m6502`, `w65816`, `m6809`, `arm2`, `x86` | Shared CPU families; Musashi includes 68000/020/030 and configured FPU support |
| `components/emu8950`, `upd765`, `scsi`, `diskspace`, `dsp56k`, `am7990`, `z8530`, `usernet`, `term`, `rvjit`, `emudbg` | Additional shared emulation/support components retained from upstream; presence does not establish consumer or network qualification |
| `components/fatfs` | Local ESP-IDF 5.5.6 FatFs with exFAT and transactional SDMMC lifecycle |
| `boards/waveshare_esp32_p4_wifi6_dev_kit` | Hardware defaults and optional managed identity profile |
| `tools/waveshare_bringup` | Standalone peripheral diagnostic application (not an emulator) |
| `tools/linux_controller` | Linux client for managed USB input, captures, status and profile selection |

The consumer declares its machine through [emu_machine_t](components/emu/include/emu/emu.h): memory reservation, start/reset/frame callbacks, screen mode and line renderer, keyboard/mouse/touch callbacks, settings and disk operations. The runtime schedules emulation on core 1 and board services/presenter on core 0; consumers must honor the updated startup, pause and restart contracts. See the [Mac3 application](https://github.com/RafaGS/esp32mac3/tree/waveshare/main) for a concrete integration.

### Requirements

| Component | Requirement |
| --- | --- |
| Board | Waveshare ESP32-P4-WIFI6-DEV-KIT, tested P4 v1.3, dual core, 360 MHz |
| RAM / flash | 32 MiB PSRAM, 16 MiB flash |
| Display / touch | 10.1-DSI-TOUCH-A, JD9365, 800×1280 physical / 1280×800 logical, GT911 |
| Audio | ES8311 + NS4150B |
| Storage | FAT32/exFAT microSD, compatible ROM and bootable media provided by consumer/user |
| SDK | ESP-IDF v5.5.6 at `880a203ae603d08a94d06aa01e0d6761958e5e9e`, two SDMMC patches in an independent SDK |
| Toolchain | ESP-IDF ESP32-P4 RISC-V tools, Python environment, Git and CMake/Ninja |
| Reference dependency graph | Waveshare BSP 2.0.1, HX8394 2.1.0, esp_codec_dev 1.5.11, LVGL 9.4.0; use the consumer's `dependencies.lock.waveshare` rather than arbitrary new versions |
| Optional Linux Controller | Linux, Python ≥ 3.11, Tkinter, X11/XInput 2.2, libusb and appropriate USB permissions |

### Quick Start Guide

#### 1. Obtain the runtime and a consumer

Work in an independent directory. A working installation need not be deleted or reset. Reuse an existing clean checkout or use an independent clone when changing profiles. For a fresh install, run from an empty parent directory:

```bash
git clone --branch waveshare --single-branch https://github.com/RafaGS/esp32emu.git
git clone --branch waveshare --single-branch https://github.com/RafaGS/esp32mac3.git
```

ESP32EMU does not build an emulator from its root; the sibling consumer supplies the ESP-IDF application. The following reference revisions are pinned for the previous RC5 qualification (documentation commits may be newer):

| Repository / Repositorio | Commit |
| --- | --- |
| ESP32EMU Waveshare | `df42297a9f0d9d6555842931b1f12103393043ae` |
| ESP32Mac3 Waveshare (firmware source) | `3d4a20d2002f04853a9fb18de9a20eeda2c769af` |
| ESP-IDF 5.5.6 original | `880a203ae603d08a94d06aa01e0d6761958e5e9e` |

To rebuild the reference sources in disposable checkouts:

```bash
git -C esp32emu switch --detach df42297a9f0d9d6555842931b1f12103393043ae
git -C esp32mac3 switch --detach 3d4a20d2002f04853a9fb18de9a20eeda2c769af
```

A new upstream version or new dependency resolution requires review; pinned source versions alone do not guarantee byte-identical firmware.

#### 2. Install or reuse ESP-IDF 5.5.6

If the toolchain is installed, reuse it and the existing Python environment. For a new environment, obtain the exact SDK tag and initialize its submodules; keep this reference SDK pristine. Make a separate build SDK (a clean independent clone or previously verified build checkout). Do not apply patches to other IDF versions or the reference installation.

```bash
# New installation only / Solo para una instalación nueva
git clone --branch v5.5.6 --recursive https://github.com/espressif/esp-idf.git esp-idf-reference
(cd esp-idf-reference && ./install.sh esp32p4)

# Independent build SDK, if not already available / SDK de compilación independiente
git clone --branch v5.5.6 --recursive https://github.com/espressif/esp-idf.git esp-idf-build
export IDF_PATH="$PWD/esp-idf-build"
```

The commands below assume the parent of `esp32emu` is the working directory. Apply the two canonical SDK patches once after checking their hashes and applicability; if the build SDK is already patched, verify the exact diff and reverse applicability instead. Do not apply the archived FatFs patch again.

```bash
(
    set -e
    test "$(git -C "$IDF_PATH" rev-parse HEAD)" = 880a203ae603d08a94d06aa01e0d6761958e5e9e
    test -z "$(git -C "$IDF_PATH" status --porcelain)"
    patches="$PWD/esp32emu/patches/esp-idf/5.5.6"
    (cd "$patches" && sha256sum -c SHA256SUMS)
    for p in 0001-sdmmc-preserve-transaction-error.patch 0002-sdmmc-preserve-write-error.patch; do
        git -C "$IDF_PATH" apply --check "$patches/$p"
        git -C "$IDF_PATH" apply "$patches/$p"
        git -C "$IDF_PATH" apply --reverse --check "$patches/$p"
    done
    git -C "$IDF_PATH" diff --check
)
```

Stop on any failed check. Verify the build SDK diff. Source the build SDK environment:

```bash
source "$IDF_PATH/export.sh"
export ESP_IDF_VERSION=5.5.6
idf.py --version
```

#### 3. Hardware bring-up (optional, no ROM required)

The bring-up application exercises the same runtime board backends rather than separate drivers. Build it from a clean baseline checkout without the managed overlay:

```bash
bringup="$PWD/build-waveshare-bringup"
idf.py -C esp32emu/tools/waveshare_bringup -B "$bringup" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$bringup/sdkconfig" build
git -C esp32emu diff --exit-code -- tools/waveshare_bringup/dependencies.lock.waveshare
cat "$bringup/flasher_args.json"
```

Inspect the effective config, lock and flash plan. The bring-up application has its own partition layout; do not blindly flash it over an emulator or use its application partition without checking layout compatibility. For the validated 2026-12-20 baseline and the commands/workloads that were tested, see [VALIDATION.md](tools/waveshare_bringup/VALIDATION.md). Building it today is not a new hardware qualification.

#### 4. Integrate and compile an emulator consumer

The consumer's CMakeLists must select `esp32p4`, load its own defaults followed by `boards/waveshare_esp32_p4_wifi6_dev_kit/sdkconfig.defaults`, include `components.cmake` before IDF's project.cmake, set the consumer-specific `dependencies.lock.waveshare` and declare its own components. The reference [Mac3 CMakeLists.txt](https://github.com/RafaGS/esp32mac3/blob/waveshare/CMakeLists.txt) implements this; do not blindly reuse its ROM partitions or CPU defaults for a different machine.

Two profiles are available for the Mac3 example:

- **Legacy/base:** default console (legacy machine commands), useful for initial disk/model provisioning. Disable `CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE` in a disposable board-defaults checkout. The legacy USB transport has not been requalified.
- **Managed USB identity (opt-in):** enables managed keyboard/mouse, guest-touch trial and EMUID needed by Linux Controller RC5. Append the overlay once, in a separate disposable checkout before configuring a new build directory. Never concatenate it into the active runtime defaults. It also disables the codec backward-compatibility option.

```bash
board=esp32emu/boards/waveshare_esp32_p4_wifi6_dev_kit

# Choose ONLY one / Elegir SOLO uno:
# Legacy:
# printf '\n# CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE is not set\n' >> "$board/sdkconfig.defaults"

# Managed with identity / Gestionado con identidad:
printf '\n' >> "$board/sdkconfig.defaults"
cat "$board/sdkconfig.managed-usb-identity.defaults" >> "$board/sdkconfig.defaults"
```

Use one profile, not both in the same checkout/build configuration. For this documented deployment, Wi-Fi, BLE, web and network setup remain disabled. Compile Mac3:

```bash
# Use a fresh build directory for each profile / Nuevo directorio por perfil
build="$PWD/build-waveshare"
idf.py -C esp32mac3 -B "$build" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$build/sdkconfig" reconfigure
idf.py -C esp32mac3 -B "$build" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$build/sdkconfig" build
git -C esp32mac3 diff --exit-code -- dependencies.lock.waveshare
cat "$build/flasher_args.json"
```

Check that the generated `sdkconfig` contains the expected profile. For managed identity, the following must be enabled: `CONFIG_EMU_BOARD_WAVESHARE`, `CONFIG_USJ_ENABLE_USB_SERIAL_JTAG`, `CONFIG_EMU_HID_MANAGED`, `CONFIG_EMU_HID_USB_ONLY_TRIAL`, `CONFIG_EMU_HID_COMBINED_STAGING`, `CONFIG_EMU_HID_GUEST_TOUCH_TRIAL`, `CONFIG_EMU_HID_FIRMWARE_IDENTITY`. In both profiles confirm `CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE`, Wi-Fi, BT/BLE, setup and web are disabled. Do not proceed if the lock or effective configuration unexpectedly differs.

#### 5. Prepare storage, flash and first start

The consumer owns ROM and partition policy. For Mac3, provide ROMs in `mac/roms/` and disk images in `mac/` on the microSD; SD ROMs override the flash fallback and are not written automatically by `idf.py flash`. See [Mac3 deployment](https://github.com/RafaGS/esp32mac3/tree/waveshare#english-version) and [ROM provisioning](https://github.com/RafaGS/esp32mac3/tree/waveshare/roms#english-version). Copying a disk image alone does not insert it: names of inserted disks are restored from NVS; prepare an empty installation with the legacy profile first, verify the guest boots, then use the managed profile while preserving NVS. A new complete first-install sequence has not been physically qualified here.

Identify the physical ports using `lsusb` and `/dev/serial/by-id/`. The ESP32-P4 USB-UART bridge (`1a86:55d3`, often `/dev/ttyACM0`) is for flash/diagnostic UART0 (Mac3: 921600 baud). The ESP32-P4 native USB Serial/JTAG (`303a:1001`, often `/dev/ttyACM1`) is for managed commands. Linux ACM numbering is not a stable identity. Opening the native port through legacy CDC can cause a board reset.

Back up the existing flash and microSD first and check partition compatibility. For the Mac3 reference build, the expected flash plan contains only bootloader at 0x2000, partition table at 0x8000 and application at 0x10000. Use the actual generated flash plan, not those offsets for an arbitrary consumer. Do not use `erase-flash`; do not write ROM partitions implicitly, reset or reflash the C6.

```bash
# After backup and port/layout verification / Tras copia y verificación de puerto/layout
PORT=/dev/ttyACM0
idf.py -C esp32mac3 -B "$build" -p "$PORT" flash
```

For an update with a compatible bootloader and identical partition layout, use `app-flash` instead of `flash`. A build/flash of the ESP32-P4 is not an update to ESP32-C6 firmware. Check boot, NVS, PSRAM, LCD, touch, audio, SD mount, correct ROM and guest startup via UART diagnostics.

#### 6. Linux Controller 1.2.0rc5 (RC5) (optional)

After provisioning a bootable consumer with the managed identity profile, install the controller from the runtime:

```bash
cd esp32emu/tools/linux_controller
python -m venv .venv
.venv/bin/python -m pip install .
.venv/bin/linux-controller-auto
```

Select the native USB Serial/JTAG device (not the UART bridge). Do not run as root or allow a second client to own the same interface. `linux-controller-auto` selects the registered profile only after EMUID validation; `linux-controller` retains the RC4 explicit mode and `mac3-controller` the historical interface. Only Mac3 is registered and qualified on hardware. Keyboard, primary mouse button, reconnection, captures and status have been qualified; secondary click is not qualified. The ACK confirms processing, not necessarily guest-observable movement. Disconnect cleanly; captures/status can suspend input and rotate sessions. See [controller documentation](tools/linux_controller/README.md).

### Validation and Current Limitations

| Evidence | Scope |
| --- | --- |
| [Waveshare bring-up](tools/waveshare_bringup/VALIDATION.md) | Tested physical board: LCD, touch, audio, SD and concurrent 30/120/600-second workloads; 600-second test verified 2831 SD cycles, 185532416 bytes, no missing audio frames and stable final heaps. This is a historical bring-up result, not a guarantee of all workloads. |
| [SDMMC patches](patches/esp-idf/5.5.6/README.md), [transactional FatFs](patches/fatfs/README.md) and [SD backend](tools/waveshare_sd_harness/README.md) | Native fault models, ASan/UBSan, target compile/link checks; not proof of hardware DMA quiescence, power-loss safety, or hotplug. |
| [Runtime lifecycle](https://github.com/RafaGS/esp32emu/commit/18c646ca70a787f998c2136eca4fd2bf6464f8f2) | Validated lifecycle/audio consolidation, separate from CPU-core correctness or all error paths. |
| [RC4](https://github.com/RafaGS/esp32emu/commit/2fed4ecd50ac4b8999efd4cc97618c1be6705ea4), [RC5](https://github.com/RafaGS/esp32emu/commit/df42297a9f0d9d6555842931b1f12103393043ae) | RC4 3190 Python tests and basic Mac3 smoke; RC5 3340 tests, byte-identical wheels and physical automatic-profile Mac3 keyboard/mouse/reconnection/capture/status checks. These are controller/qualified configuration results; the firmware is not proven strictly byte-identical across builds. |

With the relevant toolchain and native GCC available, from the runtime root:

```bash
python3 tools/test_sdmmc_patches.py --idf-path /path/to/pristine-esp-idf-5.5.6
python3 tools/test_fatfs_transaction.py
python3 tools/test_waveshare_sd.py
python3 tools/test_disks_folder.py
python3 tools/test_waveshare_flush.py
python3 tools/test_waveshare_es8311.py
```

For SDK patch regression use the **pristine** reference SDK. For target integration use a verified build SDK and the documented runners; these tests are not flash operations. The Linux Controller host tests and native fixture instructions are in its README. Never treat a successful compile, simulated test or passing native bridge as evidence for unrelated physical configurations.

The Waveshare scope does not include Wi-Fi/ESP-Hosted, BLE, network services, physical USB HID host, Tab5/MaTouch or other consumer hardware qualification. The original multi-board [TODO.md](TODO.md), [debugger protocol](docs/debugger.md), build matrix and historical performance documents describe upstream features; they are not promises that those features run on this branch. Do not merge a newer upstream automatically.

### License

ESP32EMU is licensed under the **MIT License**, Copyright (c) 2026 Robert Lucencic. See [LICENSE](LICENSE). The shared cores keep their licenses (including Musashi MIT, emu8950 MIT); the local FatFs component retains ESP-IDF Apache 2.0 and ChaN's FatFs license. ESP-IDF, the Waveshare BSP and LVGL retain their respective licenses; see component manifests/license notices. Linux Controller is MIT; see its [LICENSE](tools/linux_controller/LICENSE) and [provenance](tools/linux_controller/PROVENANCE.md). No consumer ROM or system software is supplied by the runtime. Credit to the original author and upstream component maintainers; Waveshare adaptation and Linux Controller integration by RafaGS.

### Retrocomputing

See retrocomputing systems on the [timeline](https://retrocomputingmuseum.github.io/timeline.html) of our [Retrocomputing Museum](https://retrocomputingmuseum.github.io/).

---

<a id="versión-en-español"></a>

## Versión en Español

ESP32EMU es el runtime embebido común desarrollado originalmente por [Robert Lucencic](https://github.com/rlucencic/esp32emu) para Makerfabs MaTouch ESP32-S3 y M5Stack Tab5. Este fork lo adapta a la **Waveshare ESP32-P4-WIFI6-DEV-KIT**, conservando en lo posible los núcleos de emulación y las interfaces comunes independientes de la máquina.

El runtime forma parte del proyecto ESP32P4 emu: cada máquina sigue siendo una aplicación (consumidor) independiente, con su propia lógica, ROM y configuración. Enlaza con este runtime y pasa un `emu_machine_t` a `emu_run()`. ESP32EMU no es por sí solo un firmware emulador. La aplicación de bring-up es un consumidor de diagnóstico independiente.

El consumidor de referencia es [ESP32Mac3 para Waveshare](https://github.com/RafaGS/esp32mac3/tree/waveshare), que emula Macintosh LC II/III. Los demás consumidores originales de ESP32EMU no son automáticamente compatibles con esta rama. Sus núcleos de CPU y chips siguen disponibles, pero cada consumidor necesita su propia integración de compilación y cualificación física.

### Cambios en la Arquitectura Respecto al Original

El fork parte del commit upstream [f17b29f](https://github.com/RafaGS/esp32emu/commit/f17b29fca78450ed4c59bd55e11d83d96d2f2e1d). La comparación con la revisión de referencia de código Waveshare [df42297](https://github.com/RafaGS/esp32emu/commit/df42297a9f0d9d6555842931b1f12103393043ae) comprende 12 commits propios y 432 rutas de archivos versionados afectadas (274 añadidas, 32 modificadas, 126 eliminadas, contadas en ambos árboles Git). Véanse la [comparación completa de fuentes](https://github.com/RafaGS/esp32emu/compare/f17b29fca78450ed4c59bd55e11d83d96d2f2e1d...df42297a9f0d9d6555842931b1f12103393043ae) y el [historial de cambios](#changeset--historial-de-cambios). Las cifras no incluyen cambios documentales posteriores.

- **Compilación y especialización de placa:** `components.cmake` y `components/emu/CMakeLists.txt` exigen ESP-IDF 5.5.6 y target ESP32-P4. Se eliminan los perfiles MaTouch/Tab5 y sus ficheros específicos de LCD, host USB HID, teclado, carga y soporte de placa. Se eliminan los overrides IDF 6 y el componente local antiguo `esp_lcd`; se utiliza el controlador LCD oficial de IDF 5.5.6 y el override FatFs del repositorio. El BSP Waveshare es propietario de la asignación de pines. Las restricciones y locks de los consumidores mantienen el grafo validado de dependencias; fijar HX8394 forma parte de su resolución, no implica seleccionar ese panel físico.
- **Pantalla:** `lcd_waveshare.c` sustituye los backends anteriores para el panel JD9365 MIPI-DSI de 800×1280. Conserva el presenter y la ruta PPA upstream, con RGB565 lógico de 1280×800 en horizontal, un framebuffer del BSP, rotación de flushes y tiras, sincronización de finalización y lectura del LCD. La métrica de recuperación de bounce buffers RGB no aplica a DSI. Se añaden inicialización, orientación, brillo y regresión de flush.
- **Táctil:** se adaptan adquisición GT911, transformación de coordenadas e identificación del controlador. La ruta experimental de táctil invitado gestionado usa adquisición estricta de informes y contacto único: ausencia de datos no significa levantar el dedo, solo se consumen informes listos, no se entregan informes inválidos/no admitidos como contactos válidos y la incertidumbre de adquisición no se trata como entrada normal. Es independiente de la ruta legacy y no cualifica todas las combinaciones táctil/BLE.
- **Almacenamiento / SDMMC:** slot nativo 0 exclusivo, SDR de cuatro bits hasta 40 MHz, IO MUX dedicado, LDO interno canal 4 y buffer DMA intermedio en PSRAM de 8192 bytes propiedad del llamador y alineado a 128 bytes. Un intento de montaje por arranque; sin reintento ciego, hotplug, formateo tras fallo ni TRIM físico en slot 0. Se publica la información de tarjeta tras el montaje correcto. Ante montaje/liberación inciertos se conservan los recursos DMA/LDO potencialmente alcanzables y se impide nueva admisión.
- **Preservación de errores del SDK:** dos parches independientes y reversibles preservan el error original de transacción al sincronizar caché y el error original de escritura multibloque ante consultas diagnósticas. Se aplican a un SDK de compilación independiente, nunca al SDK de referencia limpio. Véanse los [parches SDMMC](patches/esp-idf/5.5.6/README.md).
- **FatFs transaccional:** registro y retirada comprobados de DiskIO/VFS, ownership explícito del montaje SDMMC, rollback inverso y retención ante limpieza incierta. El runtime usa `esp_vfs_fat_sdmmc_mount_ex()` y detiene el arranque ante un ciclo SD incierto. El tercer parche ya está integrado en `components/fatfs`; no se reaplica. La construcción de carpetas de discos utiliza copias acotadas manteniendo el límite original de longitud. Véanse [parche FatFs](patches/fatfs/README.md) y [backend SD](tools/waveshare_sd_harness/README.md).
- **Audio:** ES8311/NS4150B sustituye los backends de audio anteriores. Se reutilizan recursos I2S/I2C/códec del BSP; el worker remuestrea a 22050 Hz, 16 bits dual mono, conserva el ritmo de frames y volumen/mute en NVS, y confirma la parada cooperativa antes de reutilizar recursos. Un fallo no autoriza eliminar un worker vivo o liberar sus recursos. El consumidor debe respetar el ciclo de vida; Mac3 limpia su ring únicamente con productor y consumidor detenidos.
- **Ciclo de vida del runtime:** NVS se preserva si falla su inicialización (sin borrado automático). Arranque, pausa, retención del presenter, reinicio y parada de audio tienen disponibilidad/ACK y rutas de fallo explícitas; la pila de consola permanece en memoria interna para operaciones NVS. Un fallo parcial detiene la máquina en vez de reiniciarla a ciegas. `emu_restart()` devuelve ahora un booleano. Se excluye inspección/persistencia durante reinicio. Es un diseño de fallo cerrado, no una prueba de recuperación ante cualquier fallo físico.
- **Consola y USB:** se separa el diagnóstico UART del canal nativo de comandos USB Serial/JTAG. Se actualiza el manejo de errores de capturas framebuffer/LCD y la herramienta de consola. Framing LF/CRLF limitado (127 bytes de carga), espacio HID reservado y separación legacy/gestionado impiden que comandos malformados lleguen a manejadores propios de máquina. El modo gestionado solo admite comandos comunes documentados (`i`, `s`, `L`, `r`) y protocolo `H` gestionado; bloquea comandos legacy de disco/modelo.
- **Entrada virtual gestionada:** dispatcher común de teclado/ratón, adaptador, sesión/lease, ownership, identidad de arranque, requests, fuentes físicas y bundle integrados en el runtime. Teclado y ratón relativo se entregan mediante callbacks existentes de máquina, sin añadir una implementación USB específica de Mac. Invalidación, orden, liberación y ACK no equivalen a confirmar entrada visible en el invitado; un fallo no justifica reproducir entradas antiguas en una sesión nueva. Existen ruta GT911, bridges BLE y fixtures portables, pero BLE y host USB-A HID físico no están habilitados. El canal USB nativo es un protocolo de entrada virtual, no un host USB HID.
- **Identidad del firmware y Linux Controller:** la consulta opcional `H I` devuelve EMUID v1 (proyecto, nonce e identidad de arranque); comprueba consistencia/frescura, no autenticación criptográfica. Linux Controller se importó del controlador Linux original de RafaGS, integrado con transporte libusb nativo, ownership ordenado, capturas y gestión de sesiones. RC4 incorporó el flujo gestionado con identidad; RC5 añade admisión automática de perfil e interfaz vinculada a su sesión. Mac3 es el único perfil registrado y cualificado físicamente. Véanse [Linux Controller](tools/linux_controller/README.md) y [procedencia](tools/linux_controller/PROVENANCE.md).
- **Radio y servicios de las placas originales:** las rutas Kconfig Wi-Fi y BLE están deshabilitadas; gestión web, configuración de red, NTP y acceso al depurador por red no forman parte del despliegue. Se conservan las fuentes de red/GUI correspondientes, sin presentarlas como disponibles. ESP-Hosted/C6 es un trabajo independiente pendiente de integración, no una función publicada. No se debe resetear ni reflashear el ESP32-C6.
- **Infraestructura de validación:** consumidor de bring-up físico, runners de regresión host para pantalla, SDMMC, FatFs, backend SD, carpetas de disco y altavoz, harnesses de compilación/enlace target, bridge HID nativo y pruebas extensas de Linux Controller. Se conservan los núcleos y herramientas host originales, pero la matriz multi-placa upstream no constituye una matriz de despliegue Waveshare validada.

### Arquitectura del Sistema

| Capa | Responsabilidad |
| --- | --- |
| Consumidor emulador independiente | Estado de máquina, ROM, RAM, chips emulados y callbacks específicos de entrada, pantalla y discos |
| `components/emu` | Arranque de placa, planificación/ritmo, presenter, distribución de entradas, consola, gestión de imágenes, ciclo de almacenamiento y audio |
| `components/musashi`, `z80`, `m6502`, `w65816`, `m6809`, `arm2`, `x86` | Familias de CPU comunes; Musashi incluye 68000/020/030 y FPU según configuración |
| `components/emu8950`, `upd765`, `scsi`, `diskspace`, `dsp56k`, `am7990`, `z8530`, `usernet`, `term`, `rvjit`, `emudbg` | Componentes adicionales comunes de emulación/soporte conservados de upstream; su presencia no demuestra cualificación del consumidor ni de red |
| `components/fatfs` | FatFs local de ESP-IDF 5.5.6 con exFAT y ciclo SDMMC transaccional |
| `boards/waveshare_esp32_p4_wifi6_dev_kit` | Defaults de hardware y perfil opcional de identidad gestionada |
| `tools/waveshare_bringup` | Aplicación independiente de diagnóstico de periféricos (no emulador) |
| `tools/linux_controller` | Cliente Linux de entrada USB gestionada, capturas, estado y selección de perfil |

El consumidor declara su máquina mediante [emu_machine_t](components/emu/include/emu/emu.h): reserva de memoria, callbacks de arranque/reset/frame, modo de pantalla y render de líneas, teclado/ratón/táctil, configuración y discos. El runtime planifica la emulación en core 1 y los servicios/presenter en core 0; los consumidores deben respetar los contratos de arranque, pausa y reinicio actualizados. Véase la [aplicación Mac3](https://github.com/RafaGS/esp32mac3/tree/waveshare/main) como ejemplo concreto.

### Requisitos

| Componente | Requisito |
| --- | --- |
| Placa | Waveshare ESP32-P4-WIFI6-DEV-KIT, P4 v1.3 probado, doble núcleo, 360 MHz |
| RAM / flash | 32 MiB PSRAM, 16 MiB flash |
| Pantalla / táctil | 10.1-DSI-TOUCH-A, JD9365, 800×1280 físico / 1280×800 lógico, GT911 |
| Audio | ES8311 + NS4150B |
| Almacenamiento | MicroSD FAT32/exFAT, ROM compatible y disco arrancable aportados por consumidor/usuario |
| SDK | ESP-IDF v5.5.6 en `880a203ae603d08a94d06aa01e0d6761958e5e9e`, dos parches SDMMC en SDK independiente |
| Toolchain | Herramientas RISC-V ESP-IDF para ESP32-P4, entorno Python, Git y CMake/Ninja |
| Grafo de dependencias de referencia | BSP Waveshare 2.0.1, HX8394 2.1.0, esp_codec_dev 1.5.11, LVGL 9.4.0; usar `dependencies.lock.waveshare` del consumidor, no versiones nuevas arbitrarias |
| Linux Controller opcional | Linux, Python ≥ 3.11, Tkinter, X11/XInput 2.2, libusb y permisos USB adecuados |

### Guía Rápida de Uso

#### 1. Obtener el runtime y un consumidor

Trabaja en un directorio independiente. No es necesario borrar ni resetear una instalación funcional. Reutiliza un checkout limpio o usa un clon independiente al cambiar de perfil. Para instalar desde cero, ejecuta desde un directorio padre vacío:

```bash
git clone --branch waveshare --single-branch https://github.com/RafaGS/esp32emu.git
git clone --branch waveshare --single-branch https://github.com/RafaGS/esp32mac3.git
```

ESP32EMU no compila un emulador desde su raíz; el consumidor hermano aporta la aplicación ESP-IDF. Revisiones de referencia de la cualificación RC5 anterior (los commits documentales pueden ser posteriores):

| Repository / Repositorio | Commit |
| --- | --- |
| ESP32EMU Waveshare | `df42297a9f0d9d6555842931b1f12103393043ae` |
| ESP32Mac3 Waveshare (firmware source) | `3d4a20d2002f04853a9fb18de9a20eeda2c769af` |
| ESP-IDF 5.5.6 original | `880a203ae603d08a94d06aa01e0d6761958e5e9e` |

Para reconstruir las fuentes de referencia en copias desechables:

```bash
git -C esp32emu switch --detach df42297a9f0d9d6555842931b1f12103393043ae
git -C esp32mac3 switch --detach 3d4a20d2002f04853a9fb18de9a20eeda2c769af
```

Una nueva versión upstream o una nueva resolución de dependencias requiere revisión; fijar las fuentes por sí solo no garantiza identidad binaria estricta.

#### 2. Instalar o reutilizar ESP-IDF 5.5.6

Si ya tienes instalado el toolchain, reutilízalo junto al entorno Python. Para un entorno nuevo, obtén el tag exacto del SDK e inicializa sus submódulos; conserva intacto este SDK de referencia. Prepara un SDK de compilación independiente (clon independiente limpio o copia de compilación previamente verificada). No apliques los parches a otras versiones IDF ni a la instalación de referencia.

```bash
# New installation only / Solo para una instalación nueva
git clone --branch v5.5.6 --recursive https://github.com/espressif/esp-idf.git esp-idf-reference
(cd esp-idf-reference && ./install.sh esp32p4)

# Independent build SDK, if not already available / SDK de compilación independiente
git clone --branch v5.5.6 --recursive https://github.com/espressif/esp-idf.git esp-idf-build
export IDF_PATH="$PWD/esp-idf-build"
```

Los comandos siguientes parten del directorio padre de `esp32emu`. Aplica una sola vez los dos parches SDK canónicos, comprobando hashes y aplicabilidad; si ya está parcheado, verifica el diff exacto y la aplicabilidad inversa en lugar de reaplicarlos. No reapliques el parche FatFs archivado.

```bash
(
    set -e
    test "$(git -C "$IDF_PATH" rev-parse HEAD)" = 880a203ae603d08a94d06aa01e0d6761958e5e9e
    test -z "$(git -C "$IDF_PATH" status --porcelain)"
    patches="$PWD/esp32emu/patches/esp-idf/5.5.6"
    (cd "$patches" && sha256sum -c SHA256SUMS)
    for p in 0001-sdmmc-preserve-transaction-error.patch 0002-sdmmc-preserve-write-error.patch; do
        git -C "$IDF_PATH" apply --check "$patches/$p"
        git -C "$IDF_PATH" apply "$patches/$p"
        git -C "$IDF_PATH" apply --reverse --check "$patches/$p"
    done
    git -C "$IDF_PATH" diff --check
)
```

Detente ante cualquier fallo. Comprueba el diff del SDK de compilación. Activa su entorno:

```bash
source "$IDF_PATH/export.sh"
export ESP_IDF_VERSION=5.5.6
idf.py --version
```

#### 3. Bring-up de hardware (opcional, sin ROM)

La aplicación de bring-up ejercita los mismos backends del runtime, en vez de drivers independientes. Compílala desde un checkout base limpio, sin overlay gestionado:

```bash
bringup="$PWD/build-waveshare-bringup"
idf.py -C esp32emu/tools/waveshare_bringup -B "$bringup" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$bringup/sdkconfig" build
git -C esp32emu diff --exit-code -- tools/waveshare_bringup/dependencies.lock.waveshare
cat "$bringup/flasher_args.json"
```

Revisa configuración efectiva, lock y plan de flash. Bring-up tiene su propio layout de particiones; no lo flashees a ciegas sobre un emulador ni uses su partición de aplicación sin comprobar compatibilidad de layouts. Para el baseline validado el 20-12-2026 y las cargas probadas, véase [VALIDATION.md](tools/waveshare_bringup/VALIDATION.md). Compilarlo hoy no equivale a una nueva cualificación física.

#### 4. Integrar y compilar un consumidor emulador

El CMakeLists del consumidor debe seleccionar `esp32p4`, cargar sus defaults seguidos de `boards/waveshare_esp32_p4_wifi6_dev_kit/sdkconfig.defaults`, incluir `components.cmake` antes de project.cmake de IDF, fijar su `dependencies.lock.waveshare` y declarar sus componentes propios. El [CMakeLists.txt de Mac3](https://github.com/RafaGS/esp32mac3/blob/waveshare/CMakeLists.txt) lo implementa; no reutilices ciegamente sus particiones de ROM o defaults de CPU para otra máquina.

Dos perfiles están disponibles para el ejemplo Mac3:

- **Legacy/base:** consola por defecto (comandos de máquina legacy), útil para la preparación inicial de disco/modelo. Deshabilita `CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE` en una copia desechable de los defaults. El transporte USB legacy no se ha recualificado.
- **USB gestionado con identidad (opt-in):** habilita teclado/ratón gestionados, prueba de táctil invitado y EMUID requerido por Linux Controller RC5. Añade el overlay una sola vez, en un checkout desechable independiente antes de configurar un directorio de compilación nuevo. No lo concatenes a los defaults activos. También deshabilita la opción de compatibilidad antigua del códec.

```bash
board=esp32emu/boards/waveshare_esp32_p4_wifi6_dev_kit

# Choose ONLY one / Elegir SOLO uno:
# Legacy:
# printf '\n# CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE is not set\n' >> "$board/sdkconfig.defaults"

# Managed with identity / Gestionado con identidad:
printf '\n' >> "$board/sdkconfig.defaults"
cat "$board/sdkconfig.managed-usb-identity.defaults" >> "$board/sdkconfig.defaults"
```

Usa un perfil, no ambos en el mismo checkout/configuración de compilación. En este despliegue Wi-Fi, BLE, web y configuración de red permanecen deshabilitados. Compila Mac3:

```bash
# Use a fresh build directory for each profile / Nuevo directorio por perfil
build="$PWD/build-waveshare"
idf.py -C esp32mac3 -B "$build" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$build/sdkconfig" reconfigure
idf.py -C esp32mac3 -B "$build" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$build/sdkconfig" build
git -C esp32mac3 diff --exit-code -- dependencies.lock.waveshare
cat "$build/flasher_args.json"
```

Verifica que el `sdkconfig` generado corresponde al perfil esperado. Para identidad gestionada deben estar habilitados `CONFIG_EMU_BOARD_WAVESHARE`, `CONFIG_USJ_ENABLE_USB_SERIAL_JTAG`, `CONFIG_EMU_HID_MANAGED`, `CONFIG_EMU_HID_USB_ONLY_TRIAL`, `CONFIG_EMU_HID_COMBINED_STAGING`, `CONFIG_EMU_HID_GUEST_TOUCH_TRIAL`, `CONFIG_EMU_HID_FIRMWARE_IDENTITY`. En ambos perfiles comprueba que `CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE`, Wi-Fi, BT/BLE, setup y web están deshabilitados. No avances si el lock o la configuración efectiva difieren inesperadamente.

#### 5. Preparar almacenamiento, flashear y arrancar

El consumidor es propietario de la política de ROM y particiones. Para Mac3, aporta ROM en `mac/roms/` e imágenes de disco en `mac/` de la microSD; la ROM en SD prevalece sobre la alternativa en flash y no se escribe automáticamente mediante `idf.py flash`. Véanse [despliegue de Mac3](https://github.com/RafaGS/esp32mac3/tree/waveshare#versión-en-español) y [preparación de ROM](https://github.com/RafaGS/esp32mac3/tree/waveshare/roms#versión-en-español). Copiar un disco no lo inserta: los nombres de discos insertados se restauran de NVS; prepara primero una instalación vacía en modo legacy, comprueba el arranque invitado y después usa el perfil gestionado conservando NVS. No se ha cualificado físicamente aquí una nueva instalación completa desde cero.

Identifica los puertos físicos con `lsusb` y `/dev/serial/by-id/`. El puente USB-UART del ESP32-P4 (`1a86:55d3`, frecuentemente `/dev/ttyACM0`) se utiliza para flasheo/diagnóstico UART0 (Mac3: 921600 baudios). USB Serial/JTAG nativo del P4 (`303a:1001`, frecuentemente `/dev/ttyACM1`) es para comandos gestionados. La numeración ACM de Linux no es una identidad estable. Abrir el puerto nativo mediante CDC legacy puede reiniciar la placa.

Copia primero la flash existente y la microSD y comprueba la compatibilidad de particiones. Para la compilación Mac3 de referencia, el plan esperado incluye solo bootloader en 0x2000, tabla en 0x8000 y aplicación en 0x10000. Usa el plan realmente generado, no esos offsets para un consumidor arbitrario. No uses `erase-flash`; no escribas implícitamente particiones ROM ni resetees/reflashees el C6.

```bash
# After backup and port/layout verification / Tras copia y verificación de puerto/layout
PORT=/dev/ttyACM0
idf.py -C esp32mac3 -B "$build" -p "$PORT" flash
```

En una actualización con bootloader compatible y layout de particiones idéntico, usa `app-flash` en lugar de `flash`. Compilar/flashear el P4 no es actualizar el firmware del ESP32-C6. Comprueba arranque, NVS, PSRAM, LCD, táctil, audio, montaje SD, ROM correcta y arranque invitado mediante diagnóstico UART.

#### 6. Linux Controller 1.2.0rc5 (RC5) (opcional)

Tras preparar un consumidor arrancable con el perfil de identidad gestionada, instala el controlador desde el runtime:

```bash
cd esp32emu/tools/linux_controller
python -m venv .venv
.venv/bin/python -m pip install .
.venv/bin/linux-controller-auto
```

Selecciona USB Serial/JTAG nativo (no el puente UART). No ejecutes como root ni permitas un segundo cliente propietario de la misma interfaz. `linux-controller-auto` selecciona el perfil registrado solo tras validar EMUID; `linux-controller` conserva el modo explícito de RC4 y `mac3-controller` la interfaz histórica. Mac3 es el único perfil registrado y cualificado físicamente. Se han cualificado teclado, botón primario del ratón, reconexión, capturas y estado; el botón secundario no está cualificado. El ACK confirma procesamiento, no necesariamente movimiento observable en el invitado. Desconecta ordenadamente; las capturas/estado pueden suspender entradas y rotar sesiones. Véase la [documentación del controlador](tools/linux_controller/README.md).

### Validación y Limitaciones Actuales

| Evidencia | Alcance |
| --- | --- |
| [Bring-up Waveshare](tools/waveshare_bringup/VALIDATION.md) | Placa física probada: LCD, táctil, audio, SD y cargas concurrentes de 30/120/600 s; en 600 s se verificaron 2831 ciclos SD, 185532416 bytes, sin frames de audio perdidos y heaps finales estables. Resultado histórico de bring-up, no garantía para todas las cargas. |
| [Parches SDMMC](patches/esp-idf/5.5.6/README.md), [FatFs transaccional](patches/fatfs/README.md) y [backend SD](tools/waveshare_sd_harness/README.md) | Modelos de fallo nativos, ASan/UBSan, compilación/enlace target; no prueban quiescencia física DMA, seguridad ante pérdida de alimentación ni hotplug. |
| [Ciclo de vida del runtime](https://github.com/RafaGS/esp32emu/commit/18c646ca70a787f998c2136eca4fd2bf6464f8f2) | Consolidación validada del ciclo de vida y audio, independiente de la corrección del núcleo CPU o todos los caminos de error. |
| [RC4](https://github.com/RafaGS/esp32emu/commit/2fed4ecd50ac4b8999efd4cc97618c1be6705ea4), [RC5](https://github.com/RafaGS/esp32emu/commit/df42297a9f0d9d6555842931b1f12103393043ae) | RC4: 3190 pruebas Python y smoke Mac3 básico; RC5: 3340 pruebas, wheels idénticos byte a byte y pruebas físicas Mac3 del perfil automático, teclado/ratón, reconexión, capturas/estado. Son resultados del controlador/configuración cualificada; no se ha probado identidad binaria estricta del firmware entre builds. |

Con toolchain correspondiente y GCC nativo disponibles, desde la raíz del runtime:

```bash
python3 tools/test_sdmmc_patches.py --idf-path /path/to/pristine-esp-idf-5.5.6
python3 tools/test_fatfs_transaction.py
python3 tools/test_waveshare_sd.py
python3 tools/test_disks_folder.py
python3 tools/test_waveshare_flush.py
python3 tools/test_waveshare_es8311.py
```

Para regresión de parches SDK usa el SDK original **limpio**. Para integración target, utiliza un SDK de compilación verificado y los runners documentados; esas pruebas no flashean. Las pruebas host y el fixture nativo de Linux Controller están en su README. No atribuyas a una compilación correcta, prueba simulada o bridge nativo garantías sobre otras configuraciones físicas.

El alcance Waveshare no incluye Wi-Fi/ESP-Hosted, BLE, servicios de red, host USB HID físico, Tab5/MaTouch ni cualificación de otros consumidores. El [TODO.md](TODO.md) multi-placa original, el [protocolo del depurador](docs/debugger.md), la matriz de compilación y los documentos históricos de rendimiento describen funciones upstream, no promesas de funcionamiento en esta rama. No fusiones un upstream nuevo automáticamente.

### Licencia

ESP32EMU se distribuye bajo **MIT License**, Copyright (c) 2026 Robert Lucencic. Véase [LICENSE](LICENSE). Los núcleos comunes conservan sus licencias (incluidos Musashi MIT, emu8950 MIT); FatFs local conserva Apache 2.0 de ESP-IDF y la licencia FatFs de ChaN. ESP-IDF, BSP Waveshare y LVGL conservan sus respectivas licencias; consulta manifiestos y avisos de licencia de cada componente. Linux Controller es MIT; véanse su [LICENSE](tools/linux_controller/LICENSE) y [procedencia](tools/linux_controller/PROVENANCE.md). El runtime no aporta ROM ni software de sistema de los consumidores. Créditos al autor original y mantenedores upstream; adaptación Waveshare e integración Linux Controller por RafaGS.

### Retroinformática

Véanse los sistemas en la [línea temporal](https://retrocomputingmuseum.github.io/timeline.html) de nuestro [Museo de la Retroinformática](https://retrocomputingmuseum.github.io/).

---

<a id="changeset--historial-de-cambios"></a>

## Changeset / Historial de Cambios

| Commit | English | Español |
| --- | --- | --- |
| [b200f77](https://github.com/RafaGS/esp32emu/commit/b200f77815533fb2fa6d1537bcc0002ebd425e59) | Specialize build/runtime and remove other board/IDF6 backends | Especializar compilación/runtime y retirar otros backends de placa/IDF6 |
| [e053d3e](https://github.com/RafaGS/esp32emu/commit/e053d3e7b893f5ebd22ad2793a391ead75900851) | Adapt JD9365 display and GT911 touch | Adaptar pantalla JD9365 y táctil GT911 |
| [89b4854](https://github.com/RafaGS/esp32emu/commit/89b485409adccbfe8708cd9bec89567da78ae1ed) | Preserve SDMMC transfer errors, add SDK patches and regression | Preservar errores SDMMC; parches SDK y regresión |
| [9dafb49](https://github.com/RafaGS/esp32emu/commit/9dafb49b1e297960ae3d3e8157cec77f38249e0f) | Transactional native FatFs SDMMC mounting | Montaje SDMMC nativo FatFs transaccional |
| [853f6d3](https://github.com/RafaGS/esp32emu/commit/853f6d3bcd5ea9c3a94844b202dc47d50f76a8b0) | Integrate transactional Waveshare SDMMC backend | Integrar backend SDMMC transaccional Waveshare |
| [ff6a8c8](https://github.com/RafaGS/esp32emu/commit/ff6a8c8e5499e2886c4c474ea176b84a98444e4a) | Pin transitive HX8394 2.1.0 | Fijar dependencia transitiva HX8394 2.1.0 |
| [78e733c](https://github.com/RafaGS/esp32emu/commit/78e733c44b7fb2ac77a72ba653578fa117609b6f) | Bounded disk folder construction | Construcción acotada de carpetas de disco |
| [03432ed](https://github.com/RafaGS/esp32emu/commit/03432ed99958c1d97e457b64b8ddb936c47dce08) | ES8311 speaker lifecycle and ownership regressions | Ciclo de altavoz ES8311 y regresiones de ownership |
| [78d8ebc](https://github.com/RafaGS/esp32emu/commit/78d8ebc47a6b5b94b72501206e3ddcc13d71f8e6) | Concurrent hardware peripheral validation | Validación física concurrente de periféricos |
| [18c646c](https://github.com/RafaGS/esp32emu/commit/18c646ca70a787f998c2136eca4fd2bf6464f8f2) | Validated runtime lifecycle, console and audio integration | Consolidación validada de ciclo de vida, consola y audio |
| [2fed4ec](https://github.com/RafaGS/esp32emu/commit/2fed4ecd50ac4b8999efd4cc97618c1be6705ea4) | Managed USB HID, guest touch, firmware identity and Linux Controller RC4 | HID USB gestionado, táctil invitado, identidad y Linux Controller RC4 |
| [df42297](https://github.com/RafaGS/esp32emu/commit/df42297a9f0d9d6555842931b1f12103393043ae) | Automatic profile selection, Linux Controller RC5 | Selección automática de perfiles, Linux Controller RC5 |

Full source delta / Diferencia completa de fuentes: [f17b29f...df42297](https://github.com/RafaGS/esp32emu/compare/f17b29fca78450ed4c59bd55e11d83d96d2f2e1d...df42297a9f0d9d6555842931b1f12103393043ae).
