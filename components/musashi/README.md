# musashi — 68000 CPU core

[Musashi](https://github.com/kstenerud/Musashi) (MIT licence, see `musashi/readme.txt`)
configured as a plain 68000, shared by the Atari STE (`../esp32ste`) and
Macintosh (`../esp32mac`) emulators, as a 68020 for the Macintosh LC and II
(`../esp32mac2`), or as a 68030 with its MMU for the Macintosh LC II and LC
III (`../esp32mac3`): the `M68K_CPU` choice in this component's Kconfig
(`CONFIG_M68K_68020` or `CONFIG_M68K_68030` in the project's
`sdkconfig.defaults`), `-DM68K_68020` or `-DM68K_68030` in host builds. The
Mac II's 68881 is Musashi's FPU, switched on with `m68k_set_fpu()`; the
68030 always has it. Or the type chosen at run time, 68000 to 68020
(`CONFIG_M68K_RUNTIME`, `-DM68K_RUNTIME`: the Amiga's A500 and A1200 in one
firmware): no `M68K_FIXED_CPU_TYPE`, so the type checks read
`m68k_set_cpu_type()`'s choice; measured for the Amiga's 68000 on the host
and the Tab5, no slower (2026-10-21). Set the type before
`m68k_use_table_copies()` (the copy takes its cycle counts).

## Source

Vendored from Matt Evans' fork, branch `umac-hacks`
(https://github.com/evansm7/Musashi, commit `b3144f1`). The fork adds embedded
options on top of upstream; pico-mac uses it to run a Mac on an RP2040:

- `M68K_DYNAMIC_INSTR_TABLES OFF`: the 64K-entry opcode jump table is generated
  at build time and kept in flash, not built at runtime in 256 KB of RAM
- `M68K_FIXED_CPU_TYPE`: the CPU model is fixed at compile time, so code for
  other models is dropped
- `M68K_FAST_FUNC`: an attribute hook, mapped to `IRAM_ATTR` here

## Local patches (`patches/`, applied on top of `umac-hacks`)

1. `0001` upstream fix b2425b5: `m68k_execute()` returned the wrong cycle count
   after `m68k_end_timeslice()`.
2. `0002` changes for the emulator:
   - `m68kmake` also generates a static `m68ki_static_cycles` table, so cycle
     counting works with static tables. The 68000 row is identical to the
     table upstream builds at runtime.
   - Fixed the fork's runtime builder (`SET_CPU_CYCLECOUNT` wrote to the wrong
     index).
   - 68000 bus errors push the 7-word group 0 frame (the fork only had the 68010
     frame). They also skip the per-instruction register snapshot, because a
     68000 does not restore registers.
   - New `m68k_bus_error(address, write)` raises a bus error from inside a
     memory callback.
   - The fast opcode fetch raises an address error on an odd PC again.
3. `0003` a double bus/address fault halts the CPU without the MAME `$FFFF01`
   read. On the ST that address raises another bus error, so the halt
   recursed until the stack overflowed.
4. `0004` `m68k_use_table_copies()`, `M68K_VECTOR_CALLBACK()`,
   `M68K_HALT_CALLBACK()` (in the vendored sources from the start).
5. `0005` the disassembler's table allocated on first use.
6. `0006` the 68020 build option; the fork's assert in
   `m68k_set_cpu_type()` gone.
7. `0007` the FPU beside a 68000-68020 (`m68k_set_fpu()`), the 68881's
   functions.
8. `0008` the 68030's MMU.
9. `0009` the opcode fetch through the prefetch.
10. `0010` the quick loop; no odd-PC check on extension words.
11. `0011` the machine's own loop (`M68K_HOST_LOOP`).
12. `0012` the state within gp's reach, the index's full format out of
    line, the address-error check's order.
13. `0013` extension-word reads always inline (`M68KI_IMM_INLINE`).
14. `0014` bus slots, the divides' timing, an interrupt's autovector time.
15. `0015` the interrupt's throwaway frame test, the CPU type first.
16. `0016` an immediate source's 2 cycles in the long sizes only.
17. `0017` `M68K_FAULT_ADDRESS`, MOVE's flags before its write,
    ADDQ.W #n,An 8 cycles, trace after a trap.
18. `0018` pairing in bus slots, ADD.L and friends from a register 8, the
    bit number's 2 cycles, the trace exception in slots.
19. `0019` STOP lowering the mask under a pending interrupt.
20. `0020` the prefetch's two words queued.
21. `0021` the queue lazy.
22. `0022` a double fault halts at once.
23. `0023` one `setjmp` a slice for both errors.
24. `0024` one packed dispatch table on the S3.
25. `0025` MOVE16 a line 1111 exception before the 68040.
26. `0026` FSAVE and FRESTORE through every control addressing mode.
27. `0027` `m68k_mmu_walking()`: the MMU's table walk as supervisor data.
28. `0028` a 68882's FSAVE frames (`m68k_set_fpu(2)`).
29. `0029` program-space reads through `m68k_fetch_memory_*()` (`M68K_FETCH_CALLBACKS`).
30. `0030` MOVEM.L to -(An) a long at a time on the 68030 and up.
31. `0031` a 68881's and a 68882's own instruction times.
32. `0032` a 68030 without `m68k_set_fpu()` takes line 1111 for FPU instructions.
33. `0033` a coprocessor other than the MMU or the FPU takes line 1111 on the 68020 and 68030.
34. `0034` a 68030's CACR keeps its own bits (0-4, 8-13).
35. `0035` FMOVEM: the address worked out once, the registers in their own order.
36. `0036` the FPU's operands take every addressing mode the 68881/68882 do.
37. `0037` FINT and FINTRZ round in the extended format, whatever the size.

`0004`-`0022` were written on 2026-12-01 from esp32emu's history, one per
commit that changed `musashi/` (each names its commit; dated as it), the
ones after as they come; `b3144f1` with all of them applied by `git am`
is the vendored tree byte for byte. A change to `musashi/` gets a patch of its own: in a clone of the
fork at `b3144f1` with the patches applied, `git -C <esp32emu> diff
--relative=components/musashi/musashi <commit>^ <commit> | git apply
--index`, commit with that commit's message, then `git format-patch
--start-number <n> HEAD~1`.

### What the patches change, by topic

- A 68030 without an FPU (`m68k_in.c`'s two FPU opcode handlers,
  regenerated; 2026-12-17): they ran the FPU on any 68030 or 68040,
  whatever `m68k_set_fpu()` said, so a 68030 alone (the Atari Falcon's,
  a stock one) behaved as if a coprocessor sat beside it: TOS 4 found an
  FPU and GEMBench timed its Float Math on a machine that has none. Now
  the 68040's own FPU, or the 68881/68882 `m68k_set_fpu()` puts beside a
  68020 or 68030; a 68030 alone takes line 1111 (the vector, the opcode's
  address stacked), as the chip does. esp32mac3 (the LC II and LC III, a
  68882 in their FPU slot) says `m68k_set_fpu(2)` itself since: it had got
  a 68881's times by this accident. `test_fpu_absent()` (the 68020's and
  68030's builds): an FADD takes line 1111 without the FPU and runs with
  a 68882; the old handlers fail it.
- A 68881's and a 68882's times (`m68kfpu.c`, `m68kcpu.c`, 2026-12-17):
  the FPU instructions were charged a 68040's few clocks (FADD 9, FMUL
  11, FDIV 43, every transcendental 400) beside any CPU; a 68881/68882
  is several times slower, and the Atari TT ran GEMBench's Float Math
  2.6 times as fast as a real one. Now the MC68881/MC68882 User's
  Manual's (tables 8-2, 8-3 and 8-6 to 8-8, cache case, the FPU on the
  CPU's clock, as WinUAE's fpp.cpp has them): an instruction holds the
  CPU for its part, a 68882's head overlapping the last one's tail, the
  tail running on beside integer instructions, the next FPU instruction
  waiting for it (`fpu_time()`, a clock the slices' used cycles carry
  on, `m68k_execute()`; idle after a reset). The arithmetic by operation
  and source format, FMOVECR, FMOVE out, FMOVE/FMOVEM of the control and
  data registers, FBcc, FScc, FSAVE and FRESTORE. The 68040's as they
  were. `test_fpu_timing()` (the 68020's and 68030's builds): 100 passes
  of FADD and DBRA 3902 clocks with a 68882 (39 a pass, as WinUAE
  measures and the manual says) and 5100 with a 68881, an FDIV's tail
  overlapping the integer instructions after it (a missing head planted:
  5585, the check fails). The Mac II's 68881 runs at the manual's speed
  too now.
- Program-space reads through their own callbacks (`m68kcpu.h`,
  `m68k.h`, `m68kconf.h`, 2026-12-17; `-DM68K_FETCH_CALLBACKS`, Musashi's
  `M68K_FETCH_READS`): every read with function code 2 or 6 (opcodes,
  extension words, PC-relative operands) goes to the machine's
  `m68k_fetch_memory_8/16/32()` after the MMU's translation, data reads to
  `m68k_read_memory_*()` as before. A 68030's instruction cache sees
  exactly those: the Atari TT's (sdltt, esp32ste's `ST_TT` build) times
  its caches and memories by them. `M68K_SEPARATE_READS` can't serve
  there: its immediate reads skip the MMU (its translation code names a
  variable that isn't there). The test inlines to nothing for data reads
  (their function code's bit 0 is set). `test_fetch_reads()` (`make
  run-030`'s second build): opcodes, extension words and a PC-relative
  operand through the fetch callbacks, an absolute one through the data
  ones (with the test planted wrong, all three checks fail).
- MOVEM.L to -(An) on the 68030 and up (`m68k_in.c`, regenerated,
  2026-12-17): each register went out as two word writes, the low one
  first, as a 68000 does; a 68030 writes the long in one access, as every
  other long write in Musashi already did. The Atari TT charges its
  memories by the access, and GEMBench's RAM test (MOVEM.L to -(An) half
  the time) took twice the writes there. The 68000 as before, and the
  68020/68EC020 too (a real one writes longs as well, but esp32ami's
  translator writes two words for its 68EC020 and its `jit_test` checks
  it against this: with the 68020 included, 20 of its 8312 cases
  differed). `test_movem_pd_writes()`: 2 long writes on the 68030, 4 word
  writes on the 68000 and the 68020.
- A 68882 (`m68kfpu.c`, `m68k_set_fpu(2)`, 2026-12-17): FSAVE wrote the
  68881's IDLE frame only ($1F18, 28 bytes), which is what programs size
  the chip by; the Atari TT has a 68882. With 2 FSAVE writes the 68882's
  ($1F38, 60 bytes: 14 longs of state, the last the BIU flags), (An)+ and
  -(An) moving by its size; FRESTORE (An)+ takes the 68882's BUSY frame
  ($D4) too. Any other value keeps the 68881's. `test_fpu_save_restore()`
  has the 68882's case (fails on the old code); the test Makefile rebuilds
  `m68kcpu.c`'s object when `m68kfpu.c` changes (it's included: its
  changes weren't compiled, and the runs mixed old and new code).
- The MMU's table walk as supervisor data (`m68kmmu.h`, `m68k.h`,
  2026-12-17): a 68030 reads and updates its descriptors as supervisor
  data whatever the access being translated, and the machines saw only
  the CPU's mode. The Atari TT refuses user accesses to its first 2 KB,
  where TOS 3.06 keeps its tables ($700): with more than 4 MB of ST-RAM a
  user program's first access to a page not yet in the cache walked the
  tables in user mode, the machine raised a bus error on the descriptor
  read, and TOS halted (a double bus fault at GEM's start; sdltt,
  esp32ste's `ST_TT` build). `m68k_mmu_walking()` is true while the MMU
  walks (the ATC's loads and PTEST), cleared by a bus error that ends a
  walk; esp32ste's `st_supervisor()` asks it. Nothing changes for a
  machine that doesn't.
- FSAVE and FRESTORE (`m68kfpu.c`, 2026-12-16): only FSAVE (An)+ and
  -(An) and FRESTORE (An) and (An)+ were taken, the rest logged as
  "unhandled" and skipped. TOS 3.06 resets the TT's 68882 with `FRESTORE
  $E35FE4.l` among its first instructions (sdltt, esp32ste's `ST_TT`
  build): the FPU wasn't reset and the next exception, with no stack yet,
  halted the CPU. Now every control mode the 68881/68882 take ((An),
  (d16,An), (d8,An,Xn), abs.w, abs.l; FRESTORE (d16,PC) and (d8,PC,Xn)
  too), the frames as before (a null frame after a reset, else the 68881's
  IDLE frame). `test/host_test.c`'s `test_fpu_save_restore()` (the 68020
  and the new `run-030` builds) fails on the old code; every `make run-*`
  passes.
- The other coprocessors (`m68k_in.c`'s cpBcc, cpDBcc, cpGEN, cpScc and
  cpTRAPcc, regenerated, 2026-12-17): on a 68020 or 68030 they only see
  coprocessor IDs 2-7 (the MMU's 0 and the FPU's 1 have their own
  handlers) and ran as nothing (cpTRAPcc skipped its words). No such
  coprocessor answers the interface's bus cycle on these machines, so
  the CPU takes line 1111 (the MC68030 manual), as now. A 68040's CINV
  and CPUSH ($F4xx) are among them: FreeMiNT's CPU probe runs $F418
  (CINVA) and takes line 1111 for "not a 68040", so on esp32ste's TT
  it took its 68030 for a 68040, ran `movec tc` (illegal on a 68030)
  and crashed into TOS's handler; FreeMiNT 1.18 boots there now.
  `test/host_test.c`'s `test_line_f_coprocessors()` (the 68020 and
  68030 builds) fails 14 checks on the old code; every `make run-*`
  passes.
- A 68030's CACR (`m68k_in.c`'s MOVEC, regenerated, 2026-12-17): it kept
  bits 14 and 15 as well ($FF1F), which a 68030 hasn't. The LC III's ROM
  sets bit 15 (the 68040's instruction cache enable) to tell a 68040, saw
  it stick, and ran the 68040's CINVA: harmless while that ran as
  nothing, line 1111 (patch 0033) at a point with no handler, and the LC
  III's screen stayed black. Now $3F1F: bits 0-4 and 8-13, the clear bits
  (CEI, CI, CED, CD) kept as written, as before, for the machines' cache
  models (esp32ste's TT acts on them and clears them). The LC III to the
  Finder from System 7.5.5 again (esp32mac3's host build).
  `test_cacr_bits()` (the 68020's $0F too); every `make run-*` passes.
- FMOVEM (`m68kfpu.c`, 2026-12-17): FPCR, FPSR and FPIAR moved one
  `READ_EA_32()`/`WRITE_EA_32()` call a register, so with (d16,An) each
  read a displacement word of its own: `fmovem.l fpcr/fpsr/fpiar,
  ($186,a0)` (FreeMiNT 1.19's context save on the Atari TT, at every trap
  of a process that had used the FPU) stored FPSR at A0 + the next
  instruction's first word, ran on two words late and wrote through an
  unset A2; the kernel's page tables broke and its stack overflowed. With
  -(An) and (An)+ FPCR and FPIAR came back swapped. FMOVEM.X put every
  register at (An)'s one address, re-read the extension words of (d8,An,Xn)
  and the absolute modes for each register, kept FP7 lowest in memory
  (restores agreed with saves, so that one rarely showed) and stopped at
  dynamic lists. Both now work out the address once (-(An) down by the
  whole size first, (An)+ up by it after), memory holds FPCR, FPSR, FPIAR
  and FP0 to FP7 upwards in every mode, the predecrement mask is FP7..FP0
  (bit 7 FP7), the others FP0..FP7, a dynamic list from Dn. FreeMiNT 1.19
  on the TT runs ping, MiNT-Net and TeraDesk since (esp32ste's host build).
  `test_fmovem()` (the 68020 and 68030 builds) fails 9 checks on the old
  code; every `make run-*` passes.
- The FPU's operands (`m68kfpu.c`, 2026-12-17): each of the twelve read
  and write helpers (byte, word, long, single, double, extended, packed)
  had its own few addressing modes. `FMOVE.X FPn,(d8,An,Xn)` wrote nothing
  ("WRITE_EA_FPE: unhandled mode 6": InShape's IS_SHADE on the Atari TT
  sat on a busy pointer where Hatari printed its error), the double,
  extended and long writes and the double and extended reads had no abs.W,
  the integer reads took abs.W unsigned, a packed operand took only (An),
  (An)+, -(An) and (d8,PC,Xn), FScc only Dn and (d16,An), FMOVE.B and
  FMOVE.W to Dn replaced the whole register, and a byte by -(A7) or (A7)+
  moved A7 by 1. Now `fpu_operand_ea()` works out a memory operand's
  address for every format: (An), (An)+ and -(An) by the size (a byte's
  by 2 on A7), (d16,An), (d8,An,Xn) with the 68020's full extension words,
  abs.W sign-extended, abs.L, and for a source (d16,PC) and (d8,PC,Xn);
  an extended immediate is read through the instruction stream (a packed
  one still isn't taken). `test_fpu_operand_modes()` (the 68020 and 68030
  builds) fails 12 checks on the old code; every `make run-*` passes; the
  TT's 22-program survey, FPU-Check, Plasma 882 and System 7.5.5 on the
  Mac II and LC III (their host builds) give the same pictures as before.
- FINT and FINTRZ (`m68kfpu.c`, 2026-12-17): both went through a 32-bit
  integer, so a value past a long saturated: FINT of 2e12 gave 2147483647,
  and the Mac II's Calculator (System 7.5.5, the 68881; its SANE turns a
  number into decimal digits with FINT of the number times 10^n) showed
  ".02147483647" for every result; -0.4 came back as +0. Now both use
  softfloat's `floatx80_round_to_int()`, FINT by FPCR's rounding mode,
  FINTRZ towards zero. `test_fint()` (the 68020 and 68030 builds) fails 4
  of its 11 checks on the old code; every `make run-*` passes; the Mac
  II's and LC III's Calculators give 4 for 2+2 and 3.1415929204 for
  355/113, and the TT's survey and the Falcon's FPU programs the same
  pictures as before.
- MOVE16 on the older CPUs (`m68k_in.c`, regenerated, 2026-12-16): the
  static table (`M68K_DYNAMIC_INSTR_TABLES` off) holds every CPU's
  handlers, each later CPU's own checking the CPU type itself, and MOVE16
  ($F620-$F627) didn't: a 68000 or 68020 ran it as the 68040's instead of
  taking the line 1111 exception. TOS 1.00 calls its own routines through
  line-F opcodes, `$F624` among them (its resource fix-up): esp32ste's
  TOS 1.00 reached its desktop without the menu's titles. A scan of every
  opcode whose 68000 cycle count is 0 found no other handler without the
  check. `test/host_test.c`'s `test_line_f_move16()` (the 68000 and the
  68020 builds) fails on the old code; every `make run-*` passes; the
  68000 projects (the Macs, the Amiga, the QL, the ST) built.

- `m68kmake.c`'s immediate-source case (ASG's "immediate modes take 2
  extra cycles"), 2026-11-30: only for the long sizes now. The 68000's
  manual gives ADD/SUB/AND/OR.L <ea>,Dn 8 (not 6) for an immediate source,
  which is those 2; the byte and word forms are 4 + 4: ADD.W #1,D1 takes
  8, not 10, and ADDA/SUBA.W #imm 12, not 14, as Hatari's cycle-exact
  68000 has them (esp32ste's `tools/cpuprobe.py`). The 68000 column of
  `generated/` (regenerated) changed in those entries only. Checked: the
  ST's probe and a loader that syncs to the video counter through
  `sub.w #$40,d3` the same as Hatari; the Amiga's 96-game collection 92
  the same, 4 with small timing shifts (a scroll position, a fade step);
  its replays pass; the QL and the Mac Plus boot.
- ADDQ.W #n,An (`m68k_in.c`'s table, 2026-11-30): 8 cycles on the 68000,
  as SUBQ.W #n,An and the 68000's manual have it; the fork had 4. Found
  by an ST demo's music player that fits a line to the cycle (esp32ste's
  `tools/cpuprobe.py`: Hatari's 8). Checked on the other 68000s: the
  Amiga's 96-game collection 86 the same, 10 with small timing shifts (an
  animation's or a scroller's phase, a stage reached at another frame;
  pictures looked at), its 4 replays pass; the QL and the Mac Plus boot.
- MOVE sets its flags before its write (`m68k_in.c`, its 37 handlers that
  write, 2026-11-30): a bus error on the write stacks the new flags in
  the frame's SR, as a 68000 does (and Hatari's cycle-exact core); the
  fork set them after, and a write that faulted left the old ones.
  Without a fault nothing changes. ULM's protection checksums the frame.
- `M68K_FAULT_ADDRESS` (`CONFIG_M68K_FAULT_ADDRESS`, off unless a project
  sets it, the ST does; 2026-11-30): a bus error's group 0 frame holds
  the access's whole 32-bit address, the top byte its 24-bit bus leaves
  off. The machine's callbacks get the address masked, so each data
  access notes it (`m68ki_note_address()`, a store), and
  `m68k_bus_error()` takes its top byte (an instruction fetch's bus error
  still the masked one). The 68000's frame's status word has the
  instruction register's upper 11 bits, and a trapping instruction
  (TRAP, TRAPV, CHK, a divide by zero) keeps its trace exception, taken
  after the trap's (`m68kcpu.h`, the same day). `test_bus_error_write`
  checks the frame (`make -C components/musashi/test run-st` with the
  address's top byte).
- ADD, SUB, AND and OR.L <ea>,Dn and ADDA/SUBA.L from a register
  (`m68k_in.c`'s `er d`/`er a` and `d`/`a` entries, 2026-12-01): 8 cycles on
  the 68000, as its manual's footnote has them for a register or an
  immediate source (the immediate ones got theirs on 2026-11-30); the
  fork's 6 rounded to the same slots on the ST and the Amiga (whose
  table is rounded up at init: unchanged), but the ST's pairing (below)
  took ADD.L D0,D1 for an instruction ending at mid-slot. CMP.L and
  CMPA.L stay 6. The 68000 column of `generated/` changed in those
  entries only. The QL's `PRINT 2+2` and the Mac Plus's boot on their
  hosts.
- A double fault stops the 68000 at once (`m68kcpu.h`, 2026-12-01; on
  top of `0003`): a bus error while a bus or address error's frame is
  written halts the CPU and longjmps out, so the frame's other words
  aren't written, and the bus error's trap in `m68k_execute()` ends the
  slice with its time spent while the CPU is halted, as the address
  error's trap did. Before, the fault returned into the frame being
  written and the loop ran on (it never looks at `CPU_STOPPED`): on the
  ST two crashed loaders' stacks walked down through the DMA sound and
  blitter registers, started a blit of 65536 x 65535 words, and the
  blitter's wait wrapped Musashi's cycle count round (the host hung).
  `test_double_fault` checks one faulting write, one halt, the slice's
  time and a halted next slice.
- One `setjmp` a slice for both errors (`m68kcpu.h`, 2026-12-01): with
  address and bus errors both on, `m68ki_set_address_error_trap()` is a
  `switch` on one `setjmp`, a bus error coming back with `M68KI_TRAP_BUS`
  (`m68ki_bus_trap_jump()`), and `m68ki_check_bus_error_trap()` is empty;
  otherwise (the Amiga's no bus errors, the macOS `sigsetjmp`) as before.
  On the Xtensa each `setjmp` spills the register windows: the MaTouch's
  ST, a slice a line at least, spent 5.1% of core 1 in `setjmp`, 2.6%
  now; its high-resolution desktop 39.4 -> 40.2-41.6 frames a second (60
  s counts, two each). `test_double_fault` now has an instruction after
  the fault that must not run (a bus error's return that missed the halt
  ran one: the old NOP hid it).
- A packed dispatch table (`M68K_PACKED_TABLE`, `CONFIG_M68K_PACKED_TABLE`,
  on by default for the ESP32-S3 only; 2026-12-01):
  `m68k_use_table_copies()` builds one 32-bit word an opcode in the jump
  table copy's place, the handler's offset in words from the lowest
  handler (24 bits) and its cycles (8), and the three dispatch sites
  (`m68ki_run_instruction()`) take both with one load: on the S3 the
  jump table's load and call were 15% of the MaTouch's ST core 1, the
  cycle table's 8% (256 and 64 KB in PSRAM against a 32 KB data cache).
  Built only if every handler fits (the S3's IRAM and flash lie ~28 MB
  apart; the P4's 255 MB: off there), else the jump table as before
  (`m68k_packed_dispatch()` says which). The cycle copy stays (exceptions
  read it); `m68k_cycles_changed()` gives the packed words a machine's
  later changes to it (the ST's slot waits), `m68k_set_cpu_type()` drops
  the table. The ST's desktop 40-41.6 -> 45.2 frames a second; the host
  tests' `run-packed` (fails with a cycle off in the packed path), the
  ST's 145 Pasti titles, the Mac Plus's and the QL's boot pictures the
  same with and without it. Tried and not kept (2026-12-02): a 16-bit
  index an opcode (128 KB) into the 1968 distinct words (8 KB), half the
  table: the ST's desktop 41.6 frames a second against 45.2 in the same
  session, the second load waiting on the first.
- `m68k_set_cpu_type()` (in `m68kcpu.c`): the fork's
  `assert(cpu_type == M68K_FIXED_CPU_TYPE)` compared the public CPU type
  with the internal bit mask (true by chance for the 68000 only); removed.
- The FPU (`m68kfpu.c`, MAME's 68040 FPU): `m68k_set_fpu(on)` (a
  `has_fpu` flag in the CPU state) runs it beside a 68000-68020 too
  (`m68k_in.c`'s two FPU opcode handlers, regenerated); the 68881's
  transcendental functions (FSINH ... FACOS, which the 68040 leaves to
  software) through libm in double precision, and FGETMAN, FSCALE.
  `fatalerror()` logs the first few times instead of calling `exit()`
  (which on a board restarts it).

- `M68K_EMULATE_PREFETCH` (`CONFIG_M68K_PREFETCH`, off by default; the
  Atari ST uses it since 2026-12-01, the Amiga fetches ahead for its 68000
  in its own `m68k_read_immediate_16()` since 2026-11-25, which spares its
  68EC020 the bookkeeping): `m68ki_read_opcode_16()` takes the opcode from
  the prefetch too, as `m68ki_read_imm_16()` already did for extension
  words (the fork's opcode fetch skipped it). Two words queued
  (`m68ki_prefetch_take()`, since 2026-12-01; one before), as the 68000's
  IRD and IRC hold them when an instruction begins, each as memory had it
  when the word before it was taken. An instruction writing over the next
  one then runs the old word, even its second word: a read-modify-write
  prefetches before it writes. MOVE writes before its last prefetch (to
  -(An) after it): a MOVE over the queue's second word leaves its new
  value there. The queue is lazy: a word is read when it's taken, or just
  before a write over it (`m68ki_prefetch_writing()`, from each write
  function: one compare inline, the rest out of line), so no more reads
  than without the option. Fetched at once and inlined, the two words
  after every branch's target and the bigger handlers (the ST's code 7%
  bigger) cost the ST's host build 11%; now 1-3% (the code 3% bigger).
  Memory changed by anything else than the CPU's writes (DMA, a blitter)
  between a word's queuing and its taking would show through, which a
  68000 wouldn't. Copylock-style trace decoders (Razor
  1911's Voyage, Rob Northen's on the ST: Rick Dangerous) toggle the next
  instruction; Toki's boot code rewrites the displacement of the DBcc after
  its ADD.L (with one word queued it looped elsewhere and crashed).
  The write functions check the queue first, so `M68K_FAULT_ADDRESS`
  still notes the write's own address after a queued word's read.
  `make -C components/musashi/test run-prefetch` checks self-modifying
  opcodes, extension-word prefetch, branch refetching and the second word
  (ADD.W, MOVE.W, MOVE.W to -(An) over the next ADDI's immediate) with the
  option on; the default test also checks it off.
- `m68k_execute()`'s quick loop (2026-11-25): while T1 and T0 are clear
  and no debugger looks as a slice starts (`M68K_DEBUGGER_WANTED()`,
  `m68kconf.h`), an instruction is the opcode, the handler and the cycles,
  and `m68ki_tracing` is the only test after it. An SR write that sets a
  trace bit marks `m68ki_tracing` (`m68ki_trace_sr()`, bit 0, which
  `m68ki_exception_if_trace()` ignores), and the loop hands over to the
  original one before the next instruction; a debugger's map takes effect
  at the next slice. `m68ki_trace_t0()` tests T0 before writing. The hosts'
  own hook (`M68K_QUICK_CALLBACK()`) runs in both loops. `make -C
  components/musashi/test run run-020` traces T1 set by MOVE to SR and RTE,
  cleared by MOVE to SR, and T0 on a 68020, in slices of 1 to 100000
  cycles: the old loop gives the same; without the mark the one-slice case
  traces nothing.
- The machine's own loop (`CONFIG_M68K_HOST_LOOP`, `-DM68K_HOST_LOOP`,
  2026-11-26; off unless a project sets it, the Amiga does): the quick
  loop hands runs of instructions to the machine's `m68k_host_run()`
  (`m68kconf.h`), which does what the quick loop does with its own
  instruction fetch inline and `m68k_loop`'s pointers to the state. It
  returns 0 for a slice it leaves to Musashi (the Amiga's 68000), and
  stops at the slice's end, a trace mark, or a PC it leaves to Musashi (odd
  ones: the address error), which Musashi runs before calling it again.
  `make -C components/musashi/test run-hostloop` runs every check through
  a plain machine loop, 68000 and 68020; a loop that doesn't stop for the
  trace mark, or that fetches odd PCs itself, fails them. (Extension words
  read inline in the handlers through a window of the machine's were
  tried with it and measured no faster on the Tab5: not kept.)
- The CPU's state within the RISC-V global pointer's reach
  (`M68K_STATE_ATTR`, `m68kconf.h`, 2026-11-26; ESP-IDF on RISC-V only):
  `m68ki_cpu`, the cycle counts and the trace mark in section
  `.sdata.m68k`, so the linker reaches them from gp and every handler and
  helper builds `m68ki_cpu`'s address in one instruction instead of two.
  `m68ki_cpu` is 560 bytes for that: the 68030 MMU's page cache is apart
  (`m68ki_mmu_last`): the linker relaxes a reference only if the whole
  object, plus a margin for alignment, lies within the window. Not plain
  `.sdata` either: that starts at the window's very edge.
  The state lands 168 bytes below gp on the Amiga, 440-456 on the other
  P4 projects, every reference relaxed.
- `m68ki_get_ea_ix()`: the 68020's full extension format out of line
  (`m68ki_get_ea_ix_full()`), so the brief format, the common one, saves
  three registers around its call instead of five (2026-11-26).
- `m68ki_check_address_error_010_less()` tests the address's bit before
  the CPU type: with the type chosen at run time (`M68K_RUNTIME`) an even
  access costs one test instead of the type's load and two; a fixed type
  folds away as before (2026-11-26).
- No odd-PC check on extension words without the prefetch
  (`m68ki_read_imm_16/32()`): the opcode's fetch checks the PC, and an
  instruction's words follow it two bytes at a time, so it never fired;
  without it GCC inlines the read into the handlers and operand helpers.
  Not into all: 268 handlers (the DBcc ones among them) called an out-of-line
  copy, a call more per extension word; without the prefetch the reads are
  always inline now (`M68KI_IMM_INLINE`, 2026-11-26; ~24 KB more code on
  the Amiga).
- `M68K_HALT_CALLBACK()` (in `m68kcpu.h`, both double-fault halts): tells
  the machine that the CPU halted (`m68k_host_halted()`), so the emulation
  stops running it and logs the fault once.
- `M68K_VECTOR_CALLBACK(v)` (in `m68ki_jump_vector()`): every exception,
  after its frame is pushed (`m68k_host_exception()`). The ST uses it to
  find GEMDOS's memory block (`Getmpb`, trap #13) for the free RAM display.
- An interrupt costs the level's autovector time whatever vector the
  acknowledge gives (`m68ki_exception_interrupt()`, 2026-11-29): the
  exception table has 4 for the user vectors (48-255), so the ST's MFP
  interrupts cost 4 cycles instead of 44. The other machines autovector.
  `test_interrupt_cycles` compares the two.
- `CONFIG_M68K_BUS_SLOTS` (`-DM68K_BUS_SLOTS`, off unless a project sets
  it, the ST does; 2026-11-29): `M68K_SLOT_ROUND()` after each
  instruction in Musashi's loops rounds the remaining cycles down to a
  multiple of 4, so every instruction takes whole 4-cycle bus slots, its
  dynamic parts (shifts, MULU's bits, branches) included: the ST's 68000
  shares RAM with the video in 4-cycle slots (DBRA 12, EXG 8). A rounded
  table can't do it (the dynamic parts come after). A machine's own loop
  (`M68K_HOST_LOOP`) does its own. `CONFIG_M68K_DIVIDE_TIMING`
  (`-DM68K_DIVIDE_TIMING`, the ST too): DIVU and DIVS give back what the
  table's worst case (140, 158) overcharges, from the 68000's microcode
  steps (Jorge Cwik's analysis: 76-136 and 120-156 cycles, an overflow
  10 or 16-18); `M68K_DIVU_TIME()`/`M68K_DIVS_TIME()` in the four
  handlers (`m68k_in.c`, regenerated). Measured against Hatari's
  cycle-exact 68000 with esp32ste's `tools/cpuprobe.py`. `make -C
  components/musashi/test run-st` runs the checks with both
  (`test_bus_slots`, `test_divide_time`; the other builds check the
  table's times), and with the divides alone.
  Pairing (2026-12-01, `m68kcpu.h`'s `m68ki_slot_*()`): only the bus
  accesses keep to the slots, so an instruction that ends with an odd
  number of 2-cycle internal steps (EXG, CMP.L, a shift, MULU, ADD.L to a
  register: "np n") and one that starts with them (a taken branch or
  DBcc, an index or predecrement operand read first, JMP/JSR through a
  displacement) share one: 4 cycles less than both rounded (exg + bra 16,
  not 20). `M68K_SLOT_BEFORE(ir)` gives an instruction that starts so
  back 4 before its handler (its accesses' places with it), a branch
  after (its time says whether it was taken); `M68K_SLOT_ROUND(ir)` notes
  whether one ended at mid-slot (its class, `m68ki_slot_tail_end()`, and
  its time). A machine whose table holds such a start's wait (the ST's
  `slot_gaps()`) asks `m68k_slot_lead()` and `m68k_slot_tail_end()`. No
  pairing across an exception; the trace exception (34, taken after the
  rounding) rounded to 36. BCHG, BCLR and BSET on a data register (and
  their immediate forms) 2 cycles less for a bit in the low word, as on
  the 68000 (BSET 6 or 8), with bus slots only: a table rounded at init
  (the Amiga's) keeps the worst case. Esp32ste's `tools/cpuprobe.py
  KIND=pairs` and `pairs2`, 66 pairs and their controls, all Hatari's;
  `test_bus_pairing` fails without it. Only the ST sets bus slots.
- STOP that lowers the mask under a pending interrupt (2026-12-01,
  `m68k_in.c`'s `stop`, regenerated): the new SR without the check
  (`m68ki_set_sr_noint()`), then the slice ends, and the next one's check
  in `m68k_execute()` takes the interrupt, STOP's 4 cycles counted. Taken
  inside `m68ki_set_sr()` it came during STOP, and the stop's end of the
  slice dropped the exception's time: the ST's HBL handler started at the
  next line's cycle 0 instead of ~60 cycles after the STOP (esp32ste's
  `tools/lenprobe.py hblwin50` and `vblprobe.py`, as Hatari has them).
- `m68k_use_table_copies(buf)` (in `m68kcpu.c`, needs `<string.h>`): runs
  from copies of the opcode jump table and the 68000 cycle table in `buf`
  (0x50000 bytes). On the ESP32 read-only data stays in flash, so the
  tables are copied to PSRAM at start; reading them from flash cost about
  25% of the emulation speed.

- The 68030's MMU (`m68kmmu.h`, rewritten from the MC68030 User's Manual
  with MAME's `m68kmmu.h` to check against; the fork's walked the tables on
  every access, had no transparent translation, read the 030's PMOVE
  TT0/TT1 as SRP/CRP and called `exit()` on anything else): TT0/TT1, TC
  (IS, TIA-TID, PS, SRE, FCL), short and long descriptors, early
  termination, indirect descriptors, U and M written back, a direct-mapped
  ATC of 256 pages; PMOVE (all three formats, FD respected: TC, SRP and CRP
  flush the ATC without it, TT0/TT1 never do), PFLUSH, PLOAD (fills the
  ATC), PTEST (MMUSR, An). Faults are logged and the access goes through
  untranslated: no MMU exceptions, so no virtual memory. Accesses pass
  their function code and direction (`pmmu_translate_addr(addr, fc,
  write)`), a reset turns translation off. **The instructions after a
  PMOVE that changes translation keep the old mapping** up to the end of
  their 16-byte cache line (the first fetch elsewhere ends it, a run of
  PMOVEs keeps the first mapping): Apple's ROMs switch with `pmove
  (a3),tc; jmp (a5)`, where the `jmp` was fetched before and its address
  means something else under the new tables.
- The disassembler's opcode table (`m68kdasm.c`, 256 KB) is allocated
  when it's first used instead of being static: the firmware disassembles
  for the debugger only, and 256 KB of static RAM doesn't fit next to the
  rest (it goes to PSRAM).

`m68kconf.h` turns on `M68K_INSTRUCTION_HOOK` for the debugger (emudbg.h):
before each instruction it tests a pointer, `m68k_dbg_map`, and calls
`m68k_dbg_hit()` (`m68k_dbg.c`) in pages with a breakpoint. Built with
`-DM68K_INSTRUCTION_HOOK=2`, the hook also calls the machine's
`m68k_host_instruction()`: the host harnesses' trace options.

## Layout

| Path | What |
|---|---|
| `m68kconf.h` | Emulator configuration (replaces upstream's) |
| `musashi/` | Vendored core sources, `m68k_in.c` and the `m68kmake.c` generator |
| `patches/` | What `musashi/` changes in the fork's `b3144f1`, one patch a change |
| `generated/` | `m68kops.c/h` produced by `m68kmake`, committed |
| `tools/regen_ops.sh` | Rebuild `generated/` after changing `m68k_in.c` or `m68kmake.c` |
| `test/` | Host tests, run with `make -C components/musashi/test` |

## Host interface

The machine provides the memory callbacks declared in `m68k.h`:
`m68k_read_memory_8/16/32`, `m68k_write_memory_8/16/32` and
`m68k_read_disassembler_16/32`, and the hooks declared in `m68kconf.h`:

- `m68k_host_illegal(opcode)`: illegal opcodes, offered to the machine
  first; nonzero means handled (native calls from the machine's own 68000
  code: the ST's GEMDOS cartridge, the Mac's disk driver)
- `m68k_host_halted()`: a double bus/address fault halted the CPU
- `m68k_host_exception(vector)`: every exception, after its frame is pushed
- `m68k_host_instruction(pc)`: only with `-DM68K_INSTRUCTION_HOOK=2`

For the debugger, `m68k_dbg.c` is the 68000's `emudbg_arch_68000`; the
machine gives it side-effect-free peek and poke functions.

It must also set:

- `m68k_set_int_ack_callback()`: return a vector number (MFP) or
  `M68K_INT_ACK_AUTOVECTOR` (HBL/VBL)
- `m68k_set_reset_instr_callback()`: the `RESET` instruction
