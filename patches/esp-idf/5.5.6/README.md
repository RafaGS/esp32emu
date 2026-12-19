# ESP-IDF 5.5.6 SDMMC patches

## Scope

These patches are maintained for the Waveshare ESP32-P4
runtime. They correct SDMMC error propagation defects
identified during the storage contract audit.

Upstream ESP-IDF revision:

    880a203ae603d08a94d06aa01e0d6761958e5e9e

Tag: v5.5.6.

The original ESP-IDF checkout must remain unmodified.

## Patch series

### PATCH-SD-01 / SD-D22

File: components/esp_driver_sdmmc/src/sdmmc_transaction.c

Preserve the transaction return value when post-DMA
memory-to-cache synchronization succeeds.

If both operations fail, preserve the existing transaction
return error and log the cache synchronization error.

If the transaction return value indicates success, propagate
the cache synchronization error.

This patch does not change the existing priority between
the host return value and cmdinfo->error.

### PATCH-SD-02 / SD-D23

File: components/sdmmc/sdmmc_cmd.c

Preserve the original write error when querying the number
of successfully written blocks after a multi-block failure.

The diagnostic query must not replace the original error
or convert a failed write into a successful operation.

## Regression tests

Requirements:

- Clean ESP-IDF checkout at the exact revision above.
- Python 3.
- Git.
- Native GCC with AddressSanitizer and UndefinedBehaviorSanitizer.

From the esp32emu repository root:

    python3 tools/test_sdmmc_patches.py --idf-path "$IDF_PATH"

Alternatively, if IDF_PATH is already exported:

    python3 tools/test_sdmmc_patches.py

The runner verifies source and artifact identity, applies
and reverses both patches on temporary copies, extracts
the actual C functions, and compiles native test binaries.

Expected results:

    REVERSIBILITY_TESTS_PASSED=8/8
    ORIGINAL_DEFECTS_REPRODUCED=4/4
    PATCHED_TESTS_PASSED=22/22
    IDF_AND_ARTIFACTS_PRESERVED
    SDMMC_PATCH_REGRESSION_OK

The four original-code tests deliberately reproduce the
defective return values. PASS means reproduction succeeded.

Temporary files are removed automatically.

## Application policy

The patches are independent and reversible. Their intended
order is recorded in series.

SHA256SUMS records their expected content.

Do not apply these patches to the pristine reference SDK.
A separate, verified build SDK must be prepared before
building Waveshare firmware with these corrections.

The regression runner does not prepare a complete build SDK
and does not build or flash ESP32-P4 firmware.

## Limitations

The harness executes extracted C functions using simulated
hardware dependencies. It does not reproduce the complete
ESP-IDF ABI, hardware event timing, or DMA/cache behavior.

Lock calls are counted, but real RTOS concurrency is not tested.
Logging statements are inspected statically and are disabled
in the native harness.

The host return value still has priority over cmdinfo->error.
A simultaneous command error and M2C error can therefore
return the M2C error. This behavior is explicitly tested.

Successful native tests do not establish physical DMA
quiescence, power-loss safety, or storage integrity on hardware.

No ESP32-C6 firmware changes are involved.

## Maintenance

Any change to the SDK revision, patches, or harness requires
review of the expected hashes and repetition of the regression
tests. Do not update expected hashes merely to bypass failures.
