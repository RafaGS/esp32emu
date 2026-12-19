#!/usr/bin/env python3
"""Waveshare SD backend ownership and integration regression."""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
HARNESS = TOOLS / "waveshare_sd_harness"

IDF_BASE = "880a203ae603d08a94d06aa01e0d6761958e5e9e"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def capture(command, **kwargs):
    return subprocess.check_output(
        command, text=True, **kwargs
    )


def prepare_native(source, native):
    native.mkdir()
    include = native / "include"

    (include / "driver").mkdir(parents=True)
    (include / "emu").mkdir()

    shutil.copyfile(
        source / "components/emu/sdcard.c",
        native / "sdcard.c"
    )

    shutil.copyfile(
        source / "components/emu/include/emu/sdcard.h",
        include / "emu/sdcard.h"
    )

    shutil.copyfile(
        HARNESS / "mock_idf.h",
        include / "mock_idf.h"
    )

    shutil.copyfile(
        HARNESS / "harness.c",
        native / "harness.c"
    )

    pub = (
        source / "components/fatfs/vfs/esp_vfs_fat.h"
    ).read_text()

    a = pub.index(
        "typedef enum {\n    ESP_VFS_FAT_SDMMC_MOUNT_NOT_STARTED"
    )

    b = pub.index(
        "} esp_vfs_fat_sdmmc_mount_result_t;", a
    ) + len("} esp_vfs_fat_sdmmc_mount_result_t;")

    (include / "mount_types.inc").write_text(pub[a:b] + "\n")

    text = (
        source / "components/fatfs/diskio/diskio_sdmmc.c"
    ).read_text()

    a = text.index("static DRESULT ff_sdmmc_ioctl")
    start = text.index("{", a)

    depth = 1
    end = start + 1

    while depth:
        if text[end] == "{":
            depth += 1
        elif text[end] == "}":
            depth -= 1
        end += 1

    (native / "trim.inc").write_text(text[a:end] + "\n")

    headers = [
        "sdkconfig.h",
        "driver/sdmmc_host.h",
        "esp_heap_caps.h",
        "esp_log.h",
        "esp_vfs_fat.h",
        "sdmmc_cmd.h",
        "sd_protocol_defs.h",
        "sd_pwr_ctrl_by_on_chip_ldo.h",
    ]

    for name in headers:
        (include / name).write_text('#include "mock_idf.h"\n')

    return native


def verify_reference(native, reference):
    paths = [
        "harness.c",
        "sdcard.c",
        "trim.inc",
        "include/mock_idf.h",
        "include/mount_types.inc",
        "include/emu/sdcard.h",
    ]

    for name in paths:
        require(
            (native / name).read_bytes() ==
            (reference / name).read_bytes(),
            f"Validated artifact mismatch: {name}"
        )

        print(f"IDENTICAL_HARNESS_ARTIFACT: {name}")

    print("HARNESS_REFERENCE_IDENTITY_OK")


def native_tests(source, work, cc, reference):
    native = prepare_native(source, work / "native")

    if reference:
        verify_reference(native, reference)

    compiler = shutil.which(cc)

    require(compiler, f"Native compiler not found: {cc}")

    flags = [
        "-std=c11",
        "-O1", "-g3",
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function",
        "-fno-omit-frame-pointer",
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        "-pthread",
        "-no-pie",
        f"-I{native / 'include'}",
    ]

    binary = native / "harness"

    subprocess.run([
        compiler, *flags,
        str(native / "harness.c"),
        "-o", str(binary),
    ], check=True)

    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1"

    cases = capture(
        [str(binary), "--list"], env=env
    ).splitlines()

    require(
        len(cases) == len(set(cases)) == 35,
        "Expected 35 distinct ownership cases"
    )

    for case in cases:
        result = subprocess.run(
            [str(binary), case],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=env,
        )

        print(result.stdout, end="", flush=True)

        require(
            result.returncode == 0,
            f"Ownership test failed: {case}"
        )

        require(
            result.stdout.startswith(f"PASS {case} "),
            f"Missing PASS marker: {case}"
        )

    print("OWNERSHIP_TESTS_PASSED=35/35")

    no_trim = native / "harness-no-trim"

    subprocess.run([
        compiler, *flags,
        "-DFF_USE_TRIM=0",
        str(native / "harness.c"),
        "-o", str(no_trim),
    ], check=True)

    subprocess.run([
        str(no_trim), "TR01-native-slot0-blocked"
    ], env=env, check=True)

    print("NO_TRIM_VARIANT_OK")


def verify_startup_guards(source):
    runtime = (
        source / "components/emu/emu.c"
    ).read_text()

    bringup = (
        source / "tools/waveshare_bringup/main/main.c"
    ).read_text()

    a = runtime.index("bool sd = sdcard_mount();")
    b = runtime.index("if (M->storage)", a)

    region = runtime[a:b]

    require(
        all(token in region for token in (
            "SDCARD_STATE_UNAVAILABLE",
            "for (;;)",
            "vTaskDelay",
        )),
        "Missing runtime startup guard"
    )

    a = bringup.index("static void cmd_sd(void)")
    b = bringup.index("sdcard_info_t info;", a)

    region = bringup[a:b]

    require(
        all(token in region for token in (
            "SDCARD_STATE_UNAVAILABLE",
            "for (;;)",
            "vTaskDelay",
        )),
        "Missing bring-up startup guard"
    )

    print("RUNTIME_STARTUP_GUARD_OK")
    print("BRINGUP_STARTUP_GUARD_OK")


def validate_idf(idf):
    revision = capture([
        "git", "-C", str(idf), "rev-parse", "HEAD"
    ]).strip()

    require(revision == IDF_BASE, "Unsupported ESP-IDF revision")

    dirty = capture([
        "git", "-C", str(idf), "status", "--porcelain"
    ]).strip()

    require(not dirty, "ESP-IDF working tree is not clean")


def integration(source, work, idf_path):
    require(idf_path, "Specify --idf-path or activate IDF_PATH")

    idf = Path(idf_path).resolve()

    require(
        Path(os.environ.get("IDF_PATH", "/")).resolve() == idf,
        "Activate the selected ESP-IDF environment"
    )

    validate_idf(idf)

    nm = shutil.which("riscv32-esp-elf-nm")
    require(nm, "ESP32-P4 toolchain not activated")

    project = work / "project"
    build = work / "build"
    log = work / "build.log"

    shutil.copytree(
        HARNESS / "integration", project
    )

    local = project / "components/fatfs"

    shutil.copytree(
        source / "components/fatfs", local
    )

    shutil.copyfile(
        source / "components/emu/sdcard.c",
        project / "main/sdcard.c"
    )

    include = project / "main/include/emu"
    include.mkdir(parents=True)

    shutil.copyfile(
        source / "components/emu/include/emu/sdcard.h",
        include / "sdcard.h"
    )

    build.mkdir()

    env = dict(os.environ)
    env["IDF_COMPONENT_MANAGER"] = "0"

    try:
        with log.open("w") as output:
            result = subprocess.run([
                sys.executable,
                str(idf / "tools/idf.py"),
                "-B", str(build),
                "-DIDF_TARGET=esp32p4",
                f"-DSDKCONFIG={build / 'sdkconfig'}",
                "build",
            ], cwd=project, env=env,
               stdout=output,
               stderr=subprocess.STDOUT)

        lines = log.read_text(errors="replace").splitlines()

        if result.returncode:
            print("\n".join(lines[-120:]))
            raise RuntimeError("Waveshare SD integration build failed")

        print("\n".join(lines[-12:]))

        config = set(
            (build / "sdkconfig").read_text().splitlines()
        )

        required = {
            "CONFIG_IDF_TARGET_ESP32P4=y",
            "CONFIG_VFS_SUPPORT_DIR=y",
            "CONFIG_FATFS_LFN_HEAP=y",
            "CONFIG_FATFS_VOLUME_COUNT=2",
            "CONFIG_FATFS_FS_LOCK=0",
            "CONFIG_FATFS_PER_FILE_CACHE=y",
            "# CONFIG_FATFS_USE_DYN_BUFFERS is not set",
        }

        require(
            required <= config,
            f"Unexpected configuration: {required - config}"
        )

        commands = json.loads(
            (build / "compile_commands.json").read_text()
        )

        compiled = set()

        for entry in commands:
            path = Path(entry["file"])

            if not path.is_absolute():
                path = Path(entry["directory"]) / path

            path = path.resolve()

            require(
                not path.is_relative_to(
                    (idf / "components/fatfs").resolve()
                ),
                f"SDK FatFs selected: {path}"
            )

            compiled.add(path)

        expected_sources = [
            project / "main/sdcard.c",
            local / "diskio/diskio_sdmmc.c",
            local / "src/ff.c",
            local / "vfs/vfs_fat_sdmmc.c",
        ]

        for path in expected_sources:
            require(
                path.resolve() in compiled,
                f"Missing compiled source: {path}"
            )

        elf = build / "sd03_integration.elf"

        require(
            elf.is_file() and elf.stat().st_size > 0,
            "Missing integration ELF"
        )

        symbols = {
            line.split()[-1]
            for line in capture([
                nm, "--defined-only", str(elf)
            ]).splitlines()
            if line.split()
        }

        expected_symbols = {
            "sdcard_mount",
            "sdcard_mount_state",
            "sdcard_info",
            "sdcard_space",
            "esp_vfs_fat_sdmmc_mount_ex",
            "sd_pwr_ctrl_new_on_chip_ldo",
            "sd_pwr_ctrl_del_on_chip_ldo",
        }

        require(
            expected_symbols <= symbols,
            f"Missing symbols: {expected_symbols - symbols}"
        )

        print("SD_BACKEND_LINK_OK")
        print("WAVESHARE_SD_BACKEND_INTEGRATION_OK")

    finally:
        validate_idf(idf)


def main():
    parser = argparse.ArgumentParser(description=__doc__)

    parser.add_argument("--cc", default="gcc")

    parser.add_argument(
        "--source-root",
        type=Path,
        default=TOOLS.parent,
    )

    parser.add_argument("--reference", type=Path)

    parser.add_argument(
        "--integration",
        action="store_true"
    )

    parser.add_argument(
        "--idf-path",
        default=os.environ.get("IDF_PATH")
    )

    args = parser.parse_args()
    source = args.source_root.resolve()

    with tempfile.TemporaryDirectory(
        prefix="esp32emu-waveshare-sd-regression-"
    ) as directory:

        work = Path(directory)

        native_tests(source, work, args.cc, args.reference)

        verify_startup_guards(source)

        if args.integration:
            integration(source, work, args.idf_path)

    print("WAVESHARE_SD_OWNERSHIP_TESTS_OK")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError) as err:
        print(f"ERROR: {err}", file=sys.stderr)
        sys.exit(1)
