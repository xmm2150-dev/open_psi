#!/bin/sh
# ISA discipline check for an open_psi ELF (ARM1176JZF-S / ARMv6KZ).
#
# Fails if the image contains an instruction the core cannot execute:
#   * any 16-bit Thumb encoding (the build is -marm),
#   * ARMv6T2 / ARMv7 / v6K-only-in-16-bit mnemonics that -march=armv6zk must
#     never emit,
#   * any "<UNDEFINED>" line - the disassembler must decode the whole image,
#     otherwise the ISA proof is worthless (this is what the discarded
#     .ARM.attributes used to hide for the flash image).
#
# Allowed and expected ARMv6/ARMv5 extras: uxth/uxtb/sxtb/sxth/uxtab/..., clz,
# pkhtb/pkhbt, ssat/usat, ldrex/strex, wfi/wfe, rev/rev16/revsh.
#
# Usage: check_isa.sh <elf>
set -eu

if [ $# -ne 1 ]; then
    echo "usage: $0 <elf>" >&2
    exit 2
fi

ELF="$1"
if [ ! -f "$ELF" ]; then
    echo "error: $ELF not found" >&2
    exit 2
fi

DIS=$(arm-none-eabi-objdump -d "$ELF")

# 1. Every instruction line must be 32-bit (8 hex digits of encoding).
THUMB=$(printf '%s\n' "$DIS" | grep -cE '^\s*[0-9a-f]+:\s+[0-9a-f]{4}\s' || true)
if [ "$THUMB" -ne 0 ]; then
    echo "FAIL: $ELF contains $THUMB 16-bit (Thumb) instruction(s)" >&2
    printf '%s\n' "$DIS" | grep -E '^\s*[0-9a-f]+:\s+[0-9a-f]{4}\s' | head -5 >&2
    exit 1
fi

# 2. Forbidden mnemonics (word-anchored, so "bfc" inside an address/comment
#    cannot trigger a false hit: only the mnemonic field is matched).
FORBIDDEN='movw|movt|bfc|bfi|ubfx|sbfx|rbit|mls|dmb|dsb|isb|sdiv|udiv|ldrexb|strexb|ldrexh|strexh'
BAD=$(printf '%s\n' "$DIS" | awk '
    /^[[:space:]]*[0-9a-f]+:/ {
        # $2 is the 32-bit encoding, $3 is the mnemonic for -marm output
        mnem = $3
        sub(/[.,].*$/, "", mnem)
        print tolower(mnem)
    }' | grep -cE "^($FORBIDDEN)$" || true)
if [ "$BAD" -ne 0 ]; then
    echo "FAIL: $ELF contains $BAD forbidden ARMv6T2/ARMv7 instruction(s)" >&2
    printf '%s\n' "$DIS" | grep -iE "^[[:space:]]*[0-9a-f]+:\s+[0-9a-f]{8}\s+($FORBIDDEN)\b" | head -5 >&2
    exit 1
fi

# 3. The disassembly must not contain undecoded instructions.
UNDEF=$(printf '%s\n' "$DIS" | grep -c 'UNDEFINED' || true)
if [ "$UNDEF" -ne 0 ]; then
    echo "FAIL: $ELF has $UNDEF undecodable instruction(s) (check .ARM.attributes)" >&2
    printf '%s\n' "$DIS" | grep 'UNDEFINED' | head -5 >&2
    exit 1
fi

# 4. Sanity: the image must actually contain instructions.
COUNT=$(printf '%s\n' "$DIS" | grep -cE '^\s*[0-9a-f]+:\s+[0-9a-f]{8}\s' || true)
if [ "$COUNT" -lt 1 ]; then
    echo "FAIL: $ELF disassembled to $COUNT instructions - wrong file?" >&2
    exit 1
fi

echo "[isa] $(basename "$ELF"): $COUNT ARM instructions, 0 Thumb, 0 forbidden, 0 undecoded"
