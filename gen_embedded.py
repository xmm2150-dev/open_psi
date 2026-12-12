#!/usr/bin/env python3
"""Generate (or verify) the C byte arrays in openIFWD/src/ from open_psi builds.

Usage:
    gen_embedded.py          rewrite openIFWD/src/open_psi_*_embedded.c
    gen_embedded.py --check  verify the embedded arrays match build/*.bin
                             (size, SHA-256 and XOR-8) and exit non-zero on drift

The generated arrays are the only open_psi images the host ever uploads, so a
silent drift between build/*.bin and the embedded copies is a shipping bug:
AGENTS.md section 7.7 requires them to match after every PSI rebuild.
"""
import argparse
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent
OPENIFWD_SRC = ROOT.parent.parent / "openIFWD" / "src"

IMAGES = (
    ("open_psi_ram.bin", "open_psi_ram_embedded.c", "open_psi_ram"),
    ("open_psi_packed.bin", "open_psi_packed_embedded.c", "open_psi_packed"),
)


def xor8(data: bytes) -> int:
    acc = 0
    for byte in data:
        acc ^= byte
    return acc


def build_path(name: str) -> pathlib.Path:
    path = ROOT / "build" / name
    if not path.is_file():
        sys.exit(f"error: {path} not found - run 'make -C {ROOT}' first")
    return path


def embedded_path(name: str) -> pathlib.Path:
    return OPENIFWD_SRC / name


def emit_c(bin_path: pathlib.Path, out_path: pathlib.Path, sym: str) -> None:
    data = bin_path.read_bytes()
    lines = [
        f"/* Auto-generated from {bin_path.name} ({len(data)} bytes) - do not edit manually */",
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
        f"const uint8_t {sym}_checksum = 0x{xor8(data):02X}U;",
        "",
    ])
    out_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {out_path} ({len(data)} bytes, xor8=0x{xor8(data):02X})")


_BYTES_RE = re.compile(r"0x([0-9A-Fa-f]{2})")
_SIZE_RE = re.compile(r"_size\s*=\s*(\d+)U?")
_SUM_RE = re.compile(r"_checksum\s*=\s*0x([0-9A-Fa-f]{2})U?")


def parse_embedded(path: pathlib.Path, sym: str) -> tuple[bytes, int | None, int | None]:
    """Extract the byte array plus the declared size/checksum constants."""
    try:
        text = path.read_text(encoding="utf-8")
    except FileNotFoundError:
        sys.exit(f"error: {path} not found - run gen_embedded.py first")

    start = text.find(f"{sym}_binary[] = {{")
    if start < 0:
        sys.exit(f"error: {path}: no '{sym}_binary[]' array")
    body_start = text.find("{", start)
    body_end = text.find("};", body_start)
    if body_end < 0:
        sys.exit(f"error: {path}: unterminated '{sym}_binary[]' array")
    data = bytes(int(m, 16) for m in _BYTES_RE.findall(text[body_start:body_end]))

    size_m = _SIZE_RE.search(text[body_end:])
    sum_m = _SUM_RE.search(text[body_end:])
    return (
        data,
        int(size_m.group(1)) if size_m else None,
        int(sum_m.group(1), 16) if sum_m else None,
    )


def check() -> int:
    failures = 0
    for bin_name, c_name, sym in IMAGES:
        src = build_path(bin_name).read_bytes()
        data, declared_size, declared_sum = parse_embedded(embedded_path(c_name), sym)

        want_sha = hashlib.sha256(src).hexdigest()
        got_sha = hashlib.sha256(data).hexdigest()
        want_sum = xor8(src)
        problems = []

        if data != src:
            problems.append(f"bytes differ (embedded {len(data)} B vs build {len(src)} B)")
        if declared_size is not None and declared_size != len(src):
            problems.append(f"declared size {declared_size} != {len(src)}")
        if declared_sum is not None and declared_sum != want_sum:
            problems.append(f"declared xor8 0x{declared_sum:02X} != 0x{want_sum:02X}")

        if problems:
            failures += 1
            print(f"[FAIL] {c_name}: " + "; ".join(problems))
        else:
            print(
                f"[ OK ] {c_name}: {len(src)} B sha256={want_sha[:16]} xor8=0x{want_sum:02X}"
            )

    if failures:
        print(
            f"\n{failures} embedded image(s) out of date - "
            f"run 'python3 {ROOT / 'gen_embedded.py'}' and rebuild."
        )
        return 1
    print("\nEmbedded open_psi images match build/*.bin.")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--check",
        action="store_true",
        help="verify embedded arrays against build/*.bin instead of writing them",
    )
    args = parser.parse_args()

    if args.check:
        return check()

    OPENIFWD_SRC.mkdir(parents=True, exist_ok=True)
    for bin_name, c_name, sym in IMAGES:
        emit_c(build_path(bin_name), embedded_path(c_name), sym)
    return 0


if __name__ == "__main__":
    sys.exit(main())
