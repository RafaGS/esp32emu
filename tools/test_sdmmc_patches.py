#!/usr/bin/env python3
"""Regression tests for the ESP-IDF 5.5.6 SDMMC error patches."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / "patches/esp-idf/5.5.6"
HARNESS_DIR = ROOT / "tools/sdmmc_patch_harness"

IDF_COMMIT = "880a203ae603d08a94d06aa01e0d6761958e5e9e"

F1 = "components/esp_driver_sdmmc/src/sdmmc_transaction.c"
F2 = "components/sdmmc/sdmmc_cmd.c"

OLD = {
    F1: "ec2bb8cee7f138a43b81501372deb20a5c349088",
    F2: "a36029306c979a510a94840109d010041de17855",
}

PATCHED = {
    F1: "0b09c0398a968e7b8ae609ce7c132816f09ac9a2",
    F2: "65c12807754a2ff91e4b1d8ba2fbb229b524e9f3",
}

PATCHES = {
    "0001-sdmmc-preserve-transaction-error.patch":
        "309707cf9dd815e450588d4721fea7ac8ed6655cecfad98eb0c625bf982cd8e1",
    "0002-sdmmc-preserve-write-error.patch":
        "f50545d0f5a9c1e687e88a787eab27707154b26edb3b3e0d13c0aef184389176",
}

HARNESS_HASHES = {
    "extract_functions.py":
        "baf071c1434e7fa2fc7076273211de3794bee1cc9b2895dd442eeb0888a12958",
    "harness.c":
        "be2496080933e52e684252be7637d28486a19e20ef57cd2807467513d2aaa9f4",
}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def run(*args, cwd=None, capture=False, env=None):
    cmd = [str(arg) for arg in args]

    result = subprocess.run(
        cmd,
        cwd=cwd,
        check=True,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        env=env,
    )

    return result.stdout.strip() if capture else None


def git(root, *args, capture=False):
    return run("git", "-C", root, *args, capture=capture)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_hashes(root, expected):
    for name, digest in expected.items():
        path = root / name
        require(path.is_file(), f"Missing file: {path}")
        require(
            sha256(path) == digest,
            f"SHA256 mismatch: {path}",
        )


def check_blobs(root, expected):
    for name, digest in expected.items():
        actual = git(
            root, "hash-object", root / name, capture=True
        )

        require(
            actual == digest,
            f"Git blob mismatch: {name}: {actual}",
        )


def check_idf(idf):
    require(
        git(idf, "rev-parse", "HEAD", capture=True) == IDF_COMMIT,
        "Unsupported ESP-IDF revision",
    )

    require(
        not git(idf, "status", "--porcelain", capture=True),
        "ESP-IDF working tree is not clean",
    )

    check_blobs(idf, OLD)


def check_artifacts():
    check_hashes(PATCH_DIR, PATCHES)
    check_hashes(HARNESS_DIR, HARNESS_HASHES)

    series = (PATCH_DIR / "series").read_text().splitlines()

    require(
        series == list(PATCHES),
        "Unexpected patch series",
    )

    manifest = {}

    for line in (PATCH_DIR / "SHA256SUMS").read_text().splitlines():
        digest, name = line.split(maxsplit=1)
        name = name.strip()

        require(name not in manifest, "Duplicate manifest entry")
        manifest[name] = digest

    require(manifest == PATCHES, "Unexpected SHA256SUMS")


def copy_sources(idf, target):
    target.mkdir()

    for name in OLD:
        dst = target / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(idf / name, dst)

    git(target, "init", "-q")
    git(target, "-c", "core.autocrlf=false", "add", "--", *OLD)

    check_blobs(target, OLD)


def apply_patch(target, name, reverse=False):
    patch = PATCH_DIR / name
    options = ["--reverse"] if reverse else []

    git(target, "apply", *options, "--check", patch)
    git(target, "apply", *options, patch)


def verify_reversibility(idf, target):
    p1, p2 = PATCHES

    mixed1 = {F1: PATCHED[F1], F2: OLD[F2]}
    mixed2 = {F1: OLD[F1], F2: PATCHED[F2]}

    apply_patch(target, p1)
    check_blobs(target, mixed1)
    print("REV-01 PASS", flush=True)

    apply_patch(target, p2)
    check_blobs(target, PATCHED)
    git(target, "diff", "--check")
    print("REV-02 PASS", flush=True)

    apply_patch(target, p1, reverse=True)
    check_blobs(target, mixed2)
    print("REV-03 PASS", flush=True)

    apply_patch(target, p2, reverse=True)
    check_blobs(target, OLD)
    git(target, "diff", "--exit-code")
    print("REV-04 PASS", flush=True)

    apply_patch(target, p2)
    check_blobs(target, mixed2)
    apply_patch(target, p1)
    check_blobs(target, PATCHED)
    print("REV-05 PASS", flush=True)

    apply_patch(target, p2, reverse=True)
    check_blobs(target, mixed1)
    apply_patch(target, p1, reverse=True)
    check_blobs(target, OLD)
    git(target, "diff", "--exit-code")
    print("REV-06 PASS", flush=True)

    for name in OLD:
        require(
            (target / name).read_bytes() == (idf / name).read_bytes(),
            f"Reversal changed original bytes: {name}",
        )

    print("REV-07 PASS", flush=True)

    check_idf(idf)
    print("REV-08 PASS", flush=True)
    print("REVERSIBILITY_TESTS_PASSED=8/8", flush=True)

    for name in PATCHES:
        apply_patch(target, name)

    check_blobs(target, PATCHED)
    git(target, "diff", "--check")


def compile_harness(work, cc, mode):
    patched = int(mode == "patched")
    executable = work / mode

    run(
        cc,
        "-std=c11",
        "-O1",
        "-g3",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-function",
        "-Wno-unused-variable",
        "-fno-omit-frame-pointer",
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        f"-DPATCHED={patched}",
        f'-DSOURCE_FILE="{mode}.inc"',
        work / "harness.c",
        "-o",
        executable,
    )

    print(f"COMPILED: {mode}", flush=True)

    return executable


def execute_harness(executable, mode):
    env = os.environ.copy()

    env["ASAN_OPTIONS"] = "halt_on_error=1:abort_on_error=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"

    output = run(executable, capture=True, env=env)

    print(output, flush=True)

    lines = output.splitlines()

    if mode == "original":
        expected = [f"NEG-{n:02d}" for n in range(1, 5)]
        marker = "ORIGINAL_DEFECTS_REPRODUCED=4/4"
    else:
        expected = [
            *(f"TX-{n:02d}" for n in range(1, 13)),
            *(f"WR-{n:02d}" for n in range(1, 11)),
        ]
        marker = "PATCHED_TESTS_PASSED=22/22"

    passed = [
        line.split()[0]
        for line in lines
        if " PASS result=" in line
    ]

    require(passed == expected, f"Unexpected test results: {mode}")
    require(lines.count(marker) == 1, f"Missing marker: {marker}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)

    parser.add_argument(
        "--idf-path",
        type=Path,
        default=os.environ.get("IDF_PATH"),
        help="Clean ESP-IDF 5.5.6 checkout (default: IDF_PATH)",
    )

    parser.add_argument(
        "--cc",
        default="gcc",
        help="Native C compiler (default: gcc)",
    )

    args = parser.parse_args()

    require(args.idf_path is not None, "Specify --idf-path or IDF_PATH")

    idf = args.idf_path.resolve()

    require(idf.is_dir(), f"Invalid IDF path: {idf}")
    require(shutil.which(args.cc), f"Compiler not found: {args.cc}")

    check_idf(idf)
    check_artifacts()

    print("SOURCE_AND_ARTIFACT_IDENTITY_OK", flush=True)

    try:
        with tempfile.TemporaryDirectory(
            prefix="esp32emu-sdmmc-regression-"
        ) as directory:
            work = Path(directory)
            patched = work / "patched_sources"

            copy_sources(idf, patched)
            verify_reversibility(idf, patched)

            shutil.copyfile(
                HARNESS_DIR / "harness.c",
                work / "harness.c",
            )

            run(
                sys.executable,
                HARNESS_DIR / "extract_functions.py",
                idf,
                patched,
                work,
            )

            for mode in ("original", "patched"):
                executable = compile_harness(work, args.cc, mode)
                execute_harness(executable, mode)

    finally:
        check_idf(idf)
        check_artifacts()

    print("IDF_AND_ARTIFACTS_PRESERVED", flush=True)
    print("SDMMC_PATCH_REGRESSION_OK", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (
        RuntimeError,
        OSError,
        ValueError,
        subprocess.CalledProcessError,
    ) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        sys.exit(1)
