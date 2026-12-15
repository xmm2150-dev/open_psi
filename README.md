# open_psi — Open-Source Stage-1 PSI Bootloader

Target: **Infineon PMB8815 / XMM2150** (Samsung GT-S5222), **ARM1176JZF-S ARMv6KZ** (`MIDR = 0x410FB767`).

> **Cross-checked: 2026-12-11.** Hardware verification status and the "needs a
> fresh hardware pass" caveat are in the "Current images" paragraph below.

Open-source replacement for both `psi_flash.bin` (OneNAND Block 0) and `psi_ram.bin` (USB Boot ROM upload). It is the **only supported Stage-1** of the suite: `openIFWD` embeds both images and never loads a vendor PSI or a separate SDRAM Stage-2 agent.

## Build
```sh
make            # Flash PSI (Block 0) -> build/open_psi_packed.bin
make ram        # USB RAM PSI         -> build/open_psi_ram.bin
make ARMV5=1    # ARMv5TEJ fallback
make dis        # disassemble the flash image
make dis-ram    # disassemble the RAM image
make clean
```

- Toolchain flags: `-mcpu=arm1176jzf-s -marm -march=armv6zk -mfloat-abi=soft`, freestanding, no libc, no Thumb-2.
- Forbidden: `CP15 c12` (VBAR) in these images — they keep the agent's ITCM high vectors at `0xFFFF0000` (`SCTLR.V=1`). Note the architecture/HW status: on ARM1176JZF-S VBAR **exists** and fetch via `CP15 c12,c0,0` was proven on real PMB8815 hardware in `CatFishOS` (ex-`open_os`, 2026-12-11, `VBAR_PROBE=2`; `AGENTS.md` §1/§8.8), so the ban is a per-image choice, not a missing feature. Also forbidden: `MOVW/MOVT`, `BFC/BFI/UBFX/SBFX`, `RBIT`, `MLS`, `DMB/DSB/ISB`, `SDIV/UDIV`.
- The host-side C arrays in `openIFWD/src/open_psi_*_embedded.c` are generated from `build/*.bin` by `python3 gen_embedded.py` (run it after rebuilding if you change the PSI).

## Sources & footprint
- `start.S` / `main.c` — flash variant: BSR header, PIC relocation, bring-up, `OIMG`/SLB load and jump.
- `start_ram.S` / `main_ram.c` — USB RAM variant: bring-up, DWC2 USB (`0xE2200000`) enumeration, `RESP`/`PONG` beacon, command dispatch.
- `board.c` / `board.h` — clocks, SDRAM controller, EBU/OneNAND `SYS_CFG1`, TCM/SCTLR, high vectors.
- `onenand_read.c` — register accessors, `read_ids`, `read_page[_raw]`. **The only OneNAND code linked into the flash image.**
- `onenand_write.c` — `init`, unlock, erase, program, self-test/ECC-test, test buffers. Linked into the RAM image only.
- `usb.c` / `usb.h` — DWC2 device stack (EP0/EP `0x02`/EP `0x83`).
- `ofls4.c` — OFLS v4 command server (flashing + dumps + jobs in one handler; the old `ofls.c`/`dump.c` split and the unpublished v3 draft are replaced — v2 remains in git history). `agent.h` — v4 wire definitions (frames, caps, statuses, commands). `main_ram.c` dispatches solely on the `OFL4` magic; anything else is dropped after an RX flush. `usb.c` public API is `usb_init/recover_cold/send/recv/poll_ep0/flush_rx` (`usb.h`); its bulk start/poll helpers (`dwc2_bulk_*_start/poll`) are **file-static** and serve the synchronous `usb_send`/`usb_recv`. `NAND_WRITE_AT` is **not** ping-ponged: `handle_write_at()` receives the whole chunk with one `usb_recv()` (per-page ping-pong was removed on purpose — splitting at non-MPS `seg_len` boundaries desynced DWC2 DMA; see the comment in `ofls4.c`).
- `crc32.c`, `saferead.S` — batched-write CRC32 and abort-tolerant word reads for MMIO scans; `oimg.h` — 64-byte OIMG header definition.

Current images: `open_psi_packed.bin` (512-byte BSR header + payload) and `open_psi_ram.bin` (OFLS v4). **Verification date/status:** the `open_psi_packed.bin` Block-0 boot and the `open_psi_ram.bin` Boot ROM `0x30` upload (warm/cold DWC2 enumeration, reads/dumps, `OTP_READ`, `ram-boot` including a 1.5 MB payload) were **hardware-verified on GT-S5222 on 2026-12-02**; the destructive `flasher-erase` / `flasher-write --verify` cycle is **not re-confirmed**. **2026-12-11:** after later changes (dev `icu_probe` command `0x1D`, `MMIO_WRITE` `0x1C`, etc.) `build/*.bin` were **rebuilt** — they need a fresh hardware pass before being flashed to Block 0 (`AGENTS.md` §8.10(a)). Exact sizes/hashes are not duplicated here; see `build/*.bin` after building. The flash image contains no path that can program or erase the NAND.

## RAM variant: unified Stage-1 + Stage-2
`open_psi_ram.bin` is uploaded by the Boot ROM command `0x30` to `0x00080000` and immediately acts as the complete agent (no SDRAM Stage-2 upload):

1. Initializes clocks, SDRAM, EBU and the DWC2 USB controller (`0xE2200000`).
2. Sends a 16-byte readiness beacon on Bulk IN (`EP 0x83`): `'RESP'`, status `0`, protocol version `4`, `'PONG'`.
3. Serves **OFLS v4** commands `0x01..0x1B` (HELLO negotiation, flash ID, sliced erase & jobs, page read/write, raw/spare variants, batched `0x0A..0x0D` up to 64 pages, `RAM_WRITE` `0x0E`, `RAM_EXEC` `0x0F`, streaming `NAND_READ_AT`/`NAND_WRITE_AT`, `VERIFY_PAGES`, sparse writes, `GET_STATS`).
4. Serves the dump commands merged into OFLS v4: `MEM_READ` (abort-tolerant), `MEM_WRITE` (SDRAM/SYSRAM only, CRC-before-copy), `NAND_READ_AT`, `OTP_READ`. There is no separate RDMP dispatch any more. `MEM_READ` rejects zero/overlength requests and any `addr + len` that would wrap 32 bits with `OFLS4_ERR_ARG`, before performing MMIO reads.
5. `RAM_WRITE` (chunked, <=131072 B/request) copies CRC-verified host data to SDRAM `0x60000000..0x63FFFFFF`; `RAM_EXEC` soft-disconnects USB and branches to the entry address (`0x6000_0000..0x63FF_FFFF` or SYSRAM `0x00080000..0x000BFFFF`).
6. DEV `ICU_PROBE` (`0x1D`, requires `OFLS4_FLAG_CONFIRM`) keeps the wire sub-ops START/STOP/RESET unchanged. START saves the IRQ high-vector instruction and following literal, ICU priorities 1..127, all four mask words, threshold, global enable and incoming `CPSR.I`. STOP restores that complete context and the saved `CPSR.I`; with no active probe it is a no-op. START first performs this restore when already active, then takes a fresh snapshot of the restored baseline and resets the counters, making repeated START/STOP cycles non-destructive.

Wire details: `openIFWD/Documentation/protocol.txt`; host side: `openIFWD/src/flasher.c` (`flasher_start_stage1`).

**`build/*.bin` are not versioned** (`build/` is in this repo's `.gitignore`), but they are required inputs for `gen_embedded.py` (it re-generates `openIFWD/src/open_psi_*_embedded.c`): run `make` (or `make ram`) first, then `python3 gen_embedded.py`. A `--check` mode (compare size/SHA-256/XOR-8 of the embedded arrays against `build/*.bin` without rewriting, target `make check`) is being added by the psi-usb work item; until it lands, verify the arrays manually (`AGENTS.md` §7 item 7).

## Layout & Boot Flow
- **BSR Header (512 B):** `'liHU'` (`+0x04`), flags `0xFFFFD003` (`+0x08`), type `1` (`+0x0C`), payload length (`+0x10`), RSA slots `+0x14..+0x2C` = `0xFFFFFFFF` (unsigned), verbatim `'FAI '` OneNAND boot-Rom table (`+0x50..+0xF8`), `+0x30 = 0x00080000`, `+0x34 = 0xFFF7FFFF`, `+0x38 = 0x00090200`, `+0x3C = 'CJKT'`, `+0x1FC` XOR-32 of the first 127 words.
- **PIC Relocation:** OneNAND boot makes the Boot ROM load Block 0 at `0x00090000` and jump to `0x00090200`; `reset_handler` copies the whole image down to `0x00080000` and continues there. USB `0x30` boot already loads it at `0x00080000` and branches to `+0x000`.
- **Hardware Bring-Up:** passworded `SCU+0x24/0x28` init, banked stacks, TCM + `SCTLR`, SDRAM controller (`0xE49010A0` + `SCU+0x44`), EBU (`0xE8000000`) + OneNAND `SYS_CFG1 = 0xC6F2`, timer (`0xE4500000`), high vectors (`0xFFFF0000`).
- **Flash-variant Stage-2 hand-off:** reads OneNAND Block 2 Page 0; if it holds an `OIMG` header (valid magic/version, CRC32 over payload, SDRAM load/entry range checked) the payload is streamed to `load_addr` and `entry_addr` is called; otherwise the stock SLB is loaded from Block 2 Page 2 (139 pages -> `0x60000000`, entry `0x60000400`).