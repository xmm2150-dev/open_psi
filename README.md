# open_psi — Open-Source Stage-1 PSI Bootloader

Target: **Infineon PMB8815 / XMM2150** (Samsung GT-S5222), **ARM1176JZF-S ARMv6KZ** (`MIDR = 0x410FB767`).
Hardware-verified open-source replacements for both `psi_flash.bin` (OneNAND Block 0) and `psi_ram.bin` (USB Boot ROM).

## Build
```sh
make            # Flash PSI (Block 0) -> build/open_psi_packed.bin
make ram        # USB RAM PSI         -> build/open_psi_ram.bin
make ARMV5=1    # ARMv5TEJ fallback
make clean
```

- Toolchain flags: `-mcpu=arm1176jzf-s -marm -march=armv6zk -mfloat-abi=soft`, freestanding, no libc, no Thumb-2.
- Forbidden: `CP15 c12` (VBAR), `MOVW/MOVT`, `BFC/BFI/UBFX/SBFX`, `RBIT`, `MLS`, `DMB/DSB/ISB`, `SDIV/UDIV`.

## Sources & footprint
- `onenand_read.c` — register accessors, `read_ids`, `read_page[_raw]`. **The only OneNAND code linked into the flash image.**
- `onenand_write.c` — `init`, unlock, erase, program, self-test/ECC-test, test buffers. Not linked into `psi_flash`; reserved for the RAM agent.
- `main.c` / `start.S` — flash variant (bring-up + SLB load + jump), `main_ram.c` / `start_ram.S` — USB RAM variant.
- Current sizes: `open_psi_packed.bin` **2 496 B** (512 B BSR + 1 984 B code, `.bss` 8 B), `open_psi_ram.bin` **17 676 B**. The flash image contains no path that can program or erase the NAND.

## Layout & Boot Flow
- **BSR Header (512 B):** `'liHU'`, `'CJKT'`, verbatim `'FAI '` table (`+0x50..+0xF8`), `+0x30 = 0x00080000`, `+0x34 = 0xFFF7FFFF`, `+0x38 = 0x00090200`, `+0x1FC` XOR-32.
- **PIC Relocation:** Relocates from Boot ROM OneNAND load address `0x00090000` down to `0x00080000` (also works directly when loaded at `0x00080000` via USB `0x30`).
- **Hardware Bring-Up:** Passworded `SCU+0x24/0x28` init, banked stacks, TCM + `SCTLR`, SDRAM controller (`0xE49010A0` + `SCU+0x44`), EBU (`0xE8000000`) + OneNAND `SYS_CFG1 = 0xC6F2`, timer (`0xE4500000`), high vectors (`0xFFFF0000`).
- **Stage-2 SLB Load:** Reads 139 pages from OneNAND Block 2, Page 2 into SDRAM `0x60000000` and jumps to `0x60000400`.
