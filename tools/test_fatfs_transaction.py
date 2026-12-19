#!/usr/bin/env python3
"""Native SDMMC transaction tests and optional ESP32-P4 integration."""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


TOOLS = Path(__file__).resolve().parent
HARNESS = TOOLS / "fatfs_transaction_harness"
IDF_BASE = "880a203ae603d08a94d06aa01e0d6761958e5e9e"

SYMBOLS = {
    "esp_vfs_fat_sdmmc_mount_ex",
    "esp_vfs_fat_sdmmc_mount",
    "esp_vfs_fat_sdspi_mount",
    "esp_vfs_fat_sdcard_unmount",
    "esp_vfs_fat_sdcard_format_cfg",
    "esp_vfs_fat_sdmmc_unmount",
    "esp_vfs_fat_check_register_cfg",
    "esp_vfs_fat_register_checked",
    "esp_vfs_fat_unregister_checked",
    "ff_diskio_register_checked",
    "ff_diskio_check_identity",
    "ff_diskio_unregister_checked",
    "ff_diskio_register_sdmmc_checked",
    "ff_diskio_unregister_sdmmc_checked",
    "ff_get_registered_fs",
}

FATFS_SOURCES = {
    "diskio/diskio.c",
    "diskio/diskio_sdmmc.c",
    "src/ff.c",
    "vfs/vfs_fat.c",
    "vfs/vfs_fat_sdmmc.c",
    "port/freertos/ffsystem.c",
}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def capture(command, **kwargs):
    return subprocess.check_output(
        command, text=True, **kwargs
    )


def native_tests(source, work, cc):
    native = work / "native"
    native.mkdir()

    compiler = shutil.which(cc)
    require(compiler, f"Native compiler not found: {cc}")

    shutil.copyfile(
        HARNESS / "harness.c", native / "harness.c"
    )

    subprocess.run([
        sys.executable,
        str(HARNESS / "extract_functions.py"),
        str(source),
        str(native),
    ], check=True)

    binary = native / "harness"

    subprocess.run([
        compiler,
        "-std=c11",
        "-O1", "-g3",
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function",
        "-fno-omit-frame-pointer",
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        "-no-pie",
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
        len(cases) == len(set(cases)) == 34,
        "Expected 34 distinct native cases"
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
            f"Native regression failed: {case}"
        )

        require(
            result.stdout.startswith(f"PASS {case} "),
            f"Missing PASS marker: {case}"
        )

    print("TESTS_PASSED=34/34")
    print("FATFS_TRANSACTION_FAULT_TESTS_OK")


def validate_idf(idf):
    revision = capture([
        "git", "-C", str(idf), "rev-parse", "HEAD"
    ]).strip()

    require(revision == IDF_BASE, "Unsupported ESP-IDF revision")

    dirty = capture([
        "git", "-C", str(idf), "status", "--porcelain"
    ]).strip()

    require(not dirty, "ESP-IDF working tree is not clean")


def integration_tests(source, work, idf_path):
    require(idf_path, "Specify --idf-path or activate IDF_PATH")
    idf = Path(idf_path).resolve()

    require(
        Path(os.environ.get("IDF_PATH", "/")).resolve() == idf,
        "Activate the selected ESP-IDF export.sh first"
    )

    validate_idf(idf)

    nm = shutil.which("riscv32-esp-elf-nm")
    require(nm, "ESP32-P4 toolchain not activated")

    project = work / "project"

    shutil.copytree(
        HARNESS / "integration", project
    )

    local = project / "components/fatfs"
    shutil.copytree(source / "components/fatfs", local)

    env = dict(os.environ)
    env["IDF_COMPONENT_MANAGER"] = "0"

    try:
        for profile in ("A", "B"):
            build = work / f"build-{profile}"
            build.mkdir()
            log = work / f"build-{profile}.log"

            command = [
                sys.executable,
                str(idf / "tools/idf.py"),
                "-B", str(build),
                "-DIDF_TARGET=esp32p4",
                f"-DSDKCONFIG={build / 'sdkconfig'}",
                f"-DSDKCONFIG_DEFAULTS="
                f"{project / f'profile-{profile}.defaults'}",
                "build",
            ]

            with log.open("w") as output:
                result = subprocess.run(
                    command,
                    cwd=project,
                    env=env,
                    stdout=output,
                    stderr=subprocess.STDOUT,
                )

            lines = log.read_text(errors="replace").splitlines()

            if result.returncode:
                print("\n".join(lines[-120:]))
                raise RuntimeError(f"Profile {profile} build failed")

            print("\n".join(lines[-12:]))

            for line in lines:
                if "SD03_CFG" in line:
                    print(line)

            config = set(
                (build / "sdkconfig").read_text().splitlines()
            )

            required = {
                "CONFIG_IDF_TARGET_ESP32P4=y",
                "CONFIG_VFS_SUPPORT_DIR=y",
                "CONFIG_FATFS_LFN_HEAP=y",
                "CONFIG_FATFS_VOLUME_COUNT=2",
                "CONFIG_FATFS_PER_FILE_CACHE=y",
            }

            if profile == "A":
                required |= {
                    "CONFIG_FATFS_FS_LOCK=0",
                    "# CONFIG_FATFS_USE_DYN_BUFFERS is not set",
                }
            else:
                required |= {
                    "CONFIG_FATFS_FS_LOCK=16",
                    "CONFIG_FATFS_USE_DYN_BUFFERS=y",
                }

            require(
                required <= config,
                f"Unexpected configuration: {required - config}"
            )

            commands = json.loads(
                (build / "compile_commands.json").read_text()
            )

            compiled = set()
            sdk_fatfs = (idf / "components/fatfs").resolve()
            local_fatfs = local.resolve()

            for entry in commands:
                path = Path(entry["file"])

                if not path.is_absolute():
                    path = Path(entry["directory"]) / path

                path = path.resolve()

                require(
                    not path.is_relative_to(sdk_fatfs),
                    f"SDK FatFs selected: {path}"
                )

                if path.is_relative_to(local_fatfs):
                    compiled.add(
                        str(path.relative_to(local_fatfs))
                    )

            require(
                FATFS_SOURCES <= compiled,
                f"Missing local sources: {FATFS_SOURCES - compiled}"
            )

            elf = build / "sd03_integration.elf"
            image = build / "sd03_integration.bin"

            require(
                elf.is_file() and image.is_file()
                and elf.stat().st_size > 0
                and image.stat().st_size > 0,
                "Missing integration binaries"
            )

            symbols = {
                line.split()[-1]
                for line in capture([
                    nm, "--defined-only", str(elf)
                ]).splitlines()
                if line.split()
            }

            require(
                SYMBOLS <= symbols,
                f"Missing symbols: {SYMBOLS - symbols}"
            )

            print("LOCAL_FATFS_SELECTED_OK")
            print("LINK_CONTRACT_OK")
            print(f"BUILD_PROFILE_{profile}_OK", flush=True)

    finally:
        validate_idf(idf)

    print("BUILD_PROFILES_PASSED=2/2")
    print("PATCH_SD_03_INTEGRATION_OK")


def main():
    parser = argparse.ArgumentParser(description=__doc__)

    parser.add_argument("--cc", default="gcc")

    parser.add_argument(
        "--source-root",
        type=Path,
        default=TOOLS.parent,
    )

    parser.add_argument(
        "--integration",
        action="store_true",
        help="Also compile both ESP32-P4 integration profiles"
    )

    parser.add_argument(
        "--idf-path",
        default=os.environ.get("IDF_PATH")
    )

    args = parser.parse_args()
    source = args.source_root.resolve()

    require(
        (source / "components/fatfs/vfs/vfs_fat_sdmmc.c").is_file(),
        "FatFs source tree not found"
    )

    with tempfile.TemporaryDirectory(
        prefix="esp32emu-fatfs-regression-"
    ) as directory:
        work = Path(directory)

        native_tests(source, work, args.cc)

        if args.integration:
            integration_tests(source, work, args.idf_path)

    print("PATCH_SD_03_REGRESSION_OK")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, subprocess.SubprocessError) as err:
        print(f"ERROR: {err}", file=sys.stderr)
        sys.exit(1)
