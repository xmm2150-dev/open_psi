# custom_psi — minimal open-source PSI stage-1 (experimental)

Target: PMB8815 / GT-S5222, **ARM1176JZF-S ARMv6KZ** `MIDR=0x410FB767`.
Written from scratch. **Not** a drop-in replacement yet; **not verified on hardware.**

Build for the **real core: ARMv6KZ** (`AGENTS.md` §1/§7):
`-mcpu=arm1176jzf-s -marm -march=armv6zk`, no Thumb-2, no libc.
Allowed: ARMv6 SIMD/bitfield ops, ARMv6K `LDREX`/`STREX`/`CLREX`/`WFI`/`WFE`.
Forbidden: `MOVW/MOVT`, `BFC/BFI/UBFX/SBFX`, `RBIT`, `MLS`, `DMB/DSB/ISB`,
`SDIV/UDIV`, `CP15 c12`. Fallback `make ARMV5=1` → `arm926ej-s/armv5tej`.
See `Makefile`.

```sh
make
python3 pack_bsr.py custom_psi.bin custom_psi_packed.bin
```

Layout: 512-byte BSR, `liHU`, `CJKT`, `+0x30=0x00080000`, `+0x34=~`, `+0x38=0x00080200`, `+0x1FC` XOR32.
load `0x00080000`, entry `0x00080200`, `SP=0x0009FFF0`. No MMU. Own minimal vector table `0xFFFF0000`. No RSA (check Boot ROM secure-boot separately!).

Minimal: read + load next stage from OneNAND + jump. `STAGE2_*` are **unverified parameters**.
OneNAND minimal driver reused from `dwdtoolsrc/ram_dumper`. Protected blocks 978..1023 not used.

**Does not** re-implement stock PSI USB-HAL (`0x83234`/`0x831E8`/`PSI_PTR_DESC`) — `ram_dumper`/open-flasher need stock PSI unless rewritten.
**Not** used by `openIFWD` for flashing; proprietary `*_psi.fls` still used there.
