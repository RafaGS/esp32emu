# PATCH-SD-03: transactional native SDMMC mounting

Base:
- esp32emu: 89b485409adccbfe8708cd9bec89567da78ae1ed
- ESP-IDF 5.5.6: 880a203ae603d08a94d06aa01e0d6761958e5e9e

The archived patch is retained for provenance and reversibility.
Its changes are already incorporated into the local FatFs component.
Do not apply it again to the patched tree.

## Implementation

- Checked DiskIO registration and identity-checked withdrawal.
- Coordinated ownership of SDMMC card registrations.
- Read-only inspection of the FatFs logical-volume registry.
- Checked VFS registration and withdrawal.
- Transaction context with explicit resource ownership.
- Original mount error preserved independently of rollback errors.
- Reverse-order cleanup with retention on uncertainty.

Native SDMMC uses esp_vfs_fat_sdmmc_mount_ex().

Baseline A requires exclusive native slot 0 ownership and serialized
registry and volume lifecycle operations. It does not support hotplug,
concurrent mount/unmount, or formatting on mount failure.

A failed uncertain transaction retains the potentially reachable
resources and prevents a blind retry.

The legacy wrapper rejects externally owned DMA or power-control
resources because its return type cannot express their required
lifetime after an uncertain rollback.

## Regression tests

Run the native tests:

    python3 tools/test_fatfs_transaction.py

After activating the pinned ESP-IDF 5.5.6 environment:

    python3 tools/test_fatfs_transaction.py --integration

The native harness extracts actual production functions and context
types, compiling them with AddressSanitizer and UndefinedBehaviorSanitizer.

The integration runner compiles both ESP32-P4 profiles and verifies
local FatFs selection and the presence of the required ELF symbols.

Profile A uses FS_LOCK=0 without dynamic FatFs buffers.
Profile B uses FS_LOCK=16 and dynamic buffers for compile coverage.

## Validation

- Native fault injection: 34/34.
- Applicability, file identity, reversibility and integration: 10/10.
- ESP32-P4 compile and link profiles: 2/2.

## Remaining restrictions

These are native fault-model and target compile/link results, not
physical hardware validation.

The tests do not establish physical DMA quiescence, real SDMMC
recovery, or recoverable failure of internal Newlib lock allocation.

The runtime must migrate to mount_ex and honor FAILED_UNCERTAIN.
TRIM policy and real media write/read verification remain separate
integration requirements.

The ESP-IDF error-propagation patches SD-01 and SD-02 are not installed
by this local FatFs patch or its regression runner.

No C6 firmware modification, flash operation or microSD operation
is performed by these tests.
