from pathlib import Path
import sys

root = Path(__file__).resolve().parent
src = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "build/esp-idf/main/ulp_watchdog/ulp_watchdog.bin"
dst = Path(sys.argv[2]) if len(sys.argv) > 2 else root.parent.parent / "src/esp32/esp32p4/ulp_safety_bin.h"

data = src.read_bytes()
last = max(i for i, b in enumerate(data) if b)
data = data[: last + 1]

with dst.open("w", encoding="ascii", newline="\n") as f:
    f.write("// Generated from tools/ulp_safety/ulp_safety.c. Do not edit.\n")
    f.write("#pragma once\n\n")
    f.write("#include <stdint.h>\n\n")
    f.write("static const uint8_t ulp_safety_bin[] = {\n")
    for i in range(0, len(data), 12):
        chunk = data[i : i + 12]
        f.write("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
    f.write("};\n")

print(f"{len(data)} bytes -> {dst}")
