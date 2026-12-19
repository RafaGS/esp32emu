# esp32emu: the shared board runtime for the emulators

ESP-IDF components used by `../esp32ste` (Atari STE), `../esp32mac`
(Macintosh Plus/SE/Classic), `../esp32cpc` (Amstrad CPC and Plus),
`../esp32zx` (ZX Spectrum 128K, +2, +3), `../esp32pcw` (Amstrad PCW 8256 and 8512, a Z80; since 2026-12-02, in
development), `../esp32cbm` (Commodore 64 and
128), `../esp32xl` (Atari 800XL and 130XE), `../esp32msx` (MSX1, MSX2),
`../esp32gs` (Apple IIGS), `../esp32coco` (Tandy Color Computer 2 and 3,
a 6809 or 6309), `../esp32pc` (IBM PC/XT, an 8088), `../esp32ql` (Sinclair QL,
a 68008; since 2026-11-18, in development), `../esp32electron` (Acorn
Electron, a 6502; since 2026-11-18, in development), `../esp32sun` (Sun
SPARCstation 1, Tab5 only, its own SPARC core; since 2026-12-04, in
development: its PROM to `ok` on the serial port), `../esp32sgi` (SGI IRIS
Indigo R3000, Tab5 only, its MIPS core to come; since 2026-12-04, phase 1)
and `../esp32oric` (Oric
Atmos and Oric-1, a 6502; since 2026-11-19, in development, its repository
private for now) on two boards: the Makerfabs
MaTouch ESP32-S3 7" (target esp32s3, the default) and the M5Stack Tab5
(target esp32p4); and `../esp32mac2` (Macintosh LC and II, a 68020 and
the II's 68881), `../esp32mac3` (Macintosh LC II and LC III, a 68030
with its MMU), `../esp32arc` (Acorn Archimedes, an ARM2) and `../esp32ami`
(Amiga 500, 2000, 600 and 1200, a 68000 or a 68EC020), the Tab5 only. It is a library: it isn't built on its own. Build and
test through one of the projects (each has `EXTRA_COMPONENT_DIRS` pointing
here). ESP-IDF v5.5.6, C. The 68000 machines use Musashi (the LC and II
as a 68020: `CONFIG_M68K_68020`, with `m68k_set_fpu()`; the LC II and LC
III as a 68030: `CONFIG_M68K_68030`; the Amiga's 68000 or 68EC020 chosen at
run time: `CONFIG_M68K_RUNTIME`; a machine that never calls
`m68k_bus_error()` sets `CONFIG_M68K_NO_BUS_ERRORS`, the Amiga: the 68010
and up otherwise copy their 16 registers before every instruction, to
restart it after one; `CONFIG_M68K_PROGRAM_READS`, Musashi's
`M68K_SEPARATE_READS`: instruction words through the machine's
`m68k_read_immediate_16/32()`, PC-relative operands through
`m68k_read_pcrelative_8/16/32()`, the Amiga's 68EC020 instruction cache;
`CONFIG_M68K_PREFETCH`, Musashi's `M68K_EMULATE_PREFETCH` with the opcode
fetch through it too: the next word fetched ahead, so an instruction
writing over the next one runs the old word (no project uses it now: the
Amiga fetches ahead for its 68000 in its own callback, 2026-11-25).
`m68k_execute()` runs a quick loop while no trace bit is set and no
debugger looks as a slice starts (Musashi's README);
`CONFIG_M68K_HOST_LOOP`: the quick loop hands runs of instructions to the
machine's `m68k_host_run()`, which may fetch opcodes its own way (the
Amiga's 68EC020, 2026-11-26); `CONFIG_M68K_BUS_SLOTS`: every
instruction rounded up to whole 4-cycle bus slots, and
`CONFIG_M68K_DIVIDE_TIMING`: DIVU/DIVS at the 68000's data-dependent time
(both the ST's, 2026-11-29; an interrupt through a device's own vector now
costs the autovector's 44, not the table's 4; ADD/SUB/AND/OR #imm,Dn in
byte and word size 8 cycles, ADDA/SUBA.W #imm 12, not 10 and 14:
`m68kmake.c` gave every size the long forms' 2 more, 2026-11-30, found
by the ST's video counter sync and its `tools/cpuprobe.py` against
Hatari); on the P4 the CPU's state is reached from gp
(`M68K_STATE_ATTR`, `.sdata.m68k`: keep `m68ki_cpu` small, its 68030 MMU
page cache is apart); `CONFIG_M68K_PACKED_TABLE` (on by default for the
S3 only: its handlers lie within 64 MB, the P4's don't): the table copies
one 32-bit word an opcode, the handler's offset and its cycles, one load
before an instruction instead of two (the MaTouch's ST desktop 56-58% ->
63-65%, 2026-12-01); a machine that changes the cycle copy after
`m68k_use_table_copies()` calls `m68k_cycles_changed()` (the ST's slot
waits),
the Z80 ones the
Z80 core (the MSX with its `CONFIG_Z80_MSX` memory), the Commodores and the
Atari XL the 6502 core (the C128 the Z80 too), the IIGS the 65C816 core, the
Archimedes the ARM2 core, the PC the x86 core; the CPC and the +3 share the uPD765
(the PC and the PCW too, wired their ways); the PCW has the Z80 in T-states
and the uPD765.

Changes here affect every emulator: build all of them after any change, the
fifteen on both boards and the four for the Tab5 only (34 builds; only the
components a project requires get built: MINIMAL_BUILD).
`tools/build_matrix.py run --set all` builds them from fresh checkouts at
the revisions `tools/matrix.json` pins, with the host tests ("Build
matrix").

## The two boards

- **MaTouch** (`/dev/cu.usbmodem1101`): `idf.py build`, `sdkconfig`, `build/`.
  Every MaTouch project has `CONFIG_EMU_SPEAKER` on (2026-11-16, the user's
  choice: they connect the board's USB-to-UART port; the C64's defaults
  since 2026-12-02, when seven projects' `build/sdkconfig` on the Linux PC
  still had it off: an existing sdkconfig keeps its values). The speaker
  costs internal RAM: the C64 (BLE controller's code in flash) and the MSX
  (16 KB instruction cache) were down to 68 and 40 bytes during an upload
  (`../esp32cbm`, `../esp32msx`). Once a machine starts,
  the console and flashing are on that port (`/dev/cu.wchusbserial*`,
  921600 baud), the native USB port is gone; at the setup screen the console
  is still on native USB. The ST, PC and IIgs take
  `boards/matouch_120mhz/sdkconfig.defaults` after their own (2026-12-02):
  flash and PSRAM at 120 MHz (the flash's High Performance Mode through a
  DC-aware bootloader; ESP-IDF calls it experimental), 2.8 KB less internal
  RAM. The ST's desktop 63% -> 80%, the IIgs's boot dip 73% -> 90% and
  core 1 72% -> 66% at its desktop, the PC's boot core 1 ~83% -> ~79%. The
  Mac showed no gain and stays at 80 MHz with the others (100% with time
  to spare). An existing `build/sdkconfig` keeps what it has: set the
  file's values in it, or delete it.
- **Tab5** (`/dev/cu.usbmodem3101`, ESP32-P4 rev v1.0, ILI9881C + GT911
  version): `idf.py -B build-tab5 -DIDF_TARGET=esp32p4
  -DSDKCONFIG=$PWD/build-tab5/sdkconfig build` (and `-p PORT flash`); its
  sdkconfig lives in the build folder, from the project's
  `sdkconfig.defaults` then `boards/m5stack_tab5/sdkconfig.defaults` (the
  projects' CMakeLists.txt). After changing either, delete
  `build-tab5/sdkconfig` and `reconfigure`. Its components (BSP, esp_hosted,
  esp_wifi_remote, ...) have their own lock file, `dependencies.lock.esp32p4`.
- Both builds share the project's `managed_components/`: each target's solve
  removes the other's, which then come back from the component manager's
  cache, and that build compiles everything again (~2.5 min).
- Both boards running the same project have the same mDNS name: one of them
  becomes `<name>-2.local`, and after more restarts `-3`, `-4`, while the
  Mac's cache still answers the old names (`/api/info` says which board:
  `"board"`; the status's `board.name`, the web page's first Board row).
- The board code: `include/emu/board.h` picks `board_matouch7.h` or
  `board_tab5.h`; `lcd.c` (RGB panel) or `lcd_tab5.c` (MIPI-DSI through the
  BSP); `touch.c`, `sdcard.c`, `speaker.c` have both; `tab5.c` (charging, the
  C6, esp_hosted, the RTC), `tab5_keyboard.c` and `usb_hid.c` (USB keyboards
  and mice on its USB-A port: the BSP's USB host, espressif/usb_host_hid in
  boot protocol, the same callbacks as Bluetooth's; menuconfig
  `EMU_USB_HID`) only build for the Tab5. The HID driver uses the managed
  `espressif/usb` the BSP brings (on ESP-IDF 5.5 it stands in for the
  IDF's `usb`); the USB-C console (USB-Serial-JTAG) keeps working.
- `BOARD_LCD_H_RES` x `BOARD_LCD_V_RES` is the landscape picture everything
  draws (presenter, setup screen, `L` dumps, touches): 1024x600 or 1280x720.
  On the Tab5 `lcd_flush(y0, y1)` has the PPA turn those rows onto the
  720x1280 portrait panel; landscape (x, y) is panel (y, 1279 - x), the
  orientation esp32_basic uses with the Tab5 Keyboard below the screen. A
  self-test at start checks it ("PPA rotation is not the expected one").
  The presenter's rows skip that copy (2026-11-28): `lcd_put_strip()` has
  the PPA turn an 8-row strip from internal RAM (20 KB; the picture's
  columns, whole 32s, and 8 rows: the rotated DMA tail, DIG-734) straight
  into the panel's framebuffer, a quarter of the PSRAM traffic of a row
  written to the copy, read back and written again. Two strips, the PPA
  turning one (its own client, not blocking, `s_strips`) while the
  presenter makes the other; the second taken once the machine runs and
  only with 48 KB of internal DMA RAM left after it (`STRIP_RESERVE`:
  see the lessons, the low-power SRAM), else one strip, made after the
  last is turned; `lcd_strips_wait(n)` until at most n are left
  (the PPA's engine takes the clients' turns in order: `lcd_flush()`'s
  come after the strips before them); `lcd_read()` waits for all. The
  driver invalidates the cache over a strip's whole window in the panel's
  framebuffer (1.7 MB) as it's queued: ~33 us a strip, measured. The copy keeps the
  setup screen's pixels and black: an `lcd_flush()` over the picture would
  put stale rows back, so only the setup screen (drawn whole) and the
  presenter's clear (all black first) flush. `L` reads the panel back
  (`lcd_read()`).
- The setup screen is laid out for 1024x600: `SX()`/`SY()` scale it (exact
  on the MaTouch), `FONT_BIG` is 34 px on the Tab5, the default font 28.
  Machines' `view_width` is for 600 lines: `emu_view_width()` scales it.

## ESP-IDF 5.5.6 (2026-11-16)

Every project builds with 5.5.6 (from 5.5.4, since removed).
The same compiler (esp-14.2.0_20260121).

- **Install**: `/Applications/eim.app/Contents/MacOS/eim install -i v5.5.6
  -t esp32s3,esp32p4 -p $HOME/.espressif -n true --do-not-track true`
  (EIM sends usage data unless told not to). The build commands stay as
  they were (`$IDF_PATH/export.sh`, `IDF_PATH` from `~/.zprofile`, now
  v5.5.6), with the installer's Python: `tools/python/v5.5.6/venv`.
- **On the Linux PC** (the boards' build folders there too): EIM's
  `~/.espressif/tools/activate_idf_v5.5.6.sh`, as `bash -c '.
  ~/.espressif/tools/activate_idf_v5.5.6.sh > /dev/null 2>&1; idf.py
  ...' bash ARGS`. It takes itself as sourced only when `$0` is a shell's
  name (`bash`, `sh`, ...); otherwise it says "should be sourced" and
  calls `exit 1`, which ends what sourced it: a script file, or `bash -c
  '...' idf ARGS` (2026-11-30: a build loop ended at once, its message
  sent to `/dev/null`, nothing built).
- **Build folders made with 5.5.4 must start afresh**: `idf.py` refuses a
  folder configured with another Python ("Run 'idf.py fullclean'"), and the
  bootloader sub-build keeps the old ESP-IDF path in its own CMake cache.
  `fullclean` also deletes `build-tab5/sdkconfig` (it lives in the build
  folder): keep a copy and put it back.
- **The two copies** (`components/esp_lcd`, `components/fatfs`) were
  taken again from 5.5.6, with our changes applied as patches made from
  the old copies against 5.5.4 (`diff -ru`, `patch -p0`): both applied
  cleanly. 5.5.6 brought FatFs's exFAT/FAT32 fixes (CVE-2026-6682, -6683,
  -6685, -6687), and still has the RGB bounce-buffer bug (our change
  stays; `x 5/10/20` on the MaTouch: each put right at the next VSYNC).
  Since 2026-11-29 `vfs/vfs_fat.c` has one more change of ours (the
  lseek/stat guard, "esp32emu:" comments; the lessons): keep it in the
  next update. `idf6/fatfs` has the same code without it (no ESP-IDF 6 on
  the Linux PC to build it): add it there before a move to 6.x.
- **What changed** (5.5.5 and 5.5.6, from the commit titles between the
  tags; the GitHub notes are short and release-notes.espressif.com needs
  JavaScript): many Wi-Fi and NimBLE fixes (HID service discovery, bond
  store, crashes on disconnect, CVEs), Wi-Fi with PSRAM and
  `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` fixes, SD/FatFs, HTTP server and
  esp_event security fixes, `esp_timer` races; P4: the second core's branch
  predictor reaching PSRAM with the cache off, MIPI-DSI signal integrity,
  PPA/DMA2D races, USB host security fixes.
- **New defaults**: NimBLE pairing hardening (e.g.
  `BT_NIMBLE_SMP_REMOVE_BOND_ON_PAIR_FAIL_AS_CENTRAL`: a failed pairing
  drops the bond). Bluetooth keyboards and mice not tried yet.
- **Components**: the solve moved only the Tab5's mdns 1.14.0 -> 1.14.1
  and usb 1.6.0 -> 1.6.1 (esp32ste already had them).
- **The internal DMA reserve is shared now** (5.5.5): the pool
  `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL` sets aside is added with
  `MALLOC_CAP_DEFAULT` at its lowest priority (`esp_psram.c`,
  `esp_psram_extram_reserve_dma_pool()`), so plain `malloc()` takes from
  it once the rest of internal RAM is short. Measured with esp32ste, TOS
  2.06 4 MB high res: MaTouch 77-79% of real time (5.5.4: 76-77%),
  internal RAM free while running 57.3 KB (64.5 KB), minimum 39.5 KB
  (46.8 KB); during a 720 KB upload and download on the web page the
  minimum fell to 32.1 KB (5.5.4: unchanged, 46.9 KB). Both transfers
  worked. Tab5 (TOS 1.62): 100%, core 1 43% (42%), internal minimum 97.7
  KB. If something runs out of internal or DMA memory on the MaTouch
  (Wi-Fi, Bluetooth, the SD card), look here first. The other projects
  were built, not tried on the boards.

## ESP-IDF 6.1 (2026-11-16)

ESP-IDF 6.1.1 is installed beside 5.5.6 (by Espressif's installer,
EIM). esp32ste builds with either; the other projects still
name `components/` and build with 5.5 only, until they include
`components.cmake`.

**Decision (the user, 2026-11-16): stay on 5.5** (5.5.6 since that day,
"ESP-IDF 5.5.6" below). The boards run 5.5 builds; esp32ste keeps building
with both, as the test case for 6.x. Move
the others when there's a concrete reason (a component or fix that needs
6.x, 5.5's end of support), and before that profile the MaTouch's last ~2
points (below) and its internal RAM.

- **Environment**: `export.sh` fails (EIM's tools aren't where it looks);
  source `~/.espressif/tools/activate_idf_v6.1.1.sh`, which refuses to run
  from a script file, so: `bash -c '. ~/.espressif/tools/activate_idf_v6.1.1.sh
  >/dev/null 2>&1; unset IDF_COMPONENT_LOCAL_STORAGE_URL; idf.py ...'`. It
  points the component manager at a local mirror (older versions:
  esp_codec_dev 1.5.8 instead of 1.5.11): unset it.
- **Separate everything** from the 5.5 builds: build folders
  (`build-idf6`, `build-tab5-idf6`), `-DSDKCONFIG` in them for both boards,
  lock files (`dependencies.lock.idf6`, `.esp32p4.idf6`, set in esp32ste's
  CMakeLists.txt). Never configure two builds of one project at once: they
  race in `managed_components/` (FileExistsError, missing sources).
- **Code changes needed**: the two forks (`idf6/`), and `lcd.c`'s
  `bits_per_pixel` (`in_color_format` on 6). Nothing else in emu, Musashi
  or the ST core; GCC 15.2 and C23 gave no new warnings, with picolibc and
  warnings as errors (6.x defaults). The Tab5's BSP 1.3.0, esp_hosted
  2.12.9, esp_lvgl_port 2.8 (a deprecation warning: `on_refresh_done`) build
  unchanged.
- **New defaults** (a fresh sdkconfig; an existing one keeps the old):
  picolibc (no speed cost, ~7 KB more internal RAM free than newlib),
  default warnings and orphan sections are errors, FreeRTOS and ring
  buffers out of IRAM. The last two cost the MaTouch's ST 5 points of real
  time from PSRAM (TOS 2.06 4 MB high res desktop: 5.5.4 76-77%, 6.1 69-70%,
  `CONFIG_FREERTOS_IN_IRAM` 73%, + `CONFIG_RINGBUF_IN_IRAM` 73-75%; the
  console's UART driver uses ring buffers). esp32ste sets both; the ~2
  points left are GCC 15 or ESP-IDF itself (same flags but
  `-fzero-init-padding-bits=all`, `-fno-malloc-dce`). Tab5: no change (core
  1 40-42% on the TOS 1.62 desktop either way).
- **The RGB fix upstream**: 6.1 resets `bb_eof_count` at each VSYNC
  restart (the core of our change) but doesn't refill the bounce buffers
  after a frame out of step; `idf6/esp_lcd` adds that and the counter.
  MaTouch, `x 5/10/20`: each stall put right at the next VSYNC.
- **`idf.py flash`** writes only the regions changed since the last flash
  from that build folder, then verifies; after another project, use
  `flash -a` (everything).
- MaTouch internal RAM on 6.1 (both options on, picolibc): ~60 KB free
  while running against 64.5 KB on 5.5.4; the minimum 39.8 KB (47 KB).

## Layout

| Path | What |
|---|---|
| `components/musashi/` | 68000 core (Musashi, evansm7 fork) + `m68kconf.h` with the `m68k_host_*()` hooks; the FPU's FSAVE and FRESTORE take every control addressing mode the 68881/68882 do (since 2026-12-16: TOS 3.06 resets the TT's 68882 with FRESTORE abs.l at its first instructions, which ended in "unhandled"; sdltt, esp32ste's `ST_TT` build, the 68030's other user beside the Mac LC II/III); `m68k_set_fpu(2)` a 68882, its FSAVE frames (the TT's, 2026-12-17); `m68k_mmu_walking()` while the 68030's MMU walks its tables, supervisor data (the TT's tables at $700, 2026-12-17); `-DM68K_FETCH_CALLBACKS`: program-space reads (opcodes, extension words, PC-relative operands) through the machine's `m68k_fetch_memory_8/16/32()` after the MMU, what a 68030's instruction cache sees (the TT's cache and memory timing, 2026-12-17); a 68881's and 68882's instruction times from the MC68881/MC68882 manual (heads, tails, overlap with integer instructions; the 68040's unchanged; 2026-12-17: they had a 68040's few clocks, the TT's Float Math 2.6 times too fast, the Mac II's 68881 too); a 68030 runs FPU instructions only with `m68k_set_fpu()` on, else line 1111 (2026-12-17: they ran on any 68030, a stock Falcon looked as if it had a coprocessor; esp32mac3 sets its 68882 itself since); a 68020's or 68030's instructions for coprocessors 2-7 (a 68040's CINV/CPUSH among them) take line 1111 (2026-12-17, patch 0033: they ran as nothing, and FreeMiNT on the TT took its 68030 for a 68040); a 68030's CACR keeps bits 0-4 and 8-13 (patch 0034: bit 15 stuck, and the LC III's ROM then took it for a 68040); FMOVEM works out its address once and keeps the registers in their own order in memory (patch 0035, 2026-12-17: `fmovem.l fpcr/fpsr/fpiar,(d16,An)` read a displacement word for each register and ran on from the wrong place, FreeMiNT 1.19's context save on the TT; FMOVEM.X put every register at (An)'s one address); the FPU's operands take every addressing mode the 68881/68882 do (patch 0036, 2026-12-17: each read and write helper had its own few, `FMOVE.X FPn,(d8,An,Xn)` wrote nothing, InShape's IS_SHADE on the TT; abs.W missing or unsigned, packed operands three modes, FScc two, FMOVE.B/.W to Dn replaced the whole register); FINT and FINTRZ round in the extended format (patch 0037, 2026-12-17: they went through a long, 2e12 came back as 2147483647, and the Mac II's Calculator showed .02147483647 for every result); MOVEM.L to -(An) one long write a register on the 68030 and up, two words on the 68000 and 68020 (2026-12-17: the 68030's machines see a long write there now, as for every other long; the 68020's not, for esp32ami's translator, which writes two words for its 68EC020 and is checked against Musashi); a double fault (a bus or address error while its frame is written) halts the CPU at once: the frame's other words unwritten, the slice's time spent, `m68k_host_halted()` called (until 2026-12-01 the loop ran on after the halt: an Atari ST's stack walked down through its I/O registers, a blit of 65536 x 65535 words started there and the cycle count wrapped, the host hung); `test/` host tests (`make -C components/musashi/test`) |
| `components/z80/` | Z80 core (from the CPC): T-states with optional ZX contention, or CPC microseconds (menuconfig "Z80 core"); `Z80_READ_SPECIAL` sends reads of NULL banks to the bus (the C128's MMU); `Z80_MSX`: eight 8 KB banks (`Z80_BANK_SHIFT` 13) and accesses to `$FFFF` to `read_special`/`write_special` while `z80_ffff_special` is set (an expanded slot's subslot register); `z80_nmi()` (since 2026-12-02, the PCW's disk transfers): a falling edge of /NMI, pending as `int_line`'s bit 1 (`Z80_NMI_PENDING`) so the per-instruction test costs the others nothing (a machine that uses it keeps the bit when it sets /INT; the others write 0 or 1); `test/` zexdoc/zexall host test for each build (`z80_test_msx` too; the programs from github.com/superzazu/z80's `roms/`) |
| `components/w65816/` | 65C816 core (the IIGS): `rd`/`wr` tables of 65,536 page pointers, NULL to the bus callbacks (which may add `penalty` cycles and call `w65816_end_run()`); `vector_bank` (the IIGS reads vectors from its ROM, bank $FF); the code page cached as a pointer (`refill()`); helpers left to the compiler and `-Os` (forced inline it was 72 KB, twice the S3's instruction cache: ~850 cycles an instruction); `test/`: SingleStepTests (`ssts`), interrupts (`irq`), run against step (`diff`), `speed` |
| `components/m6502/` | 6502 core (from the Commodore): every bus cycle, all 256 opcodes, several CPUs at once, `m6502_run()` to the machine's next event; stalls from `stall_from` (reads only, or writes too with `stall_writes`: the Atari's HALT), and for the Atari's ANTIC tables of a line's busy and free cycles (`dma_free`, `dma_busy`, `dma_base`, `dma_len`, `dma_stop`) that it skips by itself, calling `bus.stall()` only past them or at `dma_stop` (WSYNC); slow pages
(`CONFIG_M6502_SLOW_PAGES`, `-DM6502_SLOW_PAGES`; off by default, the
Commodore's and Atari's code unchanged): a page with its `slow` flag set
is reached through its pointer on the next even cycle and takes two (the
Electron's 1 MHz RAM on 2 MHz cycles, without a bus callback: its MaTouch's
core 1 from 64% to 44% at the BASIC prompt); `linker.lf` keeps its jump table in internal RAM; `test/` Klaus Dormann's functional test and an opcode cycle table (`make -C components/m6502/test`) |
| `components/m6809/` | 6809 and 6309 core (the CoCo): instruction level with each instruction's documented cycles (the 6809's, the 6309's in emulation or native mode), all of the 6309 (E F W Q V MD, native mode stacking W, FIRQ with FM, TFM, the bit and register-register instructions, DIVD/DIVQ/MULD, the traps at `$FFF0`), the 6809's undocumented opcodes as commonly described; memory through 256-byte `rd`/`wr` pages (NULL: the bus callbacks), IRQ/FIRQ levels, NMI edges (armed once S is loaded), HALT, CWAI/SYNC; interrupt timing as the data sheet's cycle-by-cycle sequences (XRoar's): `m6809_set_interrupts()`/`m6809_nmi()` note when a line rose (between `m6809_run()`s at the last run's `until`, from bus callbacks in the instruction's last cycle), an instruction end sees a line latched by its last cycle's start, SYNC goes on 3 cycles after the latch, CWAI's handler 22 cycles after it or 6 after the latch (esp32coco's `docs/cpu-interrupt-timing-2026-11-24.md`); `M6809_HOST_HOOK` for host tracing; `linker.lf` keeps its jump tables in internal RAM; disassembler and debugger adapter; `test/`: table-driven cases, interrupt timing through `m6809_run()`, and every opcode's cycles and length against the data sheet (`make -C components/m6809/test test`) |
| `components/arm2/` | ARM2 core (the Archimedes): ARMv2 with the 26-bit PC/PSR in R15, the four modes' banked registers, exceptions and aborts, LDM/STM with ^, LDRT/STRT, rotated unaligned LDR (not LDM), SWP for an ARM250/ARM3 (`swp`), coprocessor instructions to the machine; memory through a table of 4 KB pages (host address + access bits: user/privileged read/write, slow, watched), the rest to the bus callbacks (which may abort, add wait states to `left`, call `arm2_end_run()`: the run then ends with the ticks it used); time in memory-clock ticks (S 1, N 2, I 1; `slow_s`/`slow_n` for ROM). `arm2_run()` is a threaded interpreter: one 4096-entry label table on bits 31-20 (the AL row a handler per data processing opcode and operand form, LDR/STR by size and offset, LDM/STM, B/BL; the other conditions through `cond_mask`, kept as the flags change; NV skipped), the PC, ticks and the fast page (`run_t.page`: the PC's, or ~0 while an interrupt is pending or the debugger is on) in registers, written back around callbacks; `ARM2_HOST_HOOK` for host tracing; `linker.lf` keeps its tables in internal RAM (the label table is 16 KB); disassembler (RISC OS style) and debugger adapter (`arch` "arm2", 26-bit addresses mapped by page); `test/`: `cases` (190), `diff.py` against Unicorn, `bench` (`make -C components/arm2/test test`; host MIPS don't predict the Tab5, see esp32arc's lessons) |
| `components/x86/` | x86 core (the PC): the 8088, 8086 and 80286 as models of one core, the 80386 an engine of its own (`x386.c`, only where `X86_HAS_386`: the host and sdlemu, for sdlpc's 386 machine, not the boards (the Tab5 ran a DX-20 at 43% of real time); real and protected mode, paging, V86, esp32pc's TODO 1; the 80486SX, DX and DX2 in it too since 2026-12-19, `c->i486`, sdlpc's 486 machine: the 486's instructions, CR0 and EFLAGS bits, the alignment check, #MF, its clocks beside the 386's (`CK()`) and an 8 KB cache's tags with a write buffer for its time (`x86_set_cache_bus()`), esp32pc's TODO 6 and CLAUDE.md "The 486"; the debugger's 386 and 486 (`emudbg_arch_x86_32`: 32-bit registers and addresses) and the disassembler's 32-bit forms (`x86_disassemble_code()`); `x86_poke8()` through the page tables; registers 32 bits for every model: `r.d[]`, the 16-bit ones `X86_REG16()`, the 8-bit ones at bytes 0/1, 4/5, 8/9, 12/13; the hot fields first in `x86_t`, the S3's loads reaching a byte only in its first 256 bytes) (the 8086s' aliases, shift counts, PUSH SP, FLAGS bits, divide error return, word wrap at FFFF and REP resume at the last prefix; the 286's 186 instructions, #UD, faults by longjmp, the 286's protected mode: descriptors, limits and rights (real mode's limits too: LOADALL's "unreal" segments), the segments' direct windows cut to their limits so the slow paths check them, CPL, call/interrupt/trap/task gates, task switches through the TSS, exceptions with error codes (`fault_err()`), the double fault and the shutdown (`bus.shutdown`, else `stuck`), IOPL, LLDT/LTR/LAR/LSL/VERR/VERW/ARPL/LOADALL, #NM from EM/TS; the 8087/287 coprocessor in `x87.c`, the 386's a 387 (`x86_set_fpu()`, `bus.fpu_error`; 80-bit registers kept exactly, FADD/FSUB/FMUL/FDIV/FSQRT exact with 128-bit intermediates, the transcendental functions through doubles; the 387's FSIN/FCOS/FSINCOS/FPREM1/FUCOM, affine infinity, its 28- and 108-byte environments by the operand size, real or protected by the CPU's mode; x86.c and x386.c read an ESC instruction's operand bytes, the written ones too, before it runs); the far transfers and interrupts go to cold `pm_*` functions that check everything before they change anything (a task switch's later faults are the new task's); lazy flags, 4 KB pages over 16 MB (host address + `X86_NO_READ`/`X86_NO_WRITE`, the rest to the bus callbacks); time in CPU clocks (documented clocks, EA times, the 8088's word transfers, a prefetch queue model: within 3.1 clocks of the chip on average; the 286's queue since 2026-12-19, 6 bytes a word a transfer in half clocks, a jump's target fetched before it runs, a clock for each data transfer (two at most), `-m 286 -t` 8 clocks short of the chip's cycles for most instructions (each test's own fetch and HALT), TOPBENCH's ATs within 1-7% (esp32pc's TODO 2); the 386: Intel's 386DX clocks, its bus's transfers, page-mode DRAM and a 16-byte prefetch queue against the bus time left (`x86_set_dram()`), a slow window for the ISA bus's video memory (`x86_set_slow()`); the DX's 32-bit address bus, the SX's 24); the BIOS trap `FE 38 nn` only inside `[trap_lo, trap_hi)`; the 8088/8086's undefined flags as the chips leave them (DIV/IDIV through their CORD microcode loop, MUL/IMUL, the BCD instructions, after MartyPC, MIT). Speed: one run loop per model with the instruction set inlined (`run_286()` in internal RAM on the P4, `X86_HOT`; the 8088/8086's and a debugger loop, taken when breakpoints are set at a run's start, in flash), the instruction's bytes through a host pointer kept in registers (`code_t`; the code window per page, `fetch_slow()` past it), each segment's direct window (worked out lazily at the first access after a load, cached by base; `x86_flush()` when the page table or A20 changes; the 386's walked only as far as the segment's limits reach, none while paging is on: every access through the TLB then), the 286's near jumps in the window moving the pointer, REP MOVS/STOS in bulk on the 286; `X86_HOST_HOOK`; `linker.lf` keeps its jump tables in internal RAM; disassembler (DOS DEBUG style); `test/`: SingleStepTests 8088 (3,007,000 tests) and 8086 (646,000) all pass with the undefined flags compared, the 286's real mode suite (1,478,000) but for 17 (protected mode: esp32pc's `host/tests/pm.S` and Minix 2.0.4), the 386's real-mode suite (a 386EX's: 1,758,699, `ssts -m 386`, `make data386`) but for 24 (`-m 386sx -t`: each opcode file's clocks against the 386EX's cycles); `-w` runs them with writable pages (the direct writes) (`make -C components/x86/test`, `make data` fetches the suites, ~0.9 GB, not in git; esp32pc's CLAUDE.md has the speed lessons) |
| `components/emu8950/` | Mitsutaka Okazaki's emu8950 (MIT, v1.2.2: YM3812/Y8950, the PC's AdLib), unchanged but for `include/`; `calloc`/`malloc` renamed to PSRAM-preferring wrappers and its .bss in PSRAM (`linker.lf`, when the project sets `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`); run it at the chip's rate (its rate converter uses doubles) |
| `components/upd765/` | uPD765A floppy controller with DSK/EDSK images (CPC, +3), and the PC's wiring (`upd765_wire()`: DMA with terminal count, the INT line, four units, multi-track; raw images through callbacks). The INT line falls at each SENSE INTERRUPT STATUS (IBM's XT BIOS asks once after a reset, then waits for the next seek's interrupt); on the PC an empty drive is still ready (its line tied high); `upd765_disk_track_ids()`/`upd765_disk_read()` read a DSK's sectors by ID (the free space). The PCW's (2026-12-02, all opt-in): `upd765_tc()`, the terminal count in non-DMA mode (a read ends normally after its sector, or at EOT instead of "end of cylinder" while the result is unread); the wiring's `exec_int` (INT from the execution phase's first byte to the result: its XBIOS moves a sector in the NMI that raises) and `wide_drives` (80-cylinder two-sided drives, the 8512's B:: a 40-track image on their even cylinders); since the 9256 and 9512 (the same day) `ready_motor` (ready only while the motor turns: LocoScript's model probe), `motor_track0` (a 3.5" drive's track 0 signal only with the motor), `pcw_units` (the later PCWs: unit 2 is drive 1, always ready; a command's unit, in its status bits, apart from the drive that answers), and `upd765_disk_create_sides()` (two-sided blanks). Speedlock +3 (Ocean's +3 disks, 1987-88; 2026-12-02, for every machine): an image whose track 0 says "SPEEDLOCK +3 DISC PROTECTION" has its sector 2 (CRC error, stored once) read with fresh bytes after the first 256 each time, as the weak half on the real disk reads; the loader reads it five times and hung on identical copies (`find_speedlock()`). The PC's data rate (2026-12-03, opt-in): `upd765_disk_readable()` makes a drive's disk unreadable (no IDs found: "missing address mark") while the PC's rate isn't the disk's, as on a real one; OS/2 1.1 tells 720 KB from 1.2/1.44 MB that way. A new disk reads |
| `components/dsp56k/` | Motorola DSP56001 core (2026-12-07; esp32sgi's Indigo's audio DSP, later the Falcon's; design and sources: `docs/dsp56001-sketch-2026-12-07.md`): the 56001's instruction set (not the DSP56002's additions), the data ALU exact to the bit (accumulators as int64 holding the 56-bit value << 8: fractional multiply, convergent rounding at the scaling mode's bit, the limiter on reads of A/B, E U N Z V C L), the AGU (linear, modulo, reverse carry), parallel moves read before the ALU and written after, DO/REP/ENDDO, the 15-level stack, OMR's map at the next instruction for data (since 2026-12-17, as Motorola's SIM56000 and Hatari have it: the manual asks for a NOP before the new map's data accesses, and the core gave the instruction after the change the old map; the Falcon's Sexy Eyes reads the sine ROM right after `ORI #4,OMR`, got the RAM's 0 for a cosine and drew its eyes edge-on) and three instructions late for fetches, fast and long interrupts with the IPR's levels, the data ROMs and the bootstrap ROM (dsp56k_rom.c, from the 1998 data sheet: the mu/A-law words checked against G.711, the sine against round(sin)), the host interface's two sides, the SSI by slots (`dsp56k_ssi_slot()` between runs, or since 2026-12-09 by frames on the machine's clock inside the runs: `dsp56k_ssi_frames()`, the machine's callback at the first instruction boundary at or past each frame, never between a fast interrupt's two words, none while RESET is held: a run needn't end at each of the Indigo's 96,000 words a second; the frame sets `attn` only with TIE or RIE; since 2026-12-17 TE set within a frame waits for the next frame sync, the machine's DSP56K_SSI_FIRST [UM 11.3.3.2]: a Falcon demo, Ribbit, set TE and TIE a few instructions before its handler wrote TX and has no underrun handler, and its next slot's underrun ran that empty vector forever; the Indigo marks every slot a frame's first, unchanged; `DSP56K_SSI_RX_ONLY` a slot of the receiver's own clock, the asynchronous mode's: the transmitter and TFS untouched, the Falcon's handshake transfers from DMA), a two-word JSR (JScc, JSCLR, JSSET) at a DO loop's LA-1 takes the loop's end first and stacks the loop's start, or the address after the loop on its last pass (since 2026-12-17: the manual allows it, the core stacked the address after the JSR and lost the loop's end; the Falcon's Gloop and Eko System), the SCI timer, ports B/C as GPIO; memory by 256-word pages (read, write, fetch; the machine's map in `ext`), the rest to bus callbacks with the BCR's wait states (by page: `dws`, `fws`, `pa`, worked out when the OMR, BCR or map changes; `dsp56k_set_bcr()`); **its speed** (2026-12-08, esp32sgi's Tab5, dsp56k_bench.h's two loads: the P4 runs ~0.8 RISC-V instructions a clock whatever the code's place, so instructions are what count, measured by minstret): `dsp56k_run()` takes the full step only while `attn` says an interrupt may be due or the mask changed (everything that can do either sets it: SR, the peripherals, pending sources, the machine's calls), else words run straight on by their decoded forms (`ops`: 512 in `dsp56k_t`, or the machine's table of one a P: address, `dsp56k_set_ops()`: IRIX's hdsp.lod playing sound decoded 44% of its words again in 512; tagged by the word, decoded again when memory differs; a fresh table holds W24, which runs by `execute()`, so one compare tells a decoded word), the parallel moves' common forms (no move, I, R, U, X:/Y: with register indirect, absolute and short absolute each its own, XY, L:, X:R/R:Y), MOVEP (to and from an on-chip peripheral its own), JCLR/JSET, JMP/JSR/Jcc/JScc to an address or by register indirect, MOVEC to and from M0-M7, NOP, the rest by `execute()`; the loop's clock and instruction count in registers, the run's fields within `dsp56k_t`'s first 2 KB (a RISC-V load reaches them in one instruction: further on three); interrupts and the idle wait alone by a short path of their own (a fast interrupt's two words by their decoded forms, a word that can't jump without the length check); the idle wait's frames by a path of their own (`idle_frames()`, 2026-12-14: with the PC at the machine's waiting loop, frame after frame without going back to the run's loop, the requests looked at in full once a frame and the SSI's flags between its fast interrupts, those whose words are a MOVEP with the SSI's data register by register indirect, then a NOP or a register-indirect move without an ALU operation, their memory on mapped pages, by those words' own code; anything else to interrupts(): esp32sgi's Tab5, where ~85% of hdsp.lod's frames come to the idle wait (a measurement build's counts, below), ~1,430 -> ~1,110 P4 clocks an idle frame, `D`'s idle load 1,268 -> 862 a word, core 0's DSP share at rest 49 -> 46%, the made-up sound at a play's start the same: the DSP's part of it is core 1 waiting at its sync, ~1/3; since 2026-12-16 each vector's two words worked out once a call (`idle_vec_t`, `idle_vec_plan()`: the page, the words, the level, the fields; the words compared with the plan at each interrupt, a new plan when they differ, all dropped when the levels change), the SSI's data register by its own code and the second word by its form (a store reads its register before Rn's update, a load writes it after): `D`'s idle load 182 -> 170 RISC-V instructions a DSP instruction (~730 a frame before: spread evenly over the two interrupts 65%, the requests 12%, the frame callback 14%, the wait's tail 7%), the Tab5's idle frames 1,085 -> 1,018 P4 clocks at rest and 1,201 -> 1,142 at a play's start, core 0's DSP share at rest 51 -> 48%, a play's start ~2% of the DSP's time (too little to see in the made-up sound); esp32sgi's IRIX playback in sgi_host old against new the same WAV to the byte; runcheck's hdsp.lod programs: half of them mostly idle waits with the SCI timer, a vector that keeps SSISR, the SSI now and then below the timer or masked, TIE or RIE off, a second word that loads, RX by (R7)+N7, vectors' memory in the peripherals or through the bus, the variants by a hash of the seed (by its bits 7 and up before, which the default run's seeds 1-300 never set: last round's variants hadn't run), and `idlebus_check()` (a vector writing the IPR, writing through the bus where the callback raises IRQA, stepping onto the bus; since 2026-12-16 an RX vector whose X: page is mapped onto P: page 0 so its own MOVEP rewrites it mid-call, TX second words `MOVE R3,Y:(R3)+` and `MOVE Y:(R3)+,R3`, and in the random programs the same two now and then); 29 bugs planted in it, 24 caught, 4 equivalent to the code, 1 behind a check no frame callback reaches; 2026-12-16 eight in the plan, all caught once those cases came: two had passed the old runcheck, stale words and a store reading Rn after its update); IRIX's idle on the board 2,260 -> 1,654 -> 1,284 P4 clocks an SSI word, the chime-like synthesizer 484 -> 245 -> 231 clocks (191 -> 166 RISC-V instructions) a DSP instruction, sgi_host's DSP time 40% less (2026-12-08; modulo addressing called the P4 ROM's `__clzsi2` for every access: no Zbb, a bit smear now); what didn't pay: everything inlined into one loop (code 5x, no faster), the requests kept as they change (more updates than arbitrations saved), internal RAM; a loop of one instruction no run can end (JCLR/JSET on an on-chip register's bit to itself, `JMP *`) passes to the run's end or the SCI timer's tick at once (`spin`: the PROM's TDE polls and end on the Indigo); a machine's waiting loop whose code it has matched (`dsp56k_idle_until(d, pc, clk)`, 2026-12-08: the loop at pc waits for the machine's counter, compared with A) passes its time at once at its start, interrupts taken and coming back to it, until clk, a change to A or a reset (esp32sgi's hdsp.lod COUNTER wait: IRIX's idle on the Tab5 48-50% -> 70-77%); the arbitration keeps each level's sources for the IPR (worked out again when it changes; the order within a level by masks, not a table in flash) and a fast interrupt's two words run in one `dsp56k_step()` (2026-12-08); the code in flash, no linker fragment (its hot functions in internal RAM made no difference on esp32sgi's Tab5: a machine maps them noflash itself only if its profile says so). **The translator** (`dsp56k_jit.c`, included by dsp56k.c in `DSP56K_JIT` builds: the P4's, the host's tests; 2026-12-08, the user's request for esp32sgi's chime): straight runs of code in the internal P: RAM and (since 2026-12-09) in the machine's code memory (`dsp56k_code_memory()`: esp32sgi's SRAM, hdsp.lod's P:$D000-$EFFF) into RISC-V (rvjit's `rv.h`), the parallel moves' common forms and the commonest ALU operations by code of their own (E U N from a table by the result's top 11 bits; Mn as the block expects it, checked: the core's at the translation, or what a MOVEC before it in the block set; X:/Y: by register through "fast" page tables: a page with no wait states as its host address less page x 1024; at an address the word holds, any mapped page, its wait states counted as it's translated), any other word that can't jump through the core's own code from within the block (`jit_one()`: the core's clock set to the word's start first, as bus callbacks and the peripherals read it), polls of SSISR/HSR/SSR to themselves (the spin's whole turns passed inside the block), the SSI's TX written; a block leaves at any word where the run would stop (`s1`, the clocks left), may be entered at any of its words, ends before a word that may jump and at a DO loop's end; writes into the P: RAM drop the blocks made from them (its write page NULL: the slow way), a new map, OMR or BCR drops all; blocks kept by P: page (`jit_page_t`, a pool of 64, taken when a run first reaches the page: the internal P: RAM or a whole page of the code memory, else `dead`, the interpreter's), a page of the code memory taken has the core's data writes into it the slow way in every space that maps it from then on (`jit_protect()`: slow_write() drops the blocks made from the word, at each P: address that aliases it), the machine's own writes (a host CPU's, a DMA's) come through `dsp56k_wrote()` (inline: a range check unless the translator is on and it's the code memory); a spinning poll in external memory pays the jump's pipeline refill each turn, as `jump()` does; a word the program itself keeps writing while blocks hold it (4 drops: code it patches, hdsp.lod's JMP target before each DMA) is left out of blocks until the map, OMR or BCR changes (`rewritten`, the stats' count). `dsp56k_end_run_at(d, clk)` (2026-12-09): a bus callback ending the run at a clock lowers `until` with `attn` (lowered alone, the short way and the blocks each ended the run at their next look, 6 clocks apart in esp32sgi's DMA; the short way alone had always ended it late). `dsp56k_jit_init(d, state, code, bytes)`; `dsp56k_jit_step()` (tests). Since 2026-12-09 a block takes the SSI's frames itself where only a frame stopped its run (`jit_more()`: a TDE poll's spin goes on across the word), ends after a plain JMP, takes a DO loop's end (LC counted down, on at SSH; the last pass by `jit_loop_out()`; one leaving after a word for attention takes it first, `jit_after()`) and goes on into the next block where the dispatcher would enter it (made, its scaling mode, no LA inside but its last word) without the dispatcher (`chained`), its cold paths in islands between words (conditional branches reach 4 KB). The bench's synthesizer on the Tab5: 231 -> 61 -> 42 P4 clocks (167 -> 48 -> 37 RISC-V instructions) a DSP instruction, 126% -> 89% of a core for 48 kHz stereo; esp32sgi's chime 847,053 dispatches -> 148,740 over four chimes (698,345 chains, 697,997 frames inside blocks), its samples the same; IRIX's idle (external P:, interrupts) unchanged; `D`'s idle load (IRIX's SSI interrupts) 1,207 -> 1,268 P4 clocks a word (the frames' clock compared with the timer's in the interrupt path). Peripheral reads and the SSI's TX write no longer set `attn` (none makes an interrupt due; the host's HRX and the ports' callbacks still do). Tests: `runcheck_jit` and `insncheck_jit` (the translator's code through `rvjit/host/rvsim.c`; every other runcheck program mostly parallel moves with polls and TX writes, registers on internal memory; insncheck words in the P: RAM, exact rounding halves); 12 bugs planted in the translator, 11 caught (the 12th was equivalent to the code), one in the narrower `attn` caught; 2026-12-09: every fourth runcheck program has its SSI words as frames from the core (and now and then a fast interrupt's second word the SSI's: a frame taken between a vector's two words was found so), every 32nd a fixed program (a block entered by chains from two scaling modes: that check wasn't reached by the random ones); planted: 9 in the frames' bounds (the shared paths' (spin, WAIT) only by `cases`), 10 in the chains and frames (8 caught, the timer's check after a frame equivalent), 7 in the loop ends (6 caught; the chains' LA check, the dispatcher's own rule, not reached: a block made outside a loop first entered by a chain inside it). Since the code memory (2026-12-09): every third runcheck program lies in external P: across a page's end above $07FF ($0BC0 in mode 0, $09C0 in mode 3 with the vectors and handlers external too: past a RISC-V immediate's reach), its pages aliased 8 pages down in P: and at the same address in X: (registers there: data writes into the code), the machine writing words of it between runs (`dsp56k_wrote()`); the Y:$FF00 page through the bus (a write to $FFF0+ ends the run a few clocks on by `dsp56k_end_run_at()`, the machine writing the clock it sees there: without `attn` 185 of 3,000 differ); `patch_check()` (the machine's writes leave no word out, the program patching its own leaves one); two in 32 a fixed one there (a DO loop chained to its start, a block whose last word's second word lies past the page's end written through X:, interrupts masked) that must chain; found a spinning poll without the refill at once, and (once above $07FF: IRIX found it first, the PROM's DO loop at $E033 never ending) two P: addresses given to `addi` as immediates; 16 bugs planted (the machine's writes ignored, no protection, the first alias only, no look back, the last word's second word, a two-word instruction's second word from the wrong page, the DO loop chain's page and offset, the alias list replaced, the poll's and JMP's refill in mode 3, slow_write() unreported, the next page's words not marked, the two immediates with and without rv.h's guard): all caught (the DO loop chain's two and the immediates under the guard only by the fixed program's chain count: a chain that finds no block only leaves, a block with a bad immediate isn't made). Later that day (the user's request: esp32sgi's hdsp.lod's DMA interrupt handler, its register save and restore at $E545-$E568) MOVEC to and from M0-M7 by code of its own (#xx, #xxxx, short absolute, absolute, register indirect, and to or from another register: dsp56k.c's H_EXEC, the translator's own form `HX_MOVEC_R`), an address a word holds looked up as it's translated (`static_mem()`: any mapped page with its wait states, port A's 2 for L:; X:$B000 has the Indigo's 4), Mn tracked through the block's MOVECs (`x->m`: the handler sets M0 to $FFFF before its moves, whatever the interrupted code had), and a page some block writes at an address of its own that a page of the code memory later takes drops every block (`baked`, `jit_protect()`: such a block had the page's host address in its code); sgi_host's playback: words handed to the core 1,436,742 -> 601,013 (all left are HPC1.5's registers through the bus, Y:$FFE0-$FFEC), the samples and instruction counts the same; the Tab5 (16-file sfplay, core 0, five profiles) `jit_one` 7.3% -> 3.4%, idle 16.0% -> 19.1%. runcheck's moves programs have such MOVECs and absolute L:/X:/Y: moves, `baked_check()` and `mtrack_check()` (no word handed over); insncheck more MOVECs; 18 bugs planted there, all caught (the I/O field's waits by insncheck only, the protection and the tracking by the two fixed checks; the M check on a linear block only once runcheck's MOVECs flipped Mn between $FFFF and small moduli). Next for the translator (esp32sgi's TODO.md, Audio; its shares of the DSP's time on the Tab5 at a play's start, 2026-12-16's measurement build: frames 31%, blocks 27%, words outside blocks 18%, other interrupts 11%, the dispatcher 9%; at rest the frames 42%): bus accesses from blocks (every word it still hands to the core in hdsp.lod is one of HPC1.5's registers at Y:$FFE0-$FFEC: the machine's callback called from the block, not the core's whole word), blocks going on across JSR, RTS, JSET/JCLR and Jcc (hdsp.lod's blocks ~6 instructions an entry: the dispatcher ~7% of the Tab5's core 0), the SSI's fast interrupts in blocks (two words, 96,000 a second; tried 2026-12-14: a block took them where a frame stopped it, through interrupts() with the vector's words checked straight, exact (runcheck, esp32sgi's playback the same to the sample), but on the Tab5 most of hdsp.lod's frames come while the DSP waits idle or runs outside blocks, 55,000 of a play's 10 s taken inside: core 0's profile and the made-up sound the same, reverted; runcheck kept what it gained: half its frames programs with hdsp.lod's vectors (now and then a long interrupt, a jump, a MOVEC to M3, a two-word move instead, or one the machine rewrites) and `vecdrop_check()`, the RX interrupt writing code blocks were made from through X:). **A measurement build** (`DSP56K_PATHSTAT`, off by default; esp32sgi's `SGI_DSPPATH=1` build, its console's `J` and sgi_host's SGI_DSPLOG print them): the SSI's frames counted by where they come (inside a block, at the idle wait, at a block's entry, outside blocks, in step()), the host CPU's clocks dsp56k_run() spends by path (the frames' callback, interrupts() at the idle wait and elsewhere, step(), blocks, words outside blocks), idle_frames()' own vectors; `dsp56k_pathstat()`. Used by esp32sgi's IP12 since 2026-12-07 (its docs/hardware.md "The DSP56001") and by esp32ste's Falcon since 2026-12-17 (`falcon_dsp.c`, in sdltt: the host interface, the bootstrap ROM through TOS's Dsp_ExecBoot, HREQ as the 68030's level 6). Not yet: AGU writes seen one instruction late, the mask's latency, port A contention (SIM56000 charges 2 clocks more for a data access while the program runs from external P:), the host's DMA modes, the SSI's internal clock, the debugger adapter. `test/` (`make -C components/dsp56k/test test`): `cases` (the bootstrap ROM loading through the host interface and from an EPROM, interrupts, the SCI timer, the SSI, the host flags, the one-instruction polls, a machine's waiting loop, the priority within a level, the IPR written between arbitrations, the SSI's frames from the core (a TDE poll's spin and WAIT ending at each, none while RESET is held, the catch-up), TE waiting for a frame sync, the receiver's own slots: 77), `programs.py` (149 programs assembled by a56, Quinn Jensen's free assembler, built from its archive by `build_a56.sh`: results worked out from the manuals' rules, the 16 conditions against a table over random CCRs), `roundtrip.py` (20,000 random words: disassembled, reassembled by a56, the words compared), `runcheck` (`dsp56k_run()` against `dsp56k_step()` on a `reference` core, which runs every word by `execute()`: random programs and vectors with outside events at the same clocks, SSI words, IRQA/IRQB, NMI, host accesses, idle waits; every register, the stack, the peripherals and all memory compared, the wait-state tables against tables built afresh), `insncheck` (each random word's decoded form against `execute()`), `bench` (`make bench`: dsp56k_bench.h on the PC; `bench_jit` the same through the translator, its time meaningless under rvsim but its RISC-V instructions a DSP instruction counted: the synthesizer 28.2 in blocks and 0.034 calls into C, 2026-12-09; the Tab5's 37 add the C around them); 44 planted bugs caught. dsprun (programs.py, diff_sim.py) runs the decoded forms. Found by the Indigo's PROM (2026-12-07): `DO #n`/`REP #n` with n's low byte $80-$BF ran as illegal (the register forms' invalid bits 15-14 = 10 checked on the immediate form too): 12 programs cover every count's byte pattern. **Against Motorola's own simulator** (2026-12-07): `test/diff_sim.py` (`make diff N= SEED=`: random programs by class, the oracle's assembled words run by both from the same registers, stack and memory, differences grouped, explained by its KNOWN rules or shrunk to a minimal case) drives SIM56000 3.2 and ASM56000 3.1 under DOSBox through `test/oracle/sim56.py`; `test/oracle/setup_oracle.sh <folder>` fetches DOSBox (Ubuntu's packages, unpacked) and Motorola's programs (bitsavers' DSPBIN_3.1) into a folder outside the repository, `SIM56_ORACLE` points at it (without it the target says so and passes). ~76,000 programs found 14 bugs, each now a programs.py case that fails on the old core: modulo addressing (a negative Nn, Rn outside its buffer, Nn = 2^k, Mn $8000-$FFFE), J*bit setting C, a DO loop ending on a two-word instruction, `dsp56k_insn_words()` for MOVEM absolute, `MOVE R0,X:(R0)+` storing the new R0, NORM's flags without a shift, stack location 0, CMPM at -1.0, the RESET instruction setting the BCR, reserved encodings run (class II absolute, ea 110 other than absolute/immediate, MOVEC #xx with bits 7-5 111), and three clock counts (MOVEP with a data ALU register, XY/L: moves with both halves external, Y:$FFC0+ on a mapped page). Every word the disassembler takes as invalid traps (all 2^24 checked) and the other way round. What still differs, and why, is in dsp56k.h's header (the pipeline effects, a DO loop's last pass, OMR's data map, SIM56000's quirks) |
| `components/rvjit/` | RISC-V (RV32IM) encoders for translating cores (`include/rv.h`, header only: labels, fixups; `RV_LABELS`/`RV_FIXUPS` a translator may raise) and `host/rvsim.c`, the host tests' interpreter of that code; since 2026-12-09 a 12-bit immediate or offset that doesn't fit cuts the block (`rv_imm12()`: `full`) instead of being encoded by its low bits (several code arenas, `rvsim_arena()`; a jump out of them calls the host function there; non-PIE builds, the heap kept low; `RVSIM_CALLS=1` counts those calls by function, printed at exit as addresses for `nm`: esp32sgi's IRIX boot showed which helpers its translated code still calls). From esp32sgi's MIPS translator (2026-12-08), which keeps its own copy for now; the DSP56001's translator and esp32sgi's sgi_host use this one |
| `components/z8530/` | Zilog Z8530 SCC (esp32sun's SPARCstation 1, esp32sgi's Indigo, esp32ste's TT for sdltt: one instance a chip, platform independent; moved from esp32sun 2026-12-05; `z8530_vector()` the interrupt acknowledge's vector, VIS and NV as WR9 says, since 2026-12-17 for the TT's level 5): asynchronous mode, the baud rate generator's timing and its zero count (an external/status source with WR15's ZC IE, since 2026-12-17: FreeMiNT 1.19's SCC driver on the TT counts 40 of them against the 200 Hz clock to tell its PCLK, and waited forever; an event only while armed, so the machines whose drivers never set ZC IE plan none), the transmit buffer and shift register, the receive FIFO at the line's rate, the interrupts (RR2's vector modified by status), a break; `linker.lf` puts it in internal RAM on the board (a machine polling it from code in PSRAM lost to its RAM's cache traffic: esp32sun's lesson); `test/` (`make -C components/z8530/test test`: the zero count against the manual's rule, 95 checks, 48 failing on the chip before it) |
| `components/am7990/` | The AMD Am7990 LANCE (moved from esp32sun 2026-12-17, as the SCC was): esp32sun's SPARCstation 1's Ethernet and the Riebl VME LAN card in esp32ste's TT (sdltt); the registers, the initialization block, the descriptor rings, the transceiver as the machine's `wire_send` and `am7990_wire_receive()` (esp32emu's usernet in the hosts), internal and external loopback; its checks are esp32sun's `chips_test` (`make -C ../esp32sun/components/sun4c/test build/chips_test`) |
| `components/term/` | A terminal on a serial line drawn into the picture (2026-12-05): what a workstation without a framebuffer talks to (the SPARCstation's ttya, the Indigo's console). 80 x 34 cells of Gallant 12 x 22 (NetBSD's font, BSD licence, `gallant12x22.c` from `tools/gallant2c.py`) centred in the machine's picture, what a VT100 and Sun's console do of ANSI X3.64 (cursor moves and addressing, erasing, the scrolling region with index and reverse index, inserting and deleting lines and characters, bold, underline and reverse video, ESC 7/8, the cursor's visibility, ESC c; since 2026-12-05: SunOS's vt100 init `ESC[1;24r ESC[24;1H` after a login had put the shell over old rows), `term_key()` HID usages to a US terminal's bytes; `test/` (`make -C components/term/test test`, 30 checks; planted bugs caught) |
| `components/scsi/` | SCSI targets for the machines' host adapters (2026-12-05; esp32sun's 53C90, esp32sgi's WD33C93A; the Macs' 5380 could): a direct-access disk, a CD-ROM (512-byte blocks by default as Sun's and SGI's drives were set, 2048 by MODE SELECT), a removable drive (SGI's SCSI floppies), on raw images through the machine's read/write callbacks, from the SCSI-2 standard. A transaction at a time (`scsi_select`, `scsi_message_out`, `scsi_command`, `scsi_data_in/out` in any chunks, `scsi_status`, `scsi_message_in`): the adapter keeps the bus's signals and timing (`busy_us`: what the drive would take). Unit attention after power-on, resets and medium changes, sense data, INQUIRY (EVPD 0 and $80), mode pages 1-5, 8, $A, $D, $E (geometry from the drive's or worked out from the size), READ/WRITE 6 and 10, READ TOC/SUB-CHANNEL/HEADER, FORMAT UNIT and REASSIGN BLOCKS taken (the data stays); never disconnects, rejects SDTR/WDTR (asynchronous). `test/` (`make -C components/scsi/test test`, 61 checks; planted bugs caught) |
| `components/usernet/` | A network of the host's behind a machine's Ethernet, in user mode as QEMU's slirp (2026-12-07; esp32sgi's Indigo through sgi_host and sdlsgi, esp32sun's SPARCstation through sun_host and sdlsun: IRIX 5.3 and SunOS 4.1.4 ping, resolve, fetch from the internet, telnet both ways): the guest's frames in (`usernet_from_guest()`), its frames out (`usernet_peek()`/`usernet_pop()` when its Ethernet has a buffer), `usernet_poll()` every few ms for the sockets and timers; BSD sockets (POSIX on the PC, lwIP's on the boards: not on a board yet). 192.0.2.0/24: the gateway .2 is the host (127.0.0.1) and the way out, answering ARP for every address but the guest's, ICMP echo, and RIP v1 announcing itself as the default route (the guest's routed picks it up); DNS .3 forwarded to the host's (`/etc/resolv.conf`) but what's about the virtual network answered at once (the host's resolver may never answer it: systemd-resolved let reverse lookups of 192.0.2.x time out, 10 s each): reverse lookups (.2 `gateway.usernet`, .3 `dns.usernet`, else no such name), inverse queries (SunOS 4.1.4's nslookup asks its server's name so: the same names, else not implemented), the two names' A records; the guest any other address, learned from its frames (.15 assumed until then). UDP flows as host sockets (a minute idle closes them); TCP ended in its own small TCP (MSS, the guest's window, go-back-N retransmission to it from 300 ms, FIN/RST, a 2 s linger) and carried on host sockets without Nagle; TCP port forwards from the host. A SLIP line instead of the frames (2026-12-17, `usernet_slip_from_guest()`, `usernet_slip_peek()`/`usernet_slip_pop()`: RFC 1055 bytes on an emulated serial port, the IP packets wrapped in a made-up Ethernet header, the ARP for the guest answered for it, broadcasts kept off the line, CSLIP dropped): STinG 1.06 on esp32ste's TT pings the gateway over Modem 1 (with HSMODEM's drivers). No IP fragments, options or multicast, no ICMP beyond the gateway. `test/` (`make -C components/usernet/test test`: a guest made of frames against real sockets on 127.0.0.1: ARP, RIP, DNS's own answers, ICMP, UDP, TCP both ways with a lost segment, a slow host reader, refusals, a forward; a SLIP guest made of bytes: a forward before it spoke, ICMP with escaped bytes, noise and over-long packets, UDP and TCP both ways, no broadcasts; about 298 checks (one a TCP segment received in the 200 KB transfer, so the count varies by one or two with timing); the slow host reader's socket takes part of a segment on Linux, and on macOS none (a send below BSD's low-water mark, 2048 bytes, goes whole or not at all), each checked; thirteen planted bugs caught: one more planted was equivalent to the code, one on a path loopback never takes, connect() failing at once) |
| `components/diskspace/` | Free space on disk images as their own filesystems count it, for the web page's drive bars (`include/diskspace.h`): FAT12/16/32 and MBR disks (`fat.c`: ST, MSX, PC, Archimedes DOS), MFS/HFS/HFS+, partition maps, ProDOS, DOS 3.3 (`apple.c`), CP/M 2.2/3 (`cpm.c`: CPC, +3), TR-DOS, D64/D71/D81 BAM (`cbm.c`), Atari DOS 2/2.5/MyDOS/SpartaDOS, RS-DOS and OS-9 (`coco.c`), ADFS old and new map (`acorn.c`), Sun disk labels with UFS and SGI volume headers with EFS (`unix.c`, 2026-12-05: swap and the whole-disk partitions left out, the installers' miniroots stay in swap; UFS free as df shows it, checked against SunOS 4.1.4's df to the KB); each reads through the machine's callback by offset and refuses figures that don't add up. The machines count where the image is safe to read (the emulation task or with it paused: at insert, a second after the last write, or after a flush) and keep the answer for `status()`. `test/`: a program per family with images made in it, matched against the machines' own DOS figures on the host (`make -C components/diskspace/test`). The Amiga counts its own (esp32ami's `space.c`) |
| `components/emudbg/` | The debugger for programs in the machines (`docs/debugger.md`, the VS Code extension `../esp32emu-vscode`): `emudbg.c` the protocol, breakpoints and steps (platform independent), `emudbg_freertos.c` the board's TCP server (port 6502, core 0), `emudbg_posix.c` the host builds' (`<M>_DEBUG=<port>`, `emudbg_host_run()`); `test/`: `dbg_test` (the commands and steps against the 6502 and Z80 cores) and `demo`, a bare 6502 or Z80 with RAM serving the debugger (the extension's tests run against it). The cores' adapters: `m6502_dbg.c`, `z80_dbg.c`, `w65816_dbg.c`, `m6809/m6809_dbg.c`, `musashi/m68k_dbg.c`, `arm2/arm2_dbg.c` |
| `components/emu/include/emu/emu.h` | The machine interface (`emu_machine_t`) and runtime API |
| `components/emu/emu.c` | Boot order, emulation task (core 1), presenter (its drawing in internal RAM on the S3, `PRESENT_HOT`: from flash/PSRAM it took the shared instruction cache from core 1's emulation, 3-6% of the PC's Wolfenstein 3D), stats, temperature, supervisor (touch: setup corner and machine touches; the main task shows the setup screen for it), pausing |
| `components/emu/setup_ui.c` | LVGL setup screen (status, WiFi, password, Bluetooth, pairing, drives, images) |
| `components/emu/web.c` + `web/index.html` | Web server and the page (one page for all machines, the sdl* ones built in too: it reads `/api/info`). Its bars judge their values (`judged()`, 2026-12-02): the page's green where good, through yellow and orange to its red where bad. Fills (`bar()`: the cores' load, PSRAM, the SD card, the drives' space, every row's bar; the machines send Free RAM as the part used) redden as they fill (by the square: half full yellow-green, 90% orange-red); levels (`levelBar()`: speed, green from 100% up; a Bluetooth device's battery) as they fall (80% yellow-green, 50% orange). The upload's progress bar keeps the accent colour. Uploads and downloads run in TRANSFERS tasks made at start (their stacks out of DMA-capable RAM: see "DMA RAM during web transfers") |
| `components/emu/disks.c` | Disk image folder, drives, NVS memory of inserted disks, blank disks |
| `components/emu/console.c` | Serial console (`include/emu/console.h` lists the commands), with `p [samples] [core]`: a 20 kHz sampling profiler of a core (1 the emulation, 0 the presenter, WiFi, ...); its buffer only as large as asked, from PSRAM or else internal RAM (a running Atari ST leaves the MaTouch ~200 KB of PSRAM: the old fixed 128 KB failed, `no samples`) |
| `components/emu/heap_watch.c` | The console's `h` in a measurement build (`CONFIG_HEAP_TRACING_STANDALONE`; not compiled otherwise): which callers hold internal DMA-capable RAM at its lowest ("DMA RAM during web transfers") |
| `components/emu/ble_hid.c` | BLE HID host: pairing, reconnecting, reports -> HID usages |
| `components/emu/usb_hid.c` | Tab5: USB keyboards and mice (boot protocol) on the USB-A port, the same callbacks as BLE's |
| `components/emu/net.c` | WiFi station + SNTP |
| `components/emu/lcd.c`, `lcd_tab5.c`, `touch.c`, `sdcard.c`, `speaker.c` | Board drivers; `include/emu/board.h` picks the board's header |
| `components/emu/tab5.c`, `tab5_keyboard.c` | Tab5: battery charging and its state (`battery.h`), the ESP32-C6 (power, esp_hosted, its Bluetooth controller; esp_hosted's received packets copied into PSRAM first, through its `g_hosted_osi_funcs`), the Tab5 Keyboard |
| `components/fatfs/` | ESP-IDF 5.5.6's fatfs with `FF_FS_EXFAT` 1 (from esp32_basic): exFAT SD cards; `vfs/vfs_fat.c` refuses positions and sizes the 32-bit `off_t` can't hold (EOVERFLOW, the size in `st_blocks`: see the lessons). Overrides ESP-IDF's for every project: update it with ESP-IDF |
| `components/esp_lcd/` | ESP-IDF 5.5.6's esp_lcd (without test_apps), one change marked `esp32emu` in `rgb/esp_lcd_panel_rgb.c` (+ `emu_lcd_rgb_resyncs` in its header): see the lessons. Overrides ESP-IDF's for every project and both boards (a `reconfigure` picks it up): update it with ESP-IDF |
| `idf6/esp_lcd/`, `idf6/fatfs/` | The same two for ESP-IDF 6 (6.1.1's, the same changes: `FF_FS_EXFAT` 1 and the guards in `ffconf.h`; the resync check in `lcd_rgb_panel_try_restart_transmission()`). See "ESP-IDF 6.1" |
| `components.cmake` | A project's `EXTRA_COMPONENT_DIRS`, included before ESP-IDF's `project.cmake`: `components/`, or with ESP-IDF 6 its folders but `esp_lcd` and `fatfs`, plus `idf6/` |
| `boards/m5stack_tab5/sdkconfig.defaults` | The Tab5's settings (PSRAM, esp_hosted SDIO pins, NimBLE over VHCI, fonts, speaker on) |
| `boards/matouch_120mhz/sdkconfig.defaults` | The MaTouch's flash and PSRAM at 120 MHz (the flash's High Performance Mode, a DC-aware bootloader), taken by the projects PSRAM holds back: the ST, PC, IIgs |
| `components/emu/json.c` | Small JSON builder for the web API |
| `tools/emu_console.py` | Console client (run with the IDF venv's Python, `-I`); `profile ELF [N [TOP [CORE]]]` runs `p` and names the hottest functions (the ROM's too: the S3's from its ROM ELF, the Tab5's P4 from `tools/rom/esp32p4_rev100_rom.txt`; a static name in several files gets its file) |
| `tools/rom_map.py`, `tools/rom/` | The P4's ROM functions where a chip's own ROM has them (`rom_map.py ROM.bin ROM_ELF`): its jump table (`__call_<name>`, the addresses ESP-IDF's rom.ld files use) read from the chip's ROM, dumped over the board's USB JTAG by OpenOCD with the machine running (the command in the script). `esp32p4_rev100_rom.txt` is the Tab5's v1.0 (see the lessons) |
| `tools/disk_api_check.py` | The web API's disk operations on a board in whatever state it is (`--state setup\|running\|paused`): `/api/info`, `/api/status`, `/api/disks` parse and agree, an empty drive's eject and a missing name's insert (409 while paused), `--new` every blank size `/api/info` offers (made, listed, deleted), `--unavailable` sizes refused with its reason, `--upload-mb N` an upload (by curl) under polling every 0.2 s, downloaded back and compared; it deletes only what it made |
| `tools/sd_soak.py` | SD reliability under load: `--boots N` restarts of a board (the MaTouch by opening its UART, the Tab5 by esptool's watchdog reset), each with the machine started (`--start`), console lines typed (`--type`, the console's T: a disk-heavy loop) and for `--minutes` uploads of `--upload-mb` random bytes downloaded back and compared, `/api/status` every second (the internal and DMA heap's lows, the uptime: a drop is an unexpected restart); `--before` console lines just before the transfers (e.g. `h 1`), `--stop` lines after; a JSON line a boot (`--log`), a table, `--console FILE` everything the console printed |
| `tools/heap_decode.py` | The console's `h` output (`HEAPGRP` lines) with the callers named through addr2line: `heap_decode.py CONSOLE.txt ELF ADDR2LINE` |
| `tools/build_matrix.py`, `tools/matrix.json` | The build matrix ("Build matrix"): `pin` records each sibling's HEAD in `matrix.json`; `run --set smoke\|variants\|all\|NAME:BOARD[:VARIANT],...` clones the projects at their pinned revisions beside esp32emu (`--emu tree`, the working tree through a symlink, or a revision) in `build/matrix/<date-time>`, builds each from a fresh sdkconfig (a variant's lines seeded first), runs the ROM-free host tests, writes `report.md` |
| `tools/test_presenter_snapshots.py`, `tools/test_tab5_flush.py` | The presenter's own code from `emu.c` and `lcd_tab5.c` under ASan/UBSan with the board mocked ("Display regression checks"); the snapshot test's panel turns strips later, as the PPA does, and checks none is written while queued |
| `tools/sd_folders.ps1` | An SD card's shared folders (until 2026-11-17: `roms`, `floppies`, `disks`, `atari`) into each machine's own (`<folder>/roms` for its cartridges and the ROMs that override the built-in ones, the cartridges from `cbm`, `coco`, `cpc`, `msx` there too; the Macs share `mac`), as rpi5emu's `tools/data_folders.sh` does the Pi's data folder. `-DryRun` only says. Runs on Linux too (`pwsh` 7.6, a .NET global tool on the PC: `dotnet tool install --global PowerShell --version 7.6.10`; 7.7.0's Linux package is missing on NuGet): checked 2026-11-18 on a made-up card with a file for every rule, nested folders right, a name already there kept |

## How a machine plugs in

- `emu_run(&machine)` from `app_main`. Order: NVS, `reserve_memory()` (the
  machine's big PSRAM blocks first), (Tab5: the clock from the RTC,
  charging, C6 power), SD card ->
  `storage(sd)`, disks restored, LCD, touch, console, (Tab5: esp_hosted),
  WiFi, web, (Tab5: the C6's Bluetooth controller), BLE, (Tab5 Keyboard),
  stats/temperature tasks, the supervisor (made here, idle until the
  machine runs: see the lessons), setup screen, `start()`; the setup screen comes back with `emu_set_message()` text when
  `start()` fails (e.g. no ROM). Then the emulation task, the supervisor
  set going (`s_supervising`), and `emu_run()` never returns: the main task waits to show
  the setup screen whenever the supervisor sees the corner held
  (`show_setup()`, `setup_loop()`; see the lessons).
- `start()` may be called again (setup screen choices changed, console):
  always with the emulation paused. If it can't get its memory any more,
  `emu_reboot_into_machine()` restarts the board straight into the machine.
- Setup screen choices: `get`/`set` (set saves). The buttons don't name the
  machine: Start before it starts, Back while it's paused, Reset at the top
  right. Changing a choice while running turns Back into Restart; if the
  restart fails, the runtime sets
  the old choices back and starts again. A `live` choice (the ST's CPU
  speed, Tab5 only) changes the machine as it's set, no restart; `set()` may run on
  another task, so the machine picks the value up between frames. The
  choice rows are in a box that scrolls (the user's request once the Amiga
  had five): as tall as the rows, or what the card's other lines leave
  (`fit_choices()`), so up to three look as before and more scroll
  instead of shrinking. Three rows fit closer (`tight` in setup_ui.c:
  54-pixel rows), four or more (the Archimedes, CoCo, PC, Amiga) keep
  those rows in a taller card (down to just above the buttons) with less
  padding, and the last ones show cut off under the others with the
  scrollbar beside them. Buttons choose on release (`CLICK_TRIG`) and a
  drag that starts scrolling drops its button (`choices_scrolled()`):
  LVGL's matrix would choose on press, and still sends RELEASED after a
  scroll. Up to six rows (`EMU_UI_MAX_CHOICES`). The buttons share 560 pixels; a row with a
  single button (the IIGS's memory on the MaTouch, shown but not choosable)
  gets one button's width in a row of four (140). A row whose buttons
  another choice decides (the MSX's memory: one 64 KB button for an MSX1,
  the mapper sizes for an MSX2) comes from the machine's `choice_names(i)`
  (NULL: the row's own names); the rows follow whenever a choice changes.
  It's a machine field, not an `emu_choice_t` one: the projects fill their
  choice rows positionally, and a new field there warns (-Wextra).
- A button name with a `\n` gets a second, smaller line under the first
  (`FONT_NOTE`: montserrat 20 on the Tab5, 12 on the MaTouch, which
  `CONFIG_EMU_SETUP_SCREEN` selects: an existing build needs `idf.py
  reconfigure` once, else it doesn't find them; at 3/4 of the text's opacity, readable on the checked
  button's blue too): the Macs' Monitor buttons, "640 x 480\nup to 256
  colours", their names per model from `choice_names()`. The button matrix
  draws a button's text as one label, so `choice_draw_task()`
  (`LV_EVENT_DRAW_TASK_ADDED`) makes that one transparent and draws a label
  for each line around its centre. Names without one look as before. Two
  lines fit a three-row card's rows (54 px, 64 on the Tab5: 30 + 27).
- **The Sound row** (the user's request, 2026-10-22: sound sometimes too
  loud, no way to lower it): with `CONFIG_EMU_SPEAKER` and a machine with
  `audio_render` (every one), the setup screen adds a last row of its own
  after the machine's choices (it counts in `tight`/`more`, not in
  `EMU_UI_MAX_CHOICES`): a mute button where the buttons begin (grey with
  a speaker, blue and a speaker with an X while muted) and a slider with
  its value (0-100). Both live; moving the slider unmutes; the slider goes
  grey while muted. The samples are scaled by the slider's square (an even
  feel), in `speaker.c` (the Tab5's codec stays at full scale);
  `CONFIG_EMU_SPEAKER_VOLUME` (60% of full scale) shows as 77 until one is
  set. NVS namespace `speaker` (`volume`, `muted`), the same for every
  project on the board, written as the setup screen closes (and by the
  console's `v [0-100|m]`). LVGL 9.4's slider moves only after 10 px of
  sideways drag and leaves a drag that scrolls the rows alone (checked:
  a swipe starting on it scrolled the Amiga's rows, the volume unchanged).
  Checked on the Tab5 (esp32ami: mute, the slider, restored after a
  restart); the loudness itself only by ear.
- Sound: the speaker's task counts the frames it had to make up when the
  machine was late (`speaker_missing_frames()`: dropouts heard as
  artefacts); the IIGS shows it with `i`.
- Inputs arrive from other tasks: `hid_key(usage, pressed)` (modifiers as
  usages $E0-$E7, each side separately), `hid_mouse(dx, dy, buttons)`,
  `touch(x, y, pressed)` in machine screen pixels (only if the machine sets
  it; the top-right setup corner is never forwarded).
- **The touchpad** (`touchpad(dx, dy, buttons)`, wins over `touch`): the
  touch screen drives the machine's mouse, the user's choice over the
  pointer jumping under the finger (2026-10-21: at higher resolutions the
  pointer's tip stays in sight, and a tap anywhere clicks). The
  supervisor's state machine (esp32ami's, which the user liked): touches
  anywhere but the setup corner; moving more than `TOUCHPAD_SLOP` (the
  panel's height / 90) moves the pointer as far as the finger goes on the
  picture (moves in machine pixels, the fractions kept); a tap clicks the
  left button (held 60 ms; the supervisor waits); touching again within
  300 ms of a tap drags with it; holding still 0.5 s holds the right one
  until the finger lifts. Each machine turns pixels into its mouse's
  counts (the ST, Macs, CPC: one each; the IIGS halves 320 mode's; the
  Amiga halves super-hires; the PC's mickeys of 640 x 400; the
  Archimedes' RISC OS 3's 3 OS units a count; the CoCo's joystick steps)
  and maps the right button (the Macs and IIGS: their one button, the
  Archimedes: Menu). Console tests: `t x y [ms]` taps, `t x y ms x2 y2`
  moves (the duration third). Checked on the Tab5 (2026-10-21) with those,
  screenshots measuring the pointer: slow drags move it as far as the
  finger on the picture within 1-3% on the Amiga, ST, Archimedes
  (640x480), IIGS (640 mode) and Mac LC (fast ones get the machine's own
  acceleration: Intuition, ADB); taps anywhere click (double taps open a
  disk on all five), a tap and a drag moves a window (Amiga, ST), the long
  press holds the right button (Workbench's menu bar), Menu (RISC OS's
  Filer menu), the one button (GS/OS's File menu); the setup corner still
  opens the setup screen. Not on the board: the MaTouch, the PC, CPC,
  CoCo, Mac Plus, LC III.
- Drives of different kinds (the CPC's floppies and cartridge slot): the
  up to 5 drives (`DISKS_MAX_DRIVES`; the CoCo's two floppies, hard disk,
  tape and cartridge: the drives page lays out five closer, 4 or fewer as
  before); optional `disks_config_t.accepts(drive, name)` limits the setup screen's
  image list for a drive, `takes_blank(drive)` its "New" button. The web
  page offers every drive; `insert()` refuses what doesn't fit.
- One image in one drive: `disks_insert()` ejects it from any other drive
  first (two drives writing one image would spoil it). Optional
  `disks_config_t.shared(drive, other, path)` keeps it there too where the
  machine gives each drive its own copy (2026-11-26: the Amiga's RP9
  packages with several floppies, each floppy drive a disk of its own).
  The setup screen's and web page's "(in X:)" name the last drive that has
  it.
- **Its own folder on the SD card** (`disks_config_t.folder`; one per
  machine since 2026-11-17, the user's wish: `zx cpc cbm coco apple2gs msx
  xl st pc ql arc amiga`, the three Macs sharing `mac`): its images, and in
  its `roms/` (since 2026-11-18, the user's call: the built-in ROMs come
  from the project's `roms/` through `idf.py flash`) the cartridges
  (`disks_config_t.cart_extensions`: the CBM's, CoCo's, CPC's and MSX's;
  `disks_path()` puts a name with one of them there, `disks_list()` lists
  them by plain name, only those some drive `accepts()`) and ROM files
  that override the built-in ones (`ROM_FOLDER` in `rom_store.c`, e.g.
  `SDCARD_MOUNT_POINT "/zx/roms"`, read before the flash partition; the
  cartridge drives' `accepts()` refuses their names: `rom_store_is_rom()`).
  Shared before: `roms/` for all, `floppies/` for the ST,
  Archimedes and Amiga (whose `.adf` and `.hdf` look alike), `disks/` for
  the Macs, the XL's `atari/`; `tools/sd_folders.ps1` moves an old card.
  The Pi's data folder is laid out the same (rpi5emu's `emu_rom_dir()`).
- **Offers for a disk** (optional, `disks_config_t.offer(drive)` and
  `take_offer(drive)`, the user's request 2026-10-22 for the Amiga's RP9
  games): a sentence for what the machine would do for the disk in a
  drive ("Ants wants an A500+: 1 MB chip RAM, ..."), NULL for nothing;
  taking it changes the machine's settings. The setup screen's disk page
  shows the first drive's offer on its status line and a button at the top
  right ("Set up and restart", before the first start "Set up and
  start"): it takes the offer and closes the screen, whose caller then
  restarts as for changed choices (the old ones back if it can't start).
  The web page shows each under its drive with a button: `/api/status`'s
  `offers` (`drive`, `text`), `POST /api/drive/<n>/offer` through
  `emu_take_offer()` (the same restart; a machine not started yet only
  gets the settings). offer() is asked every second by the web page:
  keep it cheap (the Amiga reads the manifest as the disk goes in).
- Disk changes from the setup screen, web page and console run inside
  `emu_paused()` (between frames). A machine that ejects a disk itself calls
  `disks_ejected(drive)` from the emulation task; NVS is written later from
  the stats task. The setup screen's disk page reads the drives and
  `takes_blank()` again once a second while it's shown (2026-12-03): the
  web page's inserts and ejects before Start, or an ST's AHDI.IMG uploaded
  or deleted, used to show only after leaving the page and coming back.
- Web page script (optional): `web_script`..`web_script_end` (usually an
  `EMBED_FILES` file) is served as `/machine.js`; `/api/info` says
  `"script": true` and the page loads it before setting up the drop area.
  It calls `registerConverter({description, extensions, convert(name,
  bytes, {isImage, log})})`, which returns `[{name, data}]` images: files
  with those extensions (also inside ZIP files) are converted in the browser,
  then uploaded as usual. The Mac uses it for StuffIt/BinHex archives.
  It can also call `registerPacker({description, pack(name, files, ctx)})`
  (the PC's): the files that are neither images nor a converter's (loose,
  from dropped folders, whose paths `dropped()` reads through
  `webkitGetAsEntry`, or a ZIP's, with their folders) are packed together
  into images `[{name, data}]`, named after their common top folder, the
  ZIP or "FILES". With a packer the file picker takes any file. Files are
  `{path, data, date, extra}`: a ZIP entry's `extra` is its extra field
  from the central directory (the QL's packer takes each file's QDOS
  header from there: ID $FB4A; since 2026-11-18).
- Folders as drives (optional, `disks_config_t.folders`, the PC's): the
  disk folder's subfolders are listed too, as `NAME/`; `insert()` gets the
  path with the slash; `disks_can_insert()` (the web's drive PUT) accepts
  them; `/api/disks` marks them `"folder": true` and the page offers only
  Insert for them (no download, replace or delete).
- Uploads from the page go through `XMLHttpRequest` (`put()` in index.html):
  `fetch()` can't report an upload's progress. The log line shows the
  percentage, rate and time left over a bar, then "writing it to the SD
  card" until the board answers (the Tab5 takes the whole file into PSRAM
  first). A 20 MB image to the Tab5: 0.5-1.9 MB/s.
- Status: `status(j, EMU_STATUS_ROWS)` adds `emu_json_row()`s for the
  machine card (`emu_json_row_bar()` with a percentage: a bar, e.g. free
  memory), `status(j, EMU_STATUS_DRIVES)` adds `emu_json_drive()`s
  (`emu_json_drive_space()` with the disk's free space and size: "N free
  of M" and a bar under the drive; every machine reports it, checked on
  the Tab5 2026-10-21, the C64 on the host only). status() runs on the
  HTTP task: it only reads figures the machine keeps. The machine cards
  show live state (2026-11-19, every machine: the mode, resolution and
  colours, memory paging, palette swatches, the sound chip's channels, the
  keys' places, the disks); the whole reply must fit `STATUS_SIZE` in
  `web.c` (8 KB since then, 4 KB before: the cards run to ~2 KB of HTML
  inside JSON).
- Presenter: `render_line()` at the machine's resolution, scaled to
  `emu_view_width()` x the panel's height (centred) when
  `screen_signature()` changes, then `lcd_flush()` of the rows it wrote;
  `EMU_SCALE_SMOOTH` filters (1-bit pictures at odd factors), `NEAREST` doesn't.
  A frame may say otherwise (`emu_screen_t`, 0 for the default): its size
  on the panel (`view_w`, `view_h`, centred, the margins cleared when it
  changes) and the columns shown (`src_x`, `src_w`); the Amiga's
  super-hires frames, 1440 wide, show 1280 columns one to one. Sources up
  to 1536 wide on the Tab5 (1024 on the MaTouch, whose presenter buffers
  stay at the machine's own width: internal RAM). Touches follow the
  presenter's last geometry. Callers zero their `emu_screen_t`.
  Which lines changed: each line rendered and hashed (every 40 ms), or,
  with the machine's optional `line_key(y)` (a value that changes whenever
  the line's picture does: esp32mac3's, its VRAM's writes counted per 512
  bytes; esp32ste's, its screen memory's, with each line's colours), only
  the lines whose keys changed are rendered (each key read
  before its line, so the machine bumps a key after the write it
  describes), every 2 s (`AUDIT_MS`) the hashes compared all the same. With
  keys the presenter looks after every emulated frame (the emulation task
  wakes it, `s_present_task`) under a budget of `PRESENT_ROWS_PER_S`
  panel rows a second (30 whole pictures on the Tab5, 25 on the MaTouch:
  as many as it drew every 40 ms before, its framebuffer being what the
  panel's refills read; a round over its share makes the next ones wait).
  esp32mac3 (2026-11-28, its `docs/cpu-cost-2026-11-28.md`): a scrolled
  window ~15 pictures a second instead of 6.5, a pointer's move on the
  panel in 25-30 ms instead of ~60, and the LC III's CPU 7% faster
  meanwhile. esp32ste (2026-11-28, Tab5): a full screen scroll ~21
  pictures a second instead of ~11, GEM's pointer 25 ms instead of 51.
  The PPA turns a strip while the presenter makes the next (2026-11-29,
  two strips, `lcd_strips_wait()`): a whole changed picture (90 strips of
  1152 pixels) 29 ms instead of 49 (9 of them waiting for the PPA instead
  of 27), so the scroll reaches the budget's every second frame (24
  pictures a second at 50 Hz); with the budget at 50 pictures, ~35 a
  second, unevenly, core 0 76% busy instead of 54% (not taken). 16-row
  strips would halve the PPA's time (14 ms a picture: each panel row's
  write 32 bytes instead of 16) and take the wait away, but need 40 KB
  blocks: esp32ste's largest free one is 39 KB. On the Tab5 esp32ste and
  esp32mac3 take two strips (97 and 90 KB of internal DMA RAM free),
  esp32ami one (9 KB: as before, its panel the same pixels and its speed
  100%); the panel read back (`L`) the same as with the blocking strips on
  all three. `tools/test_presenter_snapshots.py` (576 cases) runs every
  case through strips and the framebuffer against the framebuffer's
  unkeyed picture (the panel mocked, starting as garbage), with the keyed
  cases (a change after a line was rendered, a change no key saw, which
  only the audit puts right, the picture's size changed) and a budget that
  makes rounds wait.

- Debugger (`emudbg.h`): the machine core (not `main/`, so the host build
  has it too) fills an `emudbg_machine_t` with its CPUs (`emudbg_cpu_t`: a
  name, the core's adapter `emudbg_arch_6502`/`_z80`/`_65c816`/`_68000`/`_6809`/`_arm2`,
  the core's state, peek/poke when the core can't see memory by itself:
  the 68000s, the C128's Z80, the IIGS's shadowed RAM), `where()` (frame,
  line, cycle), `reset`, `screen`/`render_line`, `type`, and calls
  `emudbg_set_machine()` at the end of every init: a start clears the
  cores' maps and the CPUs may differ (C64 or C128, drives). The runtime
  calls `emudbg_frame_end()` after each frame, `emudbg_rearm()` after a
  reset, `emudbg_suspend()`/`emudbg_resume()` around pauses. The host
  harness ends its setup with `emudbg_host_run("<M>_DEBUG", frame, hz)`.

## The Raspberry Pi side (`../rpi5emu`)

Each esp32* emulator is getting an rpi5* sibling for the Raspberry Pi 5
(the user's plan, 2026-11-15; `../rpi5zx` first): rpi5emu is this
runtime's Linux counterpart (SDL 3, the same `emu_machine_t`), and the
rpi5* projects compile the esp32* machine cores and this repository's CPU
cores (`components/*`) with CMake. A change to a core or to a machine's
core reaches the Pi too: build the affected rpi5* project as well
(`../rpi5emu/CLAUDE.md`). rpi5emu serves this repository's
`web/index.html` with the same API; the page takes optional fields for a
host that isn't a board (`/api/info`: `host`, `storage`,
`storage_title`, `about`; `/api/status`: `board.title`, `board.rows`
instead of the board's own rows, no `bluetooth`: its card hidden). The
boards send none of them and their page reads as before.

## Lessons (from the STE, where most of this code was written)

- **On the P4, count the instructions, not the usual suspects** (2026-12-08,
  the DSP56001 for esp32sgi): its core didn't follow the levers that helped
  elsewhere: its code in internal RAM, everything inlined into one loop
  (5 times the code), a decode cache alone. The P4 retired ~0.8 instructions
  a clock in every arrangement, so only fewer instructions made it faster.
  `minstret` read around regions (`csrr`, one instruction) showed where they
  went: call chains whose callees saved a dozen registers each, a walk
  through a table in flash rodata, 64-bit shifts by a variable, the same
  arbitration done twice. esp32sgi's console `D` prints RISC-V instructions
  a DSP instruction. Measure on the board: the PC's profile pointed
  elsewhere.
- **The Tab5's ROM isn't the one ESP-IDF ships an ELF for** (2026-12-08):
  esp-rom-elfs has the P4's rev0 and rev300 images; the Tab5's v1.0 chip
  (read over its USB JTAG) matches neither, only the jump table at the
  ROM's start stays put. Named by rev0's symbols, its `ets_delay_us`
  (ESP-IDF's SD driver polling the card after a write) showed as
  `ets_ds_enable`, 3-15% of core 1, which made no sense and sent the
  search elsewhere; two of the sampled addresses fell mid-instruction in
  rev0's code. The profiler names the P4's ROM from its jump table now
  (`tools/rom_map.py`). A sample in a function that couldn't be running
  says the names are wrong, not the code. Sampling core 1's PC and return
  address through OpenOCD (halting the cores ~2,500 times in 20 s) found
  a caller the profiler can't show, but made the panel flash while it
  ran: not while the user is watching.
- **Handing work to the other core: spin before blocking** (2026-12-08,
  esp32sgi's DSP56001 on core 0 while the MIPS runs on core 1): a FreeRTOS
  task notification and the wake that follows cost ~10 us on each side,
  and at ~1,000 handovers a second (a run of the DSP each emulated
  millisecond) the two cores took turns instead of overlapping: most
  frames 12-16.7 ms. The worker now spins up to 150 us for the next post
  before it blocks, and the poster notifies only a blocked worker (a flag,
  both sides sequentially consistent): most frames under 12 ms. A worker
  that never blocks starves core 0's idle task, whose watchdog is on: it
  sleeps a tick every half second. Measure the handover itself (a timeline
  of posts, starts, ends and waits with their microseconds: 512 events
  showed it at once where sums of cycles didn't).
- **A translator's call into the interpreter needs the interpreter's view of
  the machine** (2026-12-08, the DSP56001's): blocks keep the clock in a
  register, so a word handed to the core's code inside a block saw the
  block's starting clock: an SCCR written there set the SCI timer's next
  tick 4 clocks early, and esp32sgi's machine reads the DSP's clock in its
  bus callbacks (COUNTER) too. runcheck found it once its programs wrote
  peripherals from inside blocks; the helper now sets the clock to the
  word's start. Likewise a block that left at a spinning poll put the PC
  on an address with a block entry: entered again at once, it left again,
  the clock never moved (a livelock): the spin's turns pass inside the
  block now. And the host's tests run the code with 8-byte pointers in the
  page tables the board has 4-byte ones in: the code indexes by the
  pointer's size.
- **Widening what a translator takes breaks the constants it was sure of**
  (2026-12-09, the DSP56001's, from the internal P: RAM to hdsp.lod's
  external code): P: addresses had all been below $0200, so a block's last
  address went into an `addi` immediate; at the PROM's $E033 rv.h kept its
  low 12 bits without a word, the DO loop there never ended and the stack
  overflowed (the chime silent, IRIX hung waiting). runcheck's new
  external programs lay below $0800 and passed 12,000 runs; moved to
  $0BC0, 237 of 3,000 failed. rv.h now refuses an immediate that doesn't
  fit. Test at the addresses the real code uses, and compare a real
  program's run (sgi_host's DSP state each slice, old and new) as soon as
  it runs.
- **Profile the window the symptom is in, not the whole run** (2026-12-09,
  esp32sgi's chime on the Tab5): a profile of the whole chime had core 1
  waiting on the DSP 36% of the time, so the SSI's words went inside the
  DSP core's runs and its blocks learned to chain: the chime-like bench
  61 -> 42 P4 clocks a DSP instruction, and the chime's sound gaps didn't
  move (700-770 ms). Polling the console's `i` every 0.1 s after a reset
  put every gap in the first 1.5 s, the PC on one LG1 command; profiled
  over that window alone, core 1 was 25% in LG1's fills (a span's length
  counted pixel by pixel, the pop-up planes a byte at a time) and 13% in
  the presenter's frame copies: fixed, the gaps halved (240-390 ms). A
  wait in one core's profile says the other core is busy, not with what.
- **A check of a fast path needs a reference that shares none of its code**
  (2026-12-08): runcheck compared dsp56k_run() with dsp56k_step(), and once
  the step used the decoded forms too, both sides ran the same new code and
  agreed by construction. `reference` keeps the old way for the tests'
  side; tables both sides read (the wait states) get their own check against
  tables built afresh. Plant a bug in the new path after each change and see
  the check fail.

- **`emu_set_message()` keeps 255 characters** (2026-11-17; 127 before):
  the machines' "No ROM: put it in roms/ and flash with idf.py flash, or
  copy it into the "mac/roms" folder on the SD card." texts ran to ~180,
  and the old buffer cut them off just where they said where the file goes
  (since 2026-11-18 they name roms/ and idf.py flash only).

- **Dependency solves broke on registry drift (2026-11-16)**: a project
  whose lock no longer matched `components/emu/idf_component.yml` re-solved
  and got mdns 1.15.1, which stops the MaTouch build (its console CLI is on
  by default and the console component isn't in the build): mdns is pinned
  `~1.14.0`, what the boards run. A Tab5 solve stopped at "Missing required
  kconfig option after retry" (`ESP_HOSTED_HOST_USB_*_MANIFEST`, named in
  newer esp_hosted releases' rules as `== 1`, defined nowhere): the emu
  component's Kconfig defines them as ints, 0, for the P4 (as bools the
  manager rejects `== 1`). Changing the manifest re-solves every project's
  next build, both boards.

- **Never block interrupts on core 0 for long.** The LCD has no frame memory;
  its 10-line bounce buffers are refilled by an interrupt on core 0 with well
  under 1 ms of slack. Reading the chip temperature sensor (regi2c,
  interrupts off) on core 0 caused artefacts and a shifted picture; it's
  read on core 1, on request, at most every 5 s. A flood of log output has a
  similar effect.
- **ESP-IDF's RGB driver never got back in step** (5.5.4, still in
  5.5.6; 6.1 does half of our fix; `CONFIG_LCD_RGB_RESTART_IN_VSYNC=y`): the DMA EOF count chooses the
  bounce buffer each refill goes to, and that path never reset it, so one
  lost refill interrupt (two EOFs in one ISR) left every later refill a
  buffer out of step: the picture shifted up 10 panel lines (5-7 machine
  lines) with artefacts, until a restart. Any stall over ~1 ms did it about
  half the time (a flash write holds off the non-IRAM LCD interrupts; the
  Mac's whole-picture rewrites, the ST's temperature reads). Turning the
  option off isn't enough (it misses a lost VSYNC). Fixed in
  `components/esp_lcd`: unless a frame ends in step, the next starts afresh
  (count 0, both bounce buffers refilled), logged as "LCD output was out of
  step". Test: console `x <ms>` holds off core 0's interrupts; from 2 ms on
  each stall is put right at the next VSYNC (2026-10-17).
- **Fewer framebuffer writes, fewer artefacts**: the presenter used to
  rewrite the whole 1 MB picture whenever anything changed; with a Mac
  (cursor, pointer) that was constant PSRAM traffic against the LCD's reads,
  and the panel showed artefacts and a picture shifted by ~5 lines. It now
  hashes each source line and writes only rows that changed.
- **The presenter slows the emulation by its PSRAM bytes, not its
  instructions** (Tab5, esp32mac3, 2026-11-28): line keys took its change
  detection from 14.4% to 4.0% of core 0, and the 68030 on core 1 gained
  nothing: the presenter drew 1.4-1.7 times the rows instead, each written
  into the landscape copy, read back and written again by the PPA. Strips
  from internal RAM (a quarter of the bytes a row) then drew 2.2 times the
  pictures with the 68030 7% faster than before. Count a change's PSRAM
  traffic, and measure the picture too (pictures a second, the pointer's
  delay), not only the emulation's speed.
- **A pause must wait for the presenter's round, not only for the
  emulation** (2026-12-17, esp32ami on the Tab5): `pause()` cleared
  `s_present_on` and waited for the emulation task, but a presenter
  round already under way went on. The setup screen's task (priority 6,
  core 0) preempted the presenter (5, core 0) in the middle of one, drew
  the screen, and while LVGL waited the presenter put the round's
  remaining strips on the panel: the machine's picture from that strip
  down (rows 208-688 of Workbench's window, from an 8-row strip's
  start) stayed over the setup screen until LVGL drew there again. A
  console screenshot (`s`) of the running machine, then an `R` restart
  and a corner hold 15 s later brought it on 4 times in 6; without the
  screenshot 0 in 8 (why the screenshot mattered wasn't settled: its
  `render_line()` calls ran on the console's task beside the
  presenter's). Now the presenter marks its
  rounds (`s_present_busy`, sequentially consistent with `s_present_on`
  and `s_present_held`) and `pause()` waits for the round to end
  (`present_quiet()`, half a second at most); the console's `s` holds the
  presenter off while it renders the machine's lines itself
  (`emu_present_hold()`: a `render_line()` isn't for two tasks at once,
  esp32ami's keeps the last line it drew) and the presenter draws
  everything again afterwards. After it: 0 in 8 with the screenshot, 0 in
  2 without, a reset and corner hold clean, the A1200 at 100% (core 1
  21%). `tools/test_presenter_snapshots.py` had stopped compiling at
  f573743 (`s_strip0`, `ESP_LOGW` undeclared in its stubs): it builds and
  passes again (648 + 216 cases).
- **No `esp_partition_read()` of big blocks while the LCD runs**: it turns
  the caches off for the whole read. Memory-map partitions instead.
- **LVGL is pinned to 9.4** (`idf_component.yml`): the version both boards
  were tested with. A project that resolved 9.6 needed its `sdkconfig`
  regenerated after going back (9.6 left an empty include setting).
- **Big emulated RAM must be allocated first** at power-on; later PSRAM is
  too fragmented for 4 MB in one block.
- **Internal RAM is tight** (the ST runs with 67-100 KB free): WiFi before
  BLE, WiFi IRAM options off, few static RX buffers,
  `SPIRAM_TRY_ALLOCATE_WIFI_LWIP`, 80 KB reserved for DMA/internal, LVGL's
  heap in PSRAM (`lv_mem_psram.c`). Keep big buffers of machines in PSRAM.
- **The HTTP server handles one request at a time**: uploads and downloads
  run in tasks of their own (`httpd_req_async_handler_begin`), or a large
  disk image blocks the page and the API for minutes. Two at a time: each
  upload has its own temporary file (`<name>.tmp`; a shared `upload.tmp`
  failed the second).
- **macOS waits 5 s for an IPv6 answer** for `.local` names: the board makes
  an IPv6 link-local address so mDNS answers it.
- **SD writes from a PSRAM buffer go sector by sector** on the S3: use
  DMA-capable internal buffers for big writes (web uploads). The P4's SDMMC
  takes PSRAM buffers directly when they're aligned to the cache line.
- **The LCD screen dump streams 12 rows at a time**: a whole frame plus
  base64 (2.8 MB) doesn't fit next to a 4 MB machine.
- **Opening the serial port** with RTS=1 and DTR=0 resets the chip;
  `emu_console.py` keeps DTR high. Writes use 1 KB chunks with a timeout (a
  `portMAX_DELAY` write once hung the board).
- **The first console command after a reset was lost** (Tab5, Linux,
  2026-11-24): a Start tap (`t x y`) sent after esptool's
  `--after watchdog_reset` never arrived, every time, while a second one
  did. The chip's USB port comes back as a new tty with echo on, and what
  the chip had queued (the ROM's "ESP-ROM:esp32p4-...") is echoed into its
  input in the moment before pyserial sets it raw, with no newline: the
  console got "ESP-ROM:esp32p4-i" (logged in hex to find it). The ROM's
  next line, "rst:0x17 ...", would have read as `r`, a reset.
  `emu_console.py`'s `open_port()` now sends a newline first, and the
  console drops lines that can't be commands (a letter, then a space or
  nothing; not a log line like "W (1234) ..."; `command_line()`): the
  first tap after three esptool resets started the machine each time, at
  12 s. Scripts that open the port themselves should send a newline first
  too.
- **Simulated touches** (`t x y`) last 150 ms: send taps in separate
  `emu_console.py send` calls, or LVGL sees one press sliding between them.
  `t x y ms x2 y2` drags (moving for 3/4 of the time, then still: no
  fling): `t 425 440 800 425 240` scrolls the Tab5's choice rows to the
  end.
- Flash writes (NVS) briefly stall both cores: write from core 0 tasks, not
  from the emulation.
- **Profile before optimising**: `emu_console.py PORT profile build/X.elf`.
  On the Commodore, two good guesses (the CPU core in IRAM, more inlining)
  gained nothing; the profile showed the real costs below.
- **Read-only data in flash is slow for hot code**: it is read through a
  data cache that the LCD's PSRAM traffic keeps flushing. A CPU core's
  opcode jump table there cost a tenth of the emulation's time (the 6502's
  `linker.lf`: `noflash_data`; the ST copies Musashi's tables to PSRAM).
- **A 32 KB instruction cache** (`CONFIG_ESP32S3_INSTRUCTION_CACHE_32KB`)
  made the Commodore's busy disk drive 25% faster, for 16 KB of internal RAM.
- **No 64-bit division in hot paths**: it is a libgcc call (the
  Commodore's drive clock conversion did one per drive instruction).
- **Tab5: esp_hosted pads every SDIO transfer to whole 512-byte blocks**, and
  ESP-IDF's SDIO block write returns `ESP_ERR_INVALID_ARG` without a word
  when the buffer isn't aligned to the cache line. Its pool is in PSRAM
  (`ESP_HOSTED_MEMPOOL_PREFER_SPIRAM`: internal RAM is too small, it asserts
  in `sdio_mempool_create` before `app_main`) aligned to 64 bytes, so the L2
  cache line must be 64 bytes (`CACHE_L2_CACHE_LINE_64B`): with 128 every
  other packet failed ("Failed to send data: 258", "Unrecoverable host sdio
  state", a restart every ~8 s). esp32_basic runs with 128.
- **Tab5: the SD card and the C6 share the SDMMC host.** A failed mount
  deinitialises its slot, and the host with the last slot: esp_hosted has
  started the host by then but not its slot. `sdcard.c` gives the mount a
  `deinit_p` that does nothing.
- **Tab5: web transfers don't alternate between the SD card and WiFi**
  (same host: while the card writes, the C6 can't pass packets on and drops
  them). A file is received whole into PSRAM, then written (`write()` past
  stdio, a 128-byte aligned buffer: FATFS writes cluster runs from it); a
  download is read whole, then sent with a Content-Length (`WHOLE_FILES` in
  `web.c`, when it fits with 4 MB to spare; else pieces: 8 KB up, 64 KB
  down). With the
  Tab5's TCP windows at 64 KB (board `sdkconfig.defaults`; the S3's 16 KB /
  5.7 KB stay): 4 MB up 0.28 → 1.3-1.6 MB/s, 16 MB 2 MB/s; down 0.6 →
  0.75-1.6 MB/s (the C6 sends; it reads 4 MB from the card in 0.26 s).
  32 KB pieces in between were worse (0.33 MB/s up). The MaTouch: 0.55 up,
  0.31 down, as before. The C6's own transmit settings (BA window) are in
  its firmware: esp_hosted passes only buffer counts and the receive window.
- **Tab5: the SD driver's bounce buffer is reserved in PSRAM** (`sdcard.c`,
  2026-11-24). FATFS's sector windows and file caches aren't aligned to
  the cache line, so most transfers go through a bounce buffer. Without a
  reserved one, the driver allocates internal DMA memory for each transfer
  (8 KB, halved down to a sector) and fails when none is left. esp32ami's
  A1200 leaves ~3.4 MB of PSRAM, under `WHOLE_FILES`' 4 MB reserve, so
  every transfer went in pieces, which were internal DMA memory too: every
  upload failed (internal RAM's low point 29 KB). The pieces are now in
  PSRAM, aligned like a whole file's, through `read()`/`write()` past
  stdio, and uploads fill each to 8 KB before writing. With the A1200
  running, 50 MB went up in 40 s and down in 143 s, the sends the limit
  (the next lesson). The driver takes the buffer's length from `heap_caps_get_allocated_size()`,
  so `sdcard.c` checks that it's a multiple of the alignment. The MaTouch
  gave the same times with the old and the new `web.c` (esp32coco, 8 MB up
  in 37 s, down in 16–18 s).
- **Tab5: the C6 dropped packets it had no transmit buffer for** (2026-11-24).
  Downloads ran at 0.4 MB/s even from memory, with no card reads and the
  cores idle: the PC queued ~1 segment in 10 out of order, and esp_hosted's
  own counters (`CONFIG_ESP_HOSTED_PKT_STATS`) showed the host handing the
  C6 every packet (no throttle drops, ~2.5% resent). The C6 had 16 static
  WiFi transmit buffers (`CONFIG_WIFI_RMT_STATIC_TX_BUFFER_NUM`, which
  esp_hosted passes at `esp_wifi_init`) against TCP's 64 KB send window,
  ~45 segments in flight. 32 gave 0.73 MB/s; 64 (the most, ~100 KB of the
  C6's RAM; BLE still starts) 2.3 MB/s from memory, nothing out of order.
  Not the causes, tried first: modem sleep (`WIFI_PS_NONE`), esp_hosted's
  throttle (threshold 0), the transfer task's priority, chunked against a
  raw stream. Dynamic transmit buffers aren't selectable while
  `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` is set. Board `sdkconfig.defaults` has
  64; existing `build-tab5/sdkconfig`s needed the line changed (defaults
  don't override a value already there). esp32ami, the A1200 running:
  50 MB down 143 s → 27.5 s (1.9 MB/s; from the card in 64 KB pieces,
  8 KB ones 1.75), byte for byte; uploads unchanged (~1.2 MB/s, no resends).
- **Tab5: power the C6 before esp_hosted connects** (BSP WiFi feature and
  PI4IOE5V6408 0x44 pin 0, ~2 s to boot); esp_hosted's constructor tries at
  boot, `esp_hosted_init()` connects later. Its Bluetooth controller is off
  until `esp_hosted_bt_controller_init/enable` (esp32_basic, radio_c6.c).
- **Tab5: WiFi credentials live on the C6** (esp_wifi_remote: the C6's NVS),
  so a network another firmware joined is joined again.
- **Tab5: the battery charges only with CHG_EN** (IO expander 0x44 pin 7)
  high, which nothing else sets (esp32_basic).
- **Tab5: the battery's state from the INA226** (0x41, M5Unified's way):
  the pack's voltage, its current through a 5 mOhm shunt that reads
  charging as negative; charging, discharging or idle by that current
  (10 mA), the level from the voltage (2S: 3.3-4.15 V a cell, high while
  charging). The IP2326's status line (0x44 pin 6) reads high whether it
  charges or not: not used. Shown at the right of the setup screen's
  WiFi and time lines (an icon filled to the level, as wmbus_beacon's
  T-Deck draws it, and charging or not) and in the web page's Board card
  (`board.battery` in the status, with the charger's lines read back from
  the expander's registers); `BOARD_HAS_BATTERY` 0 on the MaTouch.
- **Tab5: CHG_EN high wasn't enough: set the charger's other lines as
  M5Unified does.** The expander driver's reset leaves every pin a
  floating output with a pull-down; with only CHG_EN driven, the user's
  flat pack (5.45 V, 2.7 V a cell, too flat to start the board) took 3 mA:
  not charging. Driving the QC line (pin 5) low and making the status line
  (pin 6) an input without the pull-down: 50 mA at once (the trickle
  below 6 V that M5Stack's docs describe), the voltage rising ~2 mV a
  second (2026-11-15). Which of the two did it wasn't separated. The
  expander's input register reads 0 for a pin set as an output, driven or
  not: an output's state is its direction, high-Z and output bits.
- **Tab5: the RX8130CE RTC (0x32) holds UTC**, like esp32_basic (wmbus_hub
  writes local time: after it the hour is off until the internet time).
  At boot it sets the system clock (`net_time_source()` says `BOARD`, the
  setup screen shows the time before WiFi is up, ~20 s before the internet
  time comes); each internet time is written back. An unset chip reads as
  plausible garbage (`a1 00 00 11 37 37`, year 2101, VLF set): VLF and the
  date are checked; writing clears VLF.
- **Tab5: pinned versions** (`idf_component.yml`): BSP 1.3.0, esp_hosted
  2.12.9 (3.x changed its API), esp_wifi_remote ~1.6.4, esp_lvgl_port < 2.9
  (2.9 needs a newer ESP-IDF), the set esp32_basic runs.
- **Tab5: opening the port right after a flash or reset** can fail ("Device
  not configured") while it re-enumerates, and the first seconds of the boot
  log are lost: read the log again a moment later.
- **A setup screen label above fixed-position widgets must stay one line**:
  the Disks page placed the drive cards for a one-line description, the
  Mac's longer one wrapped and its second line hid under the first card.
  The label has a one-line height now (`LV_LABEL_LONG_DOT` truncates).
- **The debugger costs a pointer test per instruction** (`dbg_map`, NULL
  without a client; the 65C816's in its outer loop only, one instruction a
  turn while it has a map). On the computer the cores ran as fast with it
  as without. On the boards (2026-10-18, `CONFIG_EMUDBG` on against off,
  the same work): the C128 booting CP/M from a busy 1571 on the MaTouch
  74.6% against 74.9% of real time (within the runs' spread), the XL at
  DOS core 1 63.0% against 61.5%, the IIGS at the Finder 79.2% against
  79.1%, the ST on the Tab5 at 8 and 16 MHz and Fastest the same.
- **The setup screen runs on the main task, also while the machine runs**
  (2026-11-19): since 2026-10-27 the supervisor, its stack in PSRAM, had
  shown it itself, and anything there that turns the caches off asserts
  (`spi_flash_disable_interrupts_caches_and_other_cpu`:
  `esp_task_stack_is_sane_cache_disabled()`) and reboots the board: a
  choice's `set()` writing NVS (every machine's `settings_save()`), the
  volume saved as the screen closes, `start()` on a Restart mapping a ROM
  slot for the first time (`esp_partition_mmap()`, the ROM stores). Found
  with esp32oric's Model row on the Tab5 (two reboots). Now the main task,
  which shows it at boot (16 KB, internal RAM), stays (`emu_run()` doesn't
  return) and shows it when the supervisor asks; the supervisor only polls
  the touch. Its stack's high-water mark is logged as the screen closes
  ("setup screen closed: N bytes ... never used": 10844 of 16384 with the
  Oric's). The cost: those 16 KB of internal RAM stay taken after boot
  (before, `app_main`'s return freed them); not yet seen on the MaTouch.
  Checked on the Tab5 with esp32oric: Model changes with Restart, the
  volume changed while running; all the projects built.
- **The debugger's server task has its stack in PSRAM** (12 KB): with 4 KB
  of internal RAM the S3 had no 16 KB block left for the supervisor in the
  Commodore's build: its creation failed without a word, and the setup
  corner and touches were dead (now logged as an error). And the first
  68000 `disasm` overflowed 4 KB (Musashi builds its table with a copy of
  its opcode list on the stack): the board rebooted. The task never
  touches the flash, which a PSRAM stack wouldn't allow.
- **The supervisor is made before the machine starts** (2026-12-01): made
  after `start()`, its 16 KB PSRAM stack came from what the machine left.
  The MaTouch's ST (4 MB) started with a Pasti disk in B: (~27 KB of
  buffers then) had no 16 KB block left: no supervisor, so no touchpad and
  no setup corner until the board restarted (the machine's resets don't
  make it again). Now it's made before the setup screen and waits for
  `s_supervising`, set where it used to be made (the setup screen reads
  the touch meanwhile). Checked on the MaTouch: the ST started with the
  Pasti disk in B:, the finger moves the pointer, 198 KB of PSRAM free
  after Start; all the projects built.
- **WiFi modem sleep adds ~100 ms to every request** that comes after a
  pause (the radio wakes at the access point's beacons; the Tab5's C6 up
  to 650 ms): a debugger's steps felt it. While a client is connected the
  stats task turns it off (`net_low_latency()`); pings 2-3 ms instead of
  ~50-230 ms.
- **A debugger stop blocks the emulation task inside the CPU core**, between
  two instructions, so no machine's `run_frame()` had to learn to stop
  halfway. Everything that pauses the emulation (`emu_paused()`: the setup
  screen, disk changes from the web page) first lets a stopped machine go
  on to the end of its frame (`emudbg_suspend()`), or it would wait forever.
- **Steps run through interrupts and count returns by the stack**, not by
  the address after the call: calls with inline parameters (ProDOS MLI,
  the C128's PRIMM, GS/OS, the Mac's A-traps) return further on. An
  interrupt handler's start is taken from the vectors when the step
  begins (the Z80's RST $38 is also IM 1's entry: told apart by where it
  returns).
- **Musashi's disassembler has a 256 KB table**: static, it overflowed
  the S3's DRAM by 74 KB once the debugger used the disassembler (before,
  `--gc-sections` dropped it). It is allocated on first use now (PSRAM).
- **The Commodores type as a PC keyboard**: lowercase letters are the
  C64's capitals; "RUN" typed as capitals comes out shifted (graphics).
- **An empty list's summary was the "redraw" mark** (2026-11-18): the
  Bluetooth page redraws its list when a text summary of its rows
  changes, and Forget emptied the stored summary to force that; with the
  last device forgotten the new summary was empty as well, so the row
  stayed until a restart (the pairing page the same with no candidates).
  Forget had worked (the log: off the list, saved, bond deleted). A mark
  no list makes now (`REDRAW`).
- **Directed advertising was taken from any device** (2026-11-18): a
  forgotten keyboard still holds its bond with us, asks to reconnect, and
  re-paired in the background, running unlisted ("HID device"); forgetting
  a connected keyboard once restarted the MaTouch (not caught in a log:
  likely that reconnect racing Forget's bond deletion). Now a directed
  advert from an address not on the list counts only if it is a private
  (resolvable) one, a reconnected device whose identity isn't on the list
  is dropped once encrypted (with any bond it just made) and its address
  ignored until pairing starts. Four forgets of a connected keyboard and
  mouse on the MaTouch after it: rows gone, no restart; the dropping
  itself not seen yet (the devices didn't come back).
- **A keyboard hung up 30 s after every connect** (2026-11-18): the MX Keys
  S asks for the host's services 0.35 s after connecting (ATT Read By
  Group Type); NimBLE built as a central only has no GATT server and drops
  the request unanswered ("ATT handler not found; op=0x10 ... packet
  dropped" in the log), and 30.0 s later (ATT's transaction timeout) the
  keyboard ended the link (reason 531, remote user terminated). It came
  back at the next key press, which was lost: on the boards it looked
  like a key that sometimes didn't register. `EMU_BLE_HID` selects the
  peripheral role and the GATT server now (Kconfig: a build needs
  `idf.py reconfigure` to see that, a Kconfig change alone doesn't
  rerun it), and `ble_hid_start()` registers the GAP and GATT services
  (the device name: the hostname); +24 KB of code. On the Tab5 the
  request is answered and the link stays (70 s and more, until the
  keyboard was switched away).
- **The web page showed only its title for a machine without drives**
  (2026-11-18, the Electron, which had no `disks` yet): `/api/info`'s
  `disks` are then nulls and empty lists, as on any board without an SD
  card (`disks_init()` doesn't run), and `accepted()` in index.html called
  `description.charAt()`: the TypeError ended `start()` before `refresh()`,
  `status()` and their timers, so the machine, drives and board cards
  stayed empty and the list said "Loading…". It falls back to "Disk
  images" now. Found and checked by running the page's script under node
  with a stub DOM and fetch against the board's JSON (the old page threw
  there, the new one fills every card).
- **Oric web status before Start** (fixed 2026-11-22 in esp32oric).
  The drives section calls into the machine even on the setup screen.
  Oric status now checks for attached RAM before reading its CAPS byte.
  `/api/status` answered during setup, emulation and pause on both boards.
- **A file over 2 GB on an exFAT card could fill the card** (2026-11-29,
  esp32ste's ACSI limit): `off_t` is 32 bits here (`long`), exFAT's files
  aren't. ESP-IDF's `vfs_fat_lseek()` put `f_size()` into an `off_t`: for
  a 2-4 GB file negative, and `f_lseek()` took that as a position near
  2^64; in a file open for writing it stretches the file toward it
  ("Follow chain with forced stretch") until the card is full. Opening a
  disk image "r+b" and seeking to its end to size it (esp32ste's
  `acsi.c`, `floppy.c`) would have done that (read in `ff.c`, not tried);
  past 4 GB the size wrapped round to a small one and the image was taken
  for that. Our copy now refuses a position `off_t` can't hold
  (EOVERFLOW) or a negative one (EINVAL), and `stat()`/`fstat()` fail with
  EOVERFLOW for such a file (POSIX's way) with its size in `st_blocks`
  (512-byte units), which the web page's disk list shows. On the Tab5:
  2 GB - 512 bytes used to its last sector, 2 GB, 3 GB and 4 GB + 1 MB
  refused with their sizes unchanged (esp32ste's CLAUDE.md, "ACSI's 2
  GB"). A project's image code past 2 GB gets -1 from its seek now, not a
  wrong size: refuse with a message that says why.
- **Internal RAM that runs out lands in the P4's low-power SRAM, many
  times slower** (2026-11-29): the heap has LP SRAM (0x50108000, 32 KB)
  as internal memory at the lowest priority (not DMA-capable), so a task
  stack or a small `malloc` goes there once the main SRAM is short, with
  no error. The presenter's second strip (20 KB) taken at its start left
  esp32ami's 8 KB emulation stack none: the A1200 ran at 0-20%, core 1
  100%, a cold boot stuck at frame 106. Found by profiling core 1 (98.9%
  in Musashi's disassembler table build, `mem_poll_loop()`'s first call:
  its 4.9 KB copy on the stack took 27 s instead of well under one) and
  logging the stack's address (`pxTaskGetStackStart()`: 0x5010938c).
  The status's `internal_free` counts the LP SRAM too: esp32ami's ~44 KB
  are ~9 KB of main SRAM (the presenter's "internal DMA RAM free" line at
  start) and the rest LP SRAM. After a change that takes internal RAM,
  look at esp32ami's speed on the board; a task stack's address says
  where it went. (A transfer task's stack there cut the Tab5's uploads
  from 0.74 to 0.45 MB/s, 2026-12-04.) It happened again (2026-12-05 to
  12-17): the web server's two transfer stacks (4 KB each, main SRAM since
  2026-12-04) left the emulation stack too little from 640cbc9 on, and
  esp32ami ran its Workbench at 40% (core 1 100%, the samples on the ROM
  setjmp's first FPU store: Musashi's one setjmp a slice), and esp32sun's
  PROM took ~305 s to its banner instead of ~22 s; found on the
  board by bisecting (esp32ami 121906c with esp32emu's commits since
  2026-11-28) and reading core 1's stack pointer through OpenOCD. Since
  then `make_task()` (`emu.c`) asks for DMA-capable internal RAM on the
  P4, the main SRAM alone, else PSRAM (with a warning), and the transfer
  stacks are in PSRAM (as fast for transfers: the table in "SD under
  memory pressure").
- **Plain `malloc()` under 16 KB drains internal RAM before PSRAM**
  (2026-12-04, TODO 1): `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` (16384)
  sends it to internal RAM while any is left, and only then to PSRAM, with
  no error. esp_hosted's copy of every received WiFi packet (1494 bytes)
  took the Tab5's DMA-capable RAM from ~45 KB to 80 bytes during uploads
  (28 packets waiting for lwIP). Anything allocated per packet or per
  transfer wants PSRAM first by its caps (`heap_caps_malloc_prefer()`);
  found with the console's `h` (heap tracing, "DMA RAM during web
  transfers").
- **A heap's "minimum since boot" adds up each region's own lows**:
  `heap_caps_get_minimum_free_size()` sums every region's lowest, which
  may have come at different times. The Tab5's internal DMA-capable RAM
  read 300 bytes "lowest" while a task looking every tick never saw it
  under 41 KB. The free size polled is a real moment; the minimum only a
  bound (`dma_min` on the web page).
- **Where a task's stack lands depends on what is free just then**: the
  S3's `xTaskCreate` takes internal RAM, the DMA-capable DRAM if a block
  fits, else the 8 KB of RTC RAM. A measurement build with less DRAM put
  the transfer task's 6 KB stack in RTC RAM and hid the drain it was meant
  to find (DMA RAM 3 KB instead of 12 bytes); the RTC RAM's free space
  (`internal_free` less `dma_free`) had fallen by 6 KB instead. Compare
  both lows, and give stacks a home by their caps.

## Repositories

Public GitHub repositories, cloned side by side:
`github.com/rlucencic/esp32emu`, `esp32ste`, `esp32mac`, `esp32cpc`, `esp32zx`,
`esp32cbm`, `esp32xl`, `esp32msx`, `esp32gs`, `esp32mac2`, `esp32mac3`, `esp32coco`, `esp32arc`, `esp32pc`, `esp32ami` (public since 2026-10-21), `esp32ql` (public since 2026-11-18, in development), `esp32electron` (public since 2026-11-18, in development), `esp32pcw` (public since 2026-12-02, in development), `esp32sun` and `esp32sgi` (public since 2026-12-05, in development; the user's order: the SPARC and MIPS emulators on the Tab5 first, then SDL), and `esp32emu-vscode` (the debugger's VS Code
extension, TypeScript: `npm test`, `npm run test:host` against the demo
machine, `npm run test:vscode` inside VS Code). The user pushes straight to `main`; commit messages end with the
`Co-Authored-By` line the session gives. When the user says "commit and
push all", that's all of them (esp32emu first: the others build against
it). Topics on GitHub: emulator, esp-idf, esp32-s3, lvgl, m68k (z80 for the
CPC and the Spectrum, 6502 for the Commodore and the Atari XL),
retrocomputing, makerfabs, matouch, esp32-p4, m5stack, m5stack-tab5,
risc-v, plus the machine's own (atari-st, macintosh, amstrad-cpc,
zx-spectrum, atari-8bit, ...); each README has badges and screenshots, the
About text lists the main features. esp32emu's own: the CPUs (m68k, z80,
6502), upd765, both boards' and one per machine (atari-st, macintosh,
amstrad-cpc, zx-spectrum, commodore-64, atari-8bit). esp32emu, esp32mac,
esp32cpc, esp32zx, esp32cbm and esp32pc (its topics added 2026-10-21: the boards' eleven
plus ibm-pc, x86, 8088, 80286, ms-dos, dos, vga, adlib, sound-blaster) are at GitHub's limit of 20: a new topic
replaces one (for the Tab5: embedded, floppy-controller, musashi, ble-hid,
floppy-disk, tape-emulation, cp-m, vic-ii and 1571 went; esp32emu's risc-v
for atari-8bit, esp32-p4 says it; its color-computer for amstrad-pcw,
2026-12-02, the user's choice). Its About text names the runtime's parts
and the cores.

## README screenshots

- The machine's screen: `emu_console.py PORT screenshot F.png` (its own
  resolution); the whole picture: `lcd F.png` (1024x600, the Tab5 1280x720:
  the landscape picture, not the panel's own framebuffer).
- The setup screen: hold the corner with `send "t 1010 12 2600"` (Tab5:
  `t 1265 15 2600`; pauses the machine), tap buttons with `t x y`, capture
  with `lcd`. Its status lines show the WiFi name, IP and time: cut them out
  (PIL in a scratch venv, or ImageMagick: `magick in.png \( -clone 0 -crop
  1280x124+0+0 \) \( -clone 0 -crop 1280x506+0+214 \) -delete 0 -append
  +repage out.png`). MaTouch, up to two choice rows: rows 104-190
  (1024x514, the first buttons at y=112); three rows (closer): 104-180
  (1024x524); four rows (the old squeezed layout): 104-170 (1024x534);
  more rows now scroll (not measured on the MaTouch yet). Tab5, three
  rows: 124-214 (1280x630). Taken before the
  machine starts, it says "Start" (while it's paused "Back").
- This repo's own: `docs/images/matouch-setup-xl.png` (1024x524) and
  `tab5-setup-xl.png` (1280x630), the Atari XL's setup screen on each board
  with the new button labels (shown 49% / 50.9%: the same height). The
  ST's older ones (`matouch-setup-st.png`, `tab5-setup.png`, "Start
  Atari") are no longer shown.
- The other projects' setup screenshots (esp32ste, esp32mac, esp32cpc,
  esp32zx, esp32cbm) still show "Start Atari", "Start Mac", ...: retake
  them (new files) when that machine is on the board again.
- The web page: never the live board's page (WiFi name, IP, SD card).
  Serve the real `web/index.html` (and the machine's `/machine.js`) from a
  small local node server that answers `/api/info` (copied from the
  board), `/api/status` and `/api/disks` with example data (HomeNetwork,
  192.168.1.42, Keyboard/Mouse, made-up disk names) and saves `PUT
  /disks/...`; open it in Chrome (devtools: dark scheme, 1185 px wide),
  drop a file to show the log, full-page screenshot. Chrome's file upload
  only takes files inside the project folders (stage them in `build/`).
- Never overwrite an existing screenshot: a new file name each time (the
  user asks for "another screenshot" to add one, not to replace one).

## To do

- **IN PROGRESS — Sinclair QL (1984) emulator (`esp32ql`)** (started
  2026-11-18: both boards, the user's call; its TODO.md has the steps)

  Develop for ESP32-S3 alongside `rpi5ql` (Raspberry Pi 5). Use the existing
  `emu_machine_t` interface for LCD display, embedded audio, and keyboard
  input. Keep the QL machine core portable so both projects can share it
  and its compatibility tests.

  - Motorola 68008 at 7.5 MHz, with the shared Musashi core as the starting
    point for the instruction set and QL-specific timing for the 8-bit bus.
  - 128 KB RAM, 48 KB ROM, and ZX8301 video and memory control. Support
    512×256 four-colour and 256×256 eight-colour display modes.
  - ZX8302 peripheral control, Intel 8049 keyboard and sound behaviour,
    and both built-in Microdrives with cartridge image support.
  - Boot QDOS into SuperBASIC and test original software, including loading
    and saving a document in Psion Quill.
  - Floppy disks (the user, 2026-11-18): done through a Miracle Trump Card
    (its ROM's FLP_ driver and Toolkit 2, a WD1772), 720 KB `.img` images
    in FLP1_ and FLP2_ on both boards.
  - Serial ports: done (2026-11-18), SER1 and SER2 as TCP ports 2301 and
    2302 on both boards; the QL network later, if wanted.

- **DONE — Acorn Electron (1983) emulator (`esp32electron`)** (2026-11-22
  on the MaTouch and Tab5. The Electron repository's CLAUDE.md records
  the original software test pass and the per-board checks.)

  The ESP32 project uses the shared `m6502` core and the `emu_machine_t`
  interface for display, audio and input. The portable machine core and
  host tests can be shared with the planned SDL port, `sdlelectron`.

  - 6502A with ULA-controlled timing, including 2 MHz ROM accesses, 1 MHz
    RAM accesses, and video contention in modes 0–3.
  - 32 KB RAM, 32 KB ROM, Acorn MOS, and BBC BASIC.
  - Screen modes 0–6, single-channel sound, and keyboard emulation.
  - UEF cassette playback and recording. Plus 1 ROM cartridges, including
    split two-bank dumps, load in SK1 or SK2.
  - Acorn Plus 3 ADFS and ACP 1770 DFS. Both boards loaded and saved files
    and verified persistence after remounting. The original software
    tests covered tapes, disks and cartridges.

- **IN PROGRESS — Oric Atmos (1984) emulator (`esp32oric`)** (started
  2026-11-19: both boards, as the Electron; its TODO.md has the steps; BASIC
  1.1 and 1.0, the ULA's picture, the AY's sound, the VIA, the keyboard,
  TAP tapes (trapped and real time) and the Microdisc (its EPROM, a WD1793
  in real time, MFM_DISK images: Sedoric and Oric DOS), the web page's
  card and the original software's run (`~/Development/oric-dl/
  FINDINGS.md`: 349 tapes, 29 disks, no emulator faults) done, on the
  host, the Tab5 and the MaTouch. Oric-1 tapes and CAPS were verified on
  both boards on 2026-11-21. The Oric TODO tracks the MaTouch reset loop.)

  Develop alongside the SDL desktop port, `sdloric`, using the existing ESP-IDF
  sibling-project layout. Use the shared `m6502` core and integrate with
  `esp32emu` through `emu_machine_t`. Optimize for ESP32-S3 with PSRAM-aware
  memory management and use the board runtime for LCD display, embedded
  audio, and keyboard input.
  Share emulator design concepts, compatibility tests, and technical
  documentation with `sdloric` where practical.

  - MOS 6502A CPU at 1 MHz, 48 KB RAM, 16 KB ROM, and memory banking.
  - Oric ULA with accurate video attributes, 40×28 text, and 240×200
    high-resolution graphics.
  - AY-3-8912 three-channel sound and MOS 6522 VIA with timers and interrupts.
  - Oric keyboard emulation and cassette support for TAP files.
  - Required floppy support through the external Oric Microdisc expansion.
    Emulate the controller, boot ROM, and 3-inch drive, with disk image
    mounting and read/write support. Test booting DOS from a system disk
    image and loading and saving files, including persistence after
    remounting the image. [Oric Microdisc manual](https://www.museo8bits.com/biblioteca/oric/The%20Oric%20Microdisc%20Manual.pdf)
  - Compatibility with Oric Atmos BASIC 1.1 and testing with original Oric
    software.

- **README screenshots, from time to time** (the user, 2026-10-21): for
  every emulator, replace them with more spectacular ones as we find them
  (games, demos, desktops at their best), following "README screenshots"
  above (new file names, no private data). Known stale: the siblings'
  `web.png` shows the page before the free RAM and disk space bars
  (esp32ami's is current).
- **Assembler for time-critical code on both boards** (the user,
  2026-10-21): RISC-V on the ESP32-P4 (an open ISA) and Xtensa LX7 on the
  ESP32-S3 (the user checked: it may be programmed in assembler; ESP-IDF
  and esp-dsp contain Xtensa assembler themselves). Wherever C code can be
  made faster with assembler, do it. The P4 build compiles with
  `-march=rv32imafc_zicsr_zifencei_xesppie`, so `.S` files can also use
  Espressif's PIE (128-bit SIMD on 8/16/32-bit lanes, `esp.*` mnemonics,
  documented in the P4's Technical Reference Manual; esp-dsp is written
  that way); the S3 has its own PIE (`ee.*`, 128-bit, in the S3's TRM).
  The MaTouch gains most: it is the board short of time (the ST ~78% of
  real time on average, no 16 MHz). Each `.S` per CPU, with the C kept
  for the host builds. Profile first
  (`emu_console.py PORT profile ELF`; it samples core 1 only, the
  presenter is on core 0), then memory placement (TCM, internal RAM) and
  the P4's own hardware (the PPA could scale as well as rotate, 2D-DMA)
  before assembler. Candidates: planar-to-chunky drawing (the Amiga's
  Denise, the ST's bitplanes), line conversion and scaling, big blits,
  the CPU cores' dispatch and memory fast paths.
- **The Tab5 Keyboard's two LEDs as drive lights** (the user,
  2026-10-21): it has two programmable RGB LEDs; light one for floppy and
  one for hard disk activity (the drives' `light` the web page shows), in
  every emulator. No power LED: on the board that no longer means
  anything. `tab5_keyboard.c` doesn't touch them yet; esp32_basic's
  `main/tab5_keyboard.c` does (an SD activity light): REG_MODE_RGB $11 = 1
  (custom), RGB1 at $60-$62 and RGB2 at $64-$66 (B, G, R), brightness $03
  (0-100); the I2C bus is shared with the key polling, so write only on a
  change, from the keyboard's own task.
- **The machines' serial ports over USB** (the user, 2026-10-21): a
  machine's serial port (the ST's MFP RS-232, the PC's COM ports, the
  Amiga's Paula, ... wherever there is one) as a USB serial port for the
  computer at the other end of the cable. The Tab5 has one USB-C port: it
  powers the board and would carry the serial port too. The MaTouch has a
  second USB port: "the first one must be for powering the device, and
  the second one will be used to emulate the serial port". To settle: which
  of the MaTouch's ports is which (the console is on the S3's own USB
  today, `/dev/cu.usbmodem1101`), and where the console goes when a port
  is the machine's (on the Tab5 it is the only one).
- **Clock and time zone** (an audit of every machine's clock, 2026-10-21):
  the clock chips (ST IKBD, Mac RTC/Egret, IIGS, Archimedes PCF8583, Amiga
  MSM6242, PC MC146818, MSX RP5C01, CPC Symbiface II) all read `time()` +
  `localtime_r()` on each access: the Tab5's RTC chip sets the system time
  at boot (before the machine starts), NTP on both boards (written back to
  the Tab5's RTC), so a later sync shows at once. The time zone: set at
  `emu_run()`'s start since 2026-11-30 (it was `net_init()`'s, so with the
  Tab5's C6 not starting the clock chip's UTC showed as local: a test
  build without the network showed 21:12 at 22:12 CET before, local time
  after; `EMU_TIMEZONE` no longer depends on `EMU_WIFI`). To fix here: no
  shared "not set yet" (the MaTouch before NTP is at 1970; a manual Start there
  starts the machine then, autostart waits): the Archimedes and the PC's
  BIOS take years before 2024 as unset, the MSX shows garbage, the PC's
  CMOS 1970 with a good battery; perhaps one `emu_time_set()` for all.
  Guests that read the clock at boot and then count ticks (GEMDOS, DOS,
  the Mac) fall behind below real time. Each machine's own findings are
  in its CLAUDE.md's open items.

## Working with the user

- Expects changes built (all projects), flashed and checked on the board,
  then a short report of what was verified and what wasn't. Flashing ends
  the session on the board: say so first.
- Keep their private data (WiFi name, IP, SD card contents) out of anything
  meant for publishing.

## Display regression checks (2026-11-08)

`docs/display-reliability-2026-11-08.md` records a JTAG-confirmed Tab5 PPA
completion stall and an independently reproduced presenter snapshot/hash
race. Flushes now expand to eight-row boundaries (strips are whole eight
rows and 32 columns, 2026-11-28); hashes describe the source snapshot
actually scaled. Run `python3 tools/test_tab5_flush.py` and `python3
tools/test_presenter_snapshots.py` for ASan/UBSan checks of the actual
functions. All 24 project/board builds pass. Fresh MSX sprite
baseline/candidate measurements use both fixes; old timings across the
runtime change are not directly comparable. S3 runtime remains untested.

## Disk API checks (2026-12-03, TODO 1)

`tools/disk_api_check.py <board> [--state ...] [--new] [--unavailable
BYTES ...] [--upload-mb N]` on both boards, every reply parsed:

- The PC (Tab5): running with a 32 MB upload under polling (117 replies,
  median 0.11 s, slowest 0.8 s), paused (the setup screen over the running
  machine: drive changes 409, all nine blank sizes up to 128 MB made,
  listed and deleted); the MaTouch before Start and running in OS/2 (a
  4 MB upload at 0.16 MB/s, polls 0.10 s, slowest 1.3 s). An empty drive's
  eject 200, a name not on the card 422.
- The STE (Tab5): with the `ahdi` partition all four sizes (720 KB, 32,
  128, 256 MB ACSI), before Start and running (an 8 MB upload under
  polling); the partition erased and no `st/AHDI.IMG`: `/api/info` lists
  the floppy alone with `create_unavailable`'s sentence, `/api/new` gives
  409 and that sentence for each hard disk size, the floppy still made;
  `roms/ahdi.img` uploaded as `AHDI.IMG`: every size at once, no restart.
  The setup screen's disk page agrees (New greyed on ACSI 0/1 without a
  source), and since the once-a-second refresh follows an AHDI.IMG deleted
  or uploaded within 2 s, and web inserts and ejects, without leaving it.
- Uploads run in their own task and the server answers meanwhile (curl in
  another process: status in ~0.1 s during a 16 MB upload). The script's
  first version uploaded from the polling process with `http.client` and
  its polls waited for the whole upload (33.7 s): the client's doing, not
  the board's; it uploads through curl now.

## SD under memory pressure (2026-12-04, TODO 1)

`/api/status`'s board has `dma_free`, `dma_min`, `dma_largest` (internal
RAM DMA reaches: the S3's SD driver, WiFi, I2S) and `reset_reason`; the
web page shows them (DMA RAM, "last restart"). `tools/sd_soak.py` with the
PC on a copy of the MS-DOS 6.22 disk, a batch loop typed into it (`xcopy
c:\dos c:\zzl\ /y`, `deltree /y c:\zzl`, `goto a`), the speaker on
(silence: the I2S task running, no guest sound), uploads under polling:

| | boots | restarts | transfers | DMA free, polled low | DMA min | internal min |
|---|---|---|---|---|---|---|
| MaTouch, 2 MB transfers | 5 (power-on) | 0 | 53 ok | 19-267 B | 12 B | 5.2-7.2 KB |
| Tab5, 8 MB transfers | 3 (watchdog) | 0 | 36 ok | 2.0-2.2 KB | 28-80 B | 80-128 B |
| MaTouch, no transfers | 1 | 0 | - | 8.2 KB | 5.4 KB | 13 KB |
| Tab5, no transfers | 1 | 0 | - | 39.7 KB | 300 B | 32.7 KB |

Nothing failed: every transfer came back the same (MaTouch 0.16 MB/s up,
0.16-0.19 down; Tab5 0.57 up, 1.3 down), every status poll answered, no
restart; the MaTouch's SD driver kept working on its mount-time aligned
buffer with 12 bytes of DMA RAM left. But the web transfers, not the
card, take that RAM to nothing on both boards (the guest's disk loop
alone leaves 8 KB on the MaTouch, ~40 KB on the Tab5 between polls; its
300 B minimum fell between polls, unexplained): any other DMA allocation
then (a WiFi buffer, a new I2S or SD buffer) would fail. The MaTouch's
WiFi may take 32 dynamic RX buffers of ~1.6 KB from it
(`CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM`; TCP window 16 KB); the Tab5's
TCP window is 65535 (ESP-Hosted over SDIO). Traced and fixed the same day: the next section.

## DMA RAM during web transfers (2026-12-04, TODO 1)

What took the internal DMA-capable RAM, found with the console's `h`
(`heap_watch.c`) in measurement builds of esp32pc: the heap traced from
`h 1` (allocations kept until freed, their callers), a task copying the
internal DMA-capable ones held at each new low of the free size, `h 0`
printing that copy grouped by call stack (`tools/heap_decode.py` names the
callers). `sd_soak.py --before 'h 1' --stop 'h 0' --console FILE` runs it.

- **The MaTouch**: the transfer task, made for each upload or download
  with a 6 KB stack in internal RAM. The DMA-capable DRAM took it whenever a
  block that size was free, and fell from ~8 KB to 12 bytes; when none
  was, it went to the RTC RAM (8 KB, internal, not DMA-capable), which is
  how the first traced build missed it (DMA RAM 3 KB instead, the RTC
  RAM's free space 6 KB lower). Besides it, a transfer holds ~3 KB of
  small pieces there: the request's async copy (548 + 128 + 84 bytes),
  newlib's FILE block (428, kept), the task's TCB (352), lwIP's mailboxes
  for a connection, mDNS packets.
- **The Tab5**: esp_hosted's SDIO receive task copies every WiFi packet
  into `malloc()`'s memory (`sdio_drv.c`), internal RAM first under
  `SPIRAM_MALLOC_ALWAYSINTERNAL`: 28 packets of 1494 bytes waiting for
  lwIP (its 64 KB window) took 40 KB of the 45 KB, down to ~80 bytes.
- **The fixes**: the transfers run in two tasks made at start, taking
  requests from a queue (`web.c`), their stacks where `TRANSFER_CAPS`
  says, else in PSRAM at priority 4 (a transfer alone takes the other).
  The S3: RTC RAM (one 6 KB stack fits; the second in PSRAM). The P4:
  PSRAM, 4 KB each, since 2026-12-17 (as fast as internal RAM in the
  table below; internal from 2026-12-04, they took the main SRAM the
  emulation stack needed, see "Internal RAM that runs out"; its LP RAM is
  slow from the main cores: uploads 0.45 MB/s). A transfer used at most 2.6 KB of stack. On the
  Tab5, `tab5.c` points esp_hosted's `g_hosted_osi_funcs._h_malloc` at a
  PSRAM-first allocator before the radio starts (esp_hosted is a managed
  component: not patched in place).

`sd_soak.py` as in "SD under memory pressure" (the PC on a copy of the
MS-DOS disk in a copy loop, uploads and downloads under polling), 4
minutes a boot:

| | DMA free, polled low | up MB/s | down MB/s |
|---|---|---|---|
| MaTouch, before (5 boots) | 19-267 B | 0.16 | 0.16-0.19 |
| MaTouch, stack in PSRAM (3) | 5.0-5.5 KB | 0.15 | 0.12-0.13 |
| MaTouch, stack in RTC RAM (4) | 5.5-6.0 KB | 0.14-0.15 | 0.12-0.15 |
| Tab5, before (3) | 2.0-2.2 KB | 0.57 | 1.28-1.35 |
| Tab5, stacks in PSRAM, packets in PSRAM (3) | 36 KB | 0.72-0.75 | 1.01-1.05 |
| Tab5, stacks in LP RAM (2) | 36 KB | 0.44-0.45 | 0.97-0.98 |
| Tab5, 4 KB internal stacks, packets in PSRAM (3) | 27-28.5 KB | 0.68-0.74 | 1.00-1.05 |
| Tab5, the same, packets as before (1) | 2.2 KB | 0.56 | 1.00 |
| MaTouch, before, again the same day (2) | 19-175 B | 0.14-0.16 | 0.15-0.16 |
| Tab5, before, again the same day (2) | 2.2-2.4 KB | 0.56 | 0.96-0.98 |

No restart, every transfer the same, in every run. The first "before"
rows are from days earlier: run again the same day, the old firmware's
downloads matched the new ones (the Tab5's 1.3 MB/s was that day's WiFi).
Without the guest's
load the PSRAM stacks moved 0.16 up and 0.20 down on the MaTouch, 0.93 and
1.19 on the Tab5 (1.01 and 1.25 with internal ones): a PSRAM stack costs
only while the machine's own PSRAM traffic evicts it from the cache.
`dma_min` stays low on the Tab5 (300 bytes) because it adds up each
region's lowest (see the lessons): the watching task never saw the free
size under 41 KB there. The machine's start takes ~68 KB of internal RAM
on the Tab5 for good (the presenter's buffers, task stacks, I2S
descriptors).

Measurement builds (esp32pc, a build folder of their own, the app flashed
alone with esptool): `build/sdkconfig` copied with
`CONFIG_HEAP_TRACING_STANDALONE`, `CONFIG_HEAP_TRACE_HASH_MAP` and
`CONFIG_HEAP_TRACE_HASH_MAP_IN_EXT_RAM` (a free walks every record
otherwise), `CONFIG_HEAP_TRACING_STACK_DEPTH=10`; the Tab5's also
`CONFIG_ESP_SYSTEM_USE_FRAME_POINTER` (RISC-V's call stacks), the
bootloader's log level at WARN (it outgrew its 24 KB) and
`CONFIG_HEAP_PLACE_FUNCTION_INTO_FLASH` (internal RAM overflowed at link).

## Build matrix (2026-12-04, TODO 1)

`tools/build_matrix.py` and `tools/matrix.json`: the projects built on
esp32emu at revisions written down, from fresh checkouts, so a build
doesn't depend on a project's working tree, its local sdkconfig or a stale
build folder.

- **`matrix.json`**: each project's revision (`build_matrix.py pin` takes
  every sibling's HEAD; it refuses one with uncommitted changes or a commit
  its origin hasn't got, unless `--force`), its boards (the four Tab5-only
  ones: the Amiga, the Archimedes, the Mac II and the Classic II), a host
  test of its own that needs no ROMs (esp32ami's `make -C
  components/amiga/host test`), the ESP-IDF version (5.5.6: a run in
  another refuses), the sets and the variants. Sets: `smoke` (esp32pc on
  the MaTouch, esp32ami on the Tab5: one machine per board), `variants`
  (configurations a measurement needs: `heaptrace`, esp32pc on both boards,
  so `heap_watch.c` keeps compiling), `all` (every project on each of its
  boards, then the variants: 36 builds); or items by name.
- **`run`**: in `build/matrix/<date-time>` (ignored by git), esp32emu
  beside the projects as `--emu` says: `tree` (this working tree through a
  symlink, uncommitted changes and all: the check before committing a
  shared change) or a revision (a clone). Each project is cloned from
  `../<name>` when that has the revision, else from the origin beside
  esp32emu's, and checked out detached. Then esp32emu's host tests (the
  list in the script: diskspace, emudbg, Musashi's six configurations,
  ARM2's and the 6809's cases, the 6502's opcodes, the 65C816's interrupts
  and run/step diff, the two presenter tests; the Z80's and x86's suites
  and Klaus Dormann's 6502 test need downloaded files and aren't in it),
  then the projects' own, then the builds: `idf.py -B build-<board>
  -DIDF_TARGET=... -DSDKCONFIG=...` into a new folder, the sdkconfig from
  the project's defaults (a variant's lines written into it first, and
  checked still there afterwards), `--ccache` with `CCACHE_BASEDIR` the
  work folder. A build folder is deleted once it built (`--keep` keeps
  them); the logs stay. `report.md` and `results.json`: each item's
  result, seconds, the app's size and its partition's free share.

The first run (the working tree, the host tests, the smoke set and both
variants): 14 of 14, the builds 90-106 s each on this PC (esp32pc's app
2051 KB, 75% of its partition free; esp32ami's 3032 KB, 63%), esp32ami's
host tests 171 s. It found the presenter snapshot test no longer compiling
(`emu.c`'s second strip, its RAM check and log since 2026-11-28): its mock
panel has them now, turns a strip only later as the PPA does (a put waits
for room, `lcd_strips_wait()` turns the oldest) and checks a queued
strip's pixels unchanged when turned; each case runs into the framebuffer,
by one strip and by two. A presenter that reused a strip without waiting
fails it at once (tried on a copy of `emu.c`).
