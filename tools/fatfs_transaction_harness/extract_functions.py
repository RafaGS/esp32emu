#!/usr/bin/env python3
"""Extract real FatFs lifecycle code for the native fault harness."""

import hashlib
import re
import sys
from pathlib import Path


def extract_function(source, name):
    mask = re.sub(
        r'/\*[\s\S]*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda m: " " * len(m.group()),
        source,
    )

    pattern = (
        r"(?m)^(?:static\s+)?[A-Za-z_][\w \t*]*\b"
        + re.escape(name) + r"\s*\("
    )

    for match in re.finditer(pattern, mask):
        start = match.start()
        brace = mask.find("{", match.end())
        semi = mask.find(";", match.end())

        if brace < 0 or (0 <= semi < brace):
            continue

        level = 1
        pos = brace + 1

        while pos < len(mask):
            if mask[pos] == "{":
                level += 1
            elif mask[pos] == "}":
                level -= 1
                if level == 0:
                    return source[start:pos + 1] + "\n"
            pos += 1

    raise RuntimeError(f"Function not found: {name}")


def extract(source_root, output):
    root = source_root / "components/fatfs"

    def read(name):
        return (root / name).read_text()

    groups = [
        ("src/ff.c", [
            "ff_get_registered_fs",
        ]),
        ("diskio/diskio.c", [
            "ff_diskio_get_drive",
            "ff_diskio_register_checked",
            "ff_diskio_check_identity",
            "ff_diskio_unregister_checked",
        ]),
        ("diskio/diskio_sdmmc.c", [
            "ff_sdmmc_set_disk_status_check",
            "ff_diskio_register_sdmmc_checked",
            "ff_diskio_unregister_sdmmc_checked",
            "ff_diskio_get_pdrv_card",
        ]),
        ("vfs/vfs_fat.c", [
            "find_context_index_by_path",
            "find_unused_context_index",
            "vfs_fat_sizes_valid",
            "vfs_fat_numeric_drive",
            "esp_vfs_fat_check_register_cfg",
            "esp_vfs_fat_register_cfg",
            "esp_vfs_fat_register_checked",
            "esp_vfs_fat_unregister_checked",
        ]),
        ("vfs/vfs_fat_sdmmc.c", [
            "s_get_unused_context_id",
            "sd_tx_lifecycle_blocked",
        ]),
    ]

    functions = []

    for filename, names in groups:
        source = read(filename)

        for name in names:
            body = extract_function(source, name)
            functions.append(body)

            print(name, hashlib.sha256(body.encode()).hexdigest())

    source = read("vfs/vfs_fat_sdmmc.c")

    a = source.index("#define SD_RES(x)")
    b = source.index("#undef SD_STATE", a) + len("#undef SD_STATE")

    engine = source[a:b]
    functions.append(engine)

    print(
        "Native transaction engine",
        hashlib.sha256(engine.encode()).hexdigest()
    )

    (output / "functions.inc").write_text(
        "\n".join(functions) + "\n"
    )

    pub = read("vfs/esp_vfs_fat.h")
    a = pub.index(
        "typedef enum {\n    ESP_VFS_FAT_SDMMC_MOUNT_NOT_STARTED"
    )
    b = pub.index("} esp_vfs_fat_sdmmc_mount_result_t;", a)
    b += len("} esp_vfs_fat_sdmmc_mount_result_t;")

    types = [pub[a:b]]

    internal = read("vfs/vfs_fat_internal.h")
    a = internal.index("typedef struct vfs_fat_sd_ctx_t {")
    b = internal.index("} vfs_fat_sd_ctx_t;", a)
    b += len("} vfs_fat_sd_ctx_t;")

    types.append(internal[a:b])

    vfs = read("vfs/vfs_fat.c")
    a = vfs.index("typedef struct {\n    char fat_drive[8];")
    b = vfs.index("} vfs_fat_ctx_t;", a)
    b += len("} vfs_fat_ctx_t;")

    types.append(vfs[a:b])

    (output / "types.inc").write_text(
        "\n\n".join(types) + "\n"
    )

    print("FUNCTION_AND_TYPE_EXTRACTION_OK")


if __name__ == "__main__":
    extract(Path(sys.argv[1]), Path(sys.argv[2]))
