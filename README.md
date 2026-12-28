# open_psi

Open-source Stage-1 PSI bootloader and OFLS v4 USB agent for the Infineon PMB8815 / XMM2150 (Samsung GT-S5222, ARM1176JZF-S, `MIDR 0x410FB767`).

Replaces both `psi_flash.bin` (OneNAND Block 0) and `psi_ram.bin` (loaded over USB via Boot ROM command `0x30`). No separate SDRAM Stage-2 agent is used.

## Build

```sh
make            # Flash PSI -> build/open_psi_packed.bin (512 B BSR header + payload)
make ram        # USB RAM agent -> build/open_psi_ram.bin
make ARMV5=1    # ARMv5TEJ fallback
make check      # ISA check + verify openIFWD embedded arrays match build/*.bin
make dis        # disassemble flash image
make dis-ram    # disassemble RAM image
make clean
```

Flags: `-mcpu=arm1176jzf-s -marm -march=armv6zk -mfloat-abi=soft`, freestanding, no libc, no Thumb-2. Both images keep ITCM high vectors at `0xFFFF0000` (`SCTLR.V=1`).

After rebuilding, regenerate the embedded host arrays in `openIFWD/src/`:

```sh
python3 gen_embedded.py
```

`build/*.bin` are gitignored; `make check` runs `gen_embedded.py --check` to catch drift between `build/*.bin` and `openIFWD/src/open_psi_*_embedded.c`.

## Layout

- `src/start.S`, `src/main.c` — flash variant: BSR header, PIC relocation (`0x00090000 -> 0x00080000`), loads `OIMG` from Block 2 Page 0 or falls back to stock SLB (Block 2 Page 2 -> `0x60000000`)
- `src/start_ram.S`, `src/main_ram.c` — RAM variant: DWC2 init, `RESP`/`PONG` beacon on `EP 0x83`, OFLS v4 dispatch
- `src/board.{c,h}` — SCU/clocks, SDRAM controller, EBU/OneNAND `SYS_CFG1`, TCM/SCTLR, high vectors
- `src/onenand_read.c` — read-only OneNAND helpers (the only NAND code linked into the flash image; flash PSI cannot erase or write)
- `src/onenand_write.c` — init, per-block unlock, erase/verify, program (RAM image only; blocks `978..1023` guarded with `0xEE01`, except block `995` for FUS boot-flag updates)
- `src/usb.{c,h}` — DWC2 (`0xE2200000`) device stack (`EP0`, Bulk OUT `0x02`, Bulk IN `0x83`)
- `src/ofls4.c`, `src/agent.h` — OFLS v4 server (`0x01..0x1B`: HELLO, ID, erase/program, batched 64-page ops, `NAND_READ_AT`/`NAND_WRITE_AT`, `MEM_READ`/`MEM_WRITE`, `OTP_READ`, `RAM_WRITE`/`RAM_EXEC`, `VERIFY_PAGES`, `JOB_*`, `GET_STATS`) plus dev commands `0x1C` (`MMIO_WRITE`) and `0x1D` (`ICU_PROBE`)
- `src/crc32.c`, `src/saferead.S`, `src/oimg.h` — CRC32, abort-tolerant MMIO reads, `OIMG` header

Wire protocol details live in `openIFWD/Documentation/protocol.txt`.

## Notes

- Block 0 boot and USB `0x30` upload (enumeration, reads, dumps, `OTP_READ`, `ram-boot`) were tested on GT-S5222 hardware. Re-test after changing `ofls4.c` or `usb.c` before flashing Block 0.
- `NAND_WRITE_AT` receives the full chunk in one `usb_recv()` call rather than per-page ping-pong to keep DWC2 DMA aligned on MPS boundaries.
- `onenand_init()` does not call `UNLOCK_ALL`; only the target block of an erase/write is unlocked.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE).
