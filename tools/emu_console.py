#!/usr/bin/env python3
"""Talk to the emulator's serial console (see components/emu/include/emu/console.h).

  emu_console.py PORT log SECONDS          print the log for a while
  emu_console.py PORT screenshot OUT.png   save the machine's screen
  emu_console.py PORT lcd OUT.png          save the whole LCD (setup screen too)
  emu_console.py PORT send "r" ...         send console commands (after a "u", the
                                           next once the machine has typed: its answer)
  emu_console.py PORT info                 print the machine state
  emu_console.py PORT reset                hard-reset the board, then log 10 s
  emu_console.py PORT profile ELF [N [TOP [CORE]]]  where a core spends its time
                                           (CORE 1, the emulation, by default; 0 the
                                           presenter, WiFi, ...): N samples at 20 kHz
                                           (default 8000, up to 32000), the TOP
                                           functions (default 25), by the build's ELF
                                           and the chip's ROM (its toolchain's nm; the
                                           Tab5's ROM by rom/esp32p4_rev100_rom.txt)
"""
import base64
import bisect
import collections
import glob
import os
import re
import struct
import subprocess
import sys
import time
import zlib

import serial


BASE64_LINE = re.compile(rb"(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{4}|[A-Za-z0-9+/]{3}=|[A-Za-z0-9+/]{2}==)")


def is_native_usb(name):
    # Waveshare's WCH USB-UART bridge also enumerates as ttyACM.
    if "1a86_usb_single_serial" in name.lower():
        return False
    return "usbmodem" in name or os.path.basename(os.path.realpath(name)).startswith("ttyACM")


def open_port(name):
    port = serial.Serial()
    port.port = name
    port.timeout = 0.2
    if is_native_usb(name):
        # USB-Serial-JTAG resets the chip when RTS=1 and DTR=0. The OS raises
        # both on open and pyserial then applies DTR before RTS, so keep DTR
        # high to avoid passing through the reset state.
        port.baudrate = 115200
        port.dtr = True
        port.rts = False
    else:
        # USB-to-UART (console moved there for the speaker, 921600 baud).
        # DTR/RTS both asserted holds some bridges (WCH) in reset; leave them
        # low. Opening still pulses reset — callers that need a live machine
        # should wait a few seconds after open (or use log/reset).
        port.baudrate = 921600
        port.dtr = False
        port.rts = False
    port.open()
    # After the chip resets, its port comes back with the tty's echo on: what
    # the chip had queued is echoed into its input until open() sets it raw,
    # with no newline ("ESP-ROM:esp32p4-"), and the first command would be
    # glued to it. A newline makes that a line of its own, which the console
    # drops (console.c, command_line()).
    port.write(b"\n")
    return port


def log(port, seconds):
    end = time.time() + seconds
    while time.time() < end:
        data = port.read(4096)
        if data:
            sys.stdout.write(data.decode(errors="replace"))
            sys.stdout.flush()


def wait_typed(port, command):
    """After a u: its answer, once the machine has typed what T gave it"""
    parts = command.split()
    end = time.time() + (float(parts[1]) if len(parts) > 1 else 60) + 5
    while time.time() < end:
        line = port.readline().decode(errors="replace").strip()
        if line in ("typed", "no typing") or line.startswith("still typing"):
            print(line)
            return


def screenshot(port, out_png, command=b"s"):
    port.reset_input_buffer()
    port.write(command + b"\n")
    # Collect everything first: the device drops data if we read too slowly
    data = bytearray()
    end = time.time() + 60
    while time.time() < end and b"EMUSCREEN END" not in data[-4096:]:
        data += port.read(65536)
        if b"EMUSCREEN ERROR" in data or b"EMUERROR" in data:
            sys.exit("device refused the screen dump")
    if b"EMUSCREEN END" not in data:
        sys.exit("timed out waiting for the screen dump")

    width = height = None
    repeat = 1
    chunks = []
    for line in bytes(data).split(b"\n"):
        line = line.strip()
        if line.startswith(b"EMUSCREEN END"):
            break
        if line.startswith(b"EMUSCREEN "):
            fields = line.split()[1:]
            width, height = int(fields[0]), int(fields[1])
            repeat = int(fields[2]) if len(fields) > 2 else 1
            chunks = []
        elif width is not None and BASE64_LINE.fullmatch(line):
            # Log lines from other tasks may land in between: skip them
            chunks.append(base64.b64decode(line))
    pixels = b"".join(chunks)
    if width is None or height is None or width <= 0 or height <= 0:
        sys.exit("missing or invalid screen dimensions")
    if len(pixels) != width * height * 2:
        sys.exit(f"screen dump incomplete: {len(pixels)} of {width * height * 2} bytes")
    write_png(width, height, pixels, out_png, repeat)


def write_png(width, height, rgb565, out_png, repeat=1):
    rgb = bytearray()
    for i in range(0, len(rgb565), 2):
        p = (rgb565[i] << 8) | rgb565[i + 1]
        r, g, b = p >> 11, (p >> 5) & 0x3F, p & 0x1F
        rgb += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
    # Rows repeated for pixels taller than wide (e.g. ST medium resolution)
    rows = [rgb[y * width * 3:(y + 1) * width * 3] for y in range(height)]
    rows = [r for row in rows for r in [row] * repeat]

    # The PNG written here (macOS's sips made it once: the Linux PC has none)
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    raw = b"".join(b"\x00" + bytes(r) for r in rows)
    with open(out_png, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, len(rows), 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(bytes(raw), 6)))
        f.write(chunk(b"IEND", b""))
    print(f"{width}x{height} -> {out_png}")


def find_nm(elf):
    """The ESP-IDF toolchain's nm for the ELF's CPU (on PATH, or under ~/.espressif):
    Xtensa for the ESP32-S3 (MaTouch), RISC-V for the ESP32-P4 (Tab5)"""
    with open(elf, "rb") as f:
        machine = int.from_bytes(f.read(20)[18:20], "little")
    if machine == 243:      # EM_RISCV
        name, pattern = "riscv32-esp-elf-nm", "tools/riscv32-esp-elf/*/riscv32-esp-elf/bin/riscv32-esp-elf-nm"
    else:
        name, pattern = "xtensa-esp32s3-elf-nm", "tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm"
    for d in os.environ.get("PATH", "").split(os.pathsep):
        p = os.path.join(d, name)
        if os.access(p, os.X_OK):
            return p
    tools = os.environ.get("IDF_TOOLS_PATH", os.path.expanduser("~/.espressif"))
    found = sorted(glob.glob(os.path.join(tools, pattern)), key=os.path.getmtime)   # newest last
    if not found:
        sys.exit(f"no {name}: run with the ESP-IDF environment")
    return found[-1]


def rom_elf(elf):
    """The ROM's ELF for the build's chip (RISC-V: the P4, Xtensa: the S3), if installed"""
    with open(elf, "rb") as f:
        machine = int.from_bytes(f.read(20)[18:20], "little")
    chip = {243: "esp32p4", 94: "esp32s3"}.get(machine)
    tools = os.environ.get("IDF_TOOLS_PATH", os.path.expanduser("~/.espressif"))
    found = sorted(glob.glob(os.path.join(tools, "tools", "esp-rom-elfs", "*", "%s_rev0_rom.elf" % chip)))
    return found[-1] if chip and found else None


# The Tab5's P4 (v1.0) has a ROM of its own, not the rev0 image above: its
# functions from its jump table (rom_map.py, rom/esp32p4_rev100_rom.txt)
P4_ROM_MAP = os.path.join(os.path.dirname(os.path.abspath(__file__)), "rom", "esp32p4_rev100_rom.txt")


def rom_syms(elf):
    """The ROM's functions as (start, size, name): the P4's from P4_ROM_MAP, else the ROM's ELF"""
    with open(elf, "rb") as f:
        machine = int.from_bytes(f.read(20)[18:20], "little")
    if machine == 243 and os.path.exists(P4_ROM_MAP):
        starts = []
        for line in open(P4_ROM_MAP):
            addr, name = line.split()
            starts.append((int(addr, 16), name))
        return [(a, (starts[i + 1][0] if i + 1 < len(starts) else a + 0x1000) - a, name)
                for i, (a, name) in enumerate(starts)]
    path = rom_elf(elf)
    return elf_syms(elf, path) if path else []


def elf_syms(elf, path):
    """An ELF's functions as (start, size, name)"""
    syms = []
    out = subprocess.run([find_nm(elf), "-S", "--defined-only", path], capture_output=True, text=True).stdout
    for line in out.splitlines():
        f = line.split()
        if len(f) == 4 and f[2].lower() in "tw":
            syms.append((int(f[0], 16), int(f[1], 16), f[3]))
    return syms


def profile(port, elf, samples, top, core=1):
    syms = elf_syms(elf, elf) + rom_syms(elf)
    syms.sort()
    starts = [s[0] for s in syms]
    port.reset_input_buffer()
    port.write(b"p %d %d\n" % (samples, core))
    pcs = []
    end = time.time() + samples / 20000 + 15
    while time.time() < end:
        line = port.readline()
        if line.startswith(b"EMUPROF END"):
            break
        if line.startswith(b"EMUPROF"):
            for x in line.split()[1:]:
                try:
                    pcs.append(int(x, 16))
                except ValueError:
                    pass
    if not pcs:
        sys.exit("no samples")
    count = collections.Counter()
    for pc in pcs:
        i = bisect.bisect_right(starts, pc) - 1
        if i >= 0 and pc < syms[i][0] + max(syms[i][1], 1):
            count[(syms[i][2], syms[i][0])] += 1
        else:
            count[("?%08x" % (pc & ~0xFFF), None)] += 1
    names = collections.Counter(s[2] for s in syms)
    addr2line = find_nm(elf)[:-2] + "addr2line"
    print("%d samples, core %d" % (len(pcs), core))
    for (name, start), n in count.most_common(top):
        if start is not None and names[name] > 1:     # a static name in several files: which one
            out = subprocess.run([addr2line, "-e", elf, "0x%x" % start], capture_output=True, text=True).stdout
            name += " (%s)" % os.path.basename(out.split(":")[0]) if out and not out.startswith("??") else ""
        print("%5.1f%%  %s" % (100.0 * n / len(pcs), name))


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    port = open_port(sys.argv[1])
    cmd = sys.argv[2]
    if cmd == "log":
        log(port, float(sys.argv[3]) if len(sys.argv) > 3 else 10)
    elif cmd == "screenshot":
        screenshot(port, sys.argv[3] if len(sys.argv) > 3 else "screen.png")
    elif cmd == "lcd":
        screenshot(port, sys.argv[3] if len(sys.argv) > 3 else "lcd.png", b"L")
    elif cmd == "send":
        for c in sys.argv[3:]:
            port.write(c.encode() + b"\n")
            if c == "u" or c.startswith("u "):
                wait_typed(port, c)
            else:
                time.sleep(0.1)
    elif cmd == "info":
        port.reset_input_buffer()
        port.write(b"i\n")
        end = time.time() + 2
        while time.time() < end:
            line = port.readline()
            if line.startswith(b"EMUINFO"):
                print(line.decode().strip())
                break
    elif cmd == "profile":
        profile(port, sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 8000,
                int(sys.argv[5]) if len(sys.argv) > 5 else 25, int(sys.argv[6]) if len(sys.argv) > 6 else 1)
    elif cmd == "reset":
        if is_native_usb(sys.argv[1]):
            port.dtr = False
            port.rts = True
            time.sleep(0.1)
            port.rts = False
            port.dtr = True
        else:
            port.dtr = True     # IO0 high: boot normally
            port.rts = False    # EN low: reset
            time.sleep(0.1)
            port.rts = True
        log(port, 10)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
