#!/usr/bin/env python3
import struct, sys

inp, outp = sys.argv[1], sys.argv[2]
d = bytearray(open(inp, 'rb').read())
assert len(d) >= 512, "need 512-byte header"
assert d[4:8] == b'liHU', "liHU missing"
assert d[60:64] == b'CJKT', "CJKT missing"
assert d[0x50:0x54] == b'FAI ', "FAI table missing"
assert struct.unpack_from('<I', d, 0x30)[0] == 0x00080000, "+0x30 load != 0x00080000"
assert struct.unpack_from('<I', d, 0x34)[0] == 0xFFF7FFFF, "+0x34 != ~0x00080000"
assert struct.unpack_from('<I', d, 0x38)[0] == 0x00090200, "+0x38 entry != 0x00090200"

payload_len = len(d) - 512
assert payload_len <= 0x8000, "payload > 0x8000 exceeds Boot ROM 0x90000 load limit"

hdr = bytearray(d[:512])
hdr[0x1FC:0x200] = b'\x00\x00\x00\x00'
struct.pack_into('<I', hdr, 0x10, payload_len)
if struct.unpack_from('<I', hdr, 0xC)[0] in (0, 0xFFFFFFFF):
    struct.pack_into('<I', hdr, 0xC, 1)

x = 0
for i in range(0, 0x1FC, 4):
    x ^= struct.unpack_from('<I', hdr, i)[0]
struct.pack_into('<I', hdr, 0x1FC, x)

out = hdr + d[512:]
open(outp, 'wb').write(out)
print("XOR32=0x%08X payload=%d total=%d" % (x, payload_len, len(out)))
