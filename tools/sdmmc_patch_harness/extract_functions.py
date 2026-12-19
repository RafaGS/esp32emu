from pathlib import Path
import re
import sys
import hashlib

original = Path(sys.argv[1])
patched = Path(sys.argv[2])
out = Path(sys.argv[3])

F1 = "components/esp_driver_sdmmc/src/sdmmc_transaction.c"
F2 = "components/sdmmc/sdmmc_cmd.c"

def extract(path, name):
    text = path.read_text()

    pattern = (
        r"(?m)^(?:static\s+)?esp_err_t\s+"
        + re.escape(name)
        + r"\s*\([^;{}]*\)\s*\{"
    )

    matches = list(re.finditer(pattern, text))

    if len(matches) != 1:
        raise RuntimeError(
            f"{path}: {name}: {len(matches)} definitions"
        )

    start = matches[0].start()
    pos = matches[0].end()
    depth = 1

    # Ignore braces in comments and string literals.
    tokens = re.compile(
        r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"'
        r"|'(?:\\.|[^'\\])*'|[{}]",
        re.S
    )

    for token in tokens.finditer(text, pos):
        if token.group() == "{":
            depth += 1
        elif token.group() == "}":
            depth -= 1

            if depth == 0:
                return text[start:token.end()] + "\n"

    raise RuntimeError(f"Unterminated function: {name}")

for label, root in (
    ("original", original),
    ("patched", patched),
):
    parts = []

    for file, function in (
        (F1, "handle_event"),
        (F1, "sdmmc_host_do_transaction"),
        (F2, "sdmmc_send_cmd"),
        (F2, "sdmmc_write_sectors_dma"),
    ):
        source = extract(root / file, function)
        digest = hashlib.sha256(source.encode()).hexdigest()

        print(label, function, digest)
        parts.append(source)

    (out / f"{label}.inc").write_text("\n".join(parts))

print("FUNCTION_EXTRACTION_OK")
