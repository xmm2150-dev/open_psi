#!/usr/bin/env python3
"""Generate C byte arrays in openIFWD/src/ from open_psi build binaries."""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent
OPENIFWD_SRC = ROOT.parent.parent / "openIFWD" / "src"

def emit_c(bin_path: pathlib.Path, out_path: pathlib.Path, sym: str) -> None:
    data = bin_path.read_bytes()
    xor8 = 0
    for b in data:
        xor8 ^= b
    lines = [
        f"/* Auto-generated from {bin_path.name} ({len(data)} bytes) — do not edit manually */",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        f"const uint8_t {sym}_binary[] = {{",
    ]
    for i in range(0, len(data), 12):
        chunk = ", ".join(f"0x{b:02X}" for b in data[i:i + 12])
        lines.append(f"    {chunk},")
    lines.extend([
        "};",
        f"const size_t {sym}_size = sizeof({sym}_binary);",
        f"const uint8_t {sym}_checksum = 0x{xor8:02X}U;",
        "",
    ])
    out_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {out_path} ({len(data)} bytes, xor8=0x{xor8:02X})")

def main() -> int:
    emit_c(ROOT / "build" / "open_psi_ram.bin",
           OPENIFWD_SRC / "open_psi_ram_embedded.c", "open_psi_ram")
    emit_c(ROOT / "build" / "open_psi_packed.bin",
           OPENIFWD_SRC / "open_psi_packed_embedded.c", "open_psi_packed")
    return 0

if __name__ == "__main__":
    sys.exit(main())
