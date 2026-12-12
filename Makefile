CROSS_COMPILE ?= arm-none-eabi-
CC      := $(CROSS_COMPILE)gcc
AS      := $(CROSS_COMPILE)as
LD      := $(CROSS_COMPILE)ld
OBJCOPY := $(CROSS_COMPILE)objcopy
OBJDUMP := $(CROSS_COMPILE)objdump

# Core: ARM1176JZF-S ARMv6KZ (r0p7, MIDR=0x410FB767) - hardware confirmed.
# Build for the real core: ARM (not Thumb), soft-float (VFP opt-in).
#   Default : -mcpu=arm1176jzf-s -marm -march=armv6zk -mfloat-abi=soft
#   Fallback: make ARMV5=1 -> -mcpu=arm926ej-s -march=armv5tej
ifeq ($(ARMV5),1)
ARCH_FLAGS := -mcpu=arm926ej-s -march=armv5tej
else
ARCH_FLAGS := -mcpu=arm1176jzf-s -march=armv6zk
endif
CPUFLAGS  := $(ARCH_FLAGS) -marm -mfloat-abi=soft
CFLAGS    := $(CPUFLAGS) -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -ffunction-sections -fdata-sections -Isrc -MMD -MP
ASFLAGS   := $(CPUFLAGS) -MMD -MP
# The image is a single RWX SRAM segment by design (it executes and stores
# writable data in SYSRAM), so silence the generic binutils RWX warning.
LDFLAGS_FLASH := -T linker.ld -nostdlib --gc-sections --no-warn-rwx-segments
LDFLAGS_RAM   := -T linker_ram.ld -nostdlib --gc-sections --no-warn-rwx-segments

BUILD_DIR := build

FLASH_OBJS := $(BUILD_DIR)/start.o $(BUILD_DIR)/exc_stubs.o $(BUILD_DIR)/board.o $(BUILD_DIR)/main.o $(BUILD_DIR)/onenand_read.o $(BUILD_DIR)/crc32.o
RAM_OBJS   := $(BUILD_DIR)/start_ram.o $(BUILD_DIR)/exc_stubs.o $(BUILD_DIR)/board_ram.o $(BUILD_DIR)/main_ram.o $(BUILD_DIR)/usb.o \
              $(BUILD_DIR)/ofls4.o $(BUILD_DIR)/onenand_read.o $(BUILD_DIR)/onenand_write.o \
              $(BUILD_DIR)/crc32.o $(BUILD_DIR)/saferead.o $(BUILD_DIR)/icu_probe.o \
              $(BUILD_DIR)/icu_probe_asm.o

all: $(BUILD_DIR)/open_psi.bin $(BUILD_DIR)/open_psi_packed.bin $(BUILD_DIR)/open_psi_ram.bin

# NOTE: $(BUILD_DIR)/open_psi.bin is an INTERMEDIATE (raw payload, no BSR
# header: payload_len at +0x10 is 0 and the XOR-32 at +0x1FC is 0). It must
# never be flashed to Block 0 - the Boot ROM would reject it. Flash
# $(BUILD_DIR)/open_psi_packed.bin (512-byte liHU header + payload) instead.
# The host embeds exactly that packed image (openIFWD/src/*_embedded.c).

ram: $(BUILD_DIR)/open_psi_ram.bin

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.S | $(BUILD_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/board_ram.o: src/board.c src/board.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DPSI_RAM -c $< -o $@

$(BUILD_DIR)/open_psi.elf: $(FLASH_OBJS) linker.ld
	$(LD) $(LDFLAGS_FLASH) $(FLASH_OBJS) -o $@

$(BUILD_DIR)/open_psi.bin: $(BUILD_DIR)/open_psi.elf
	$(OBJCOPY) -O binary $< $@

$(BUILD_DIR)/open_psi_packed.bin: $(BUILD_DIR)/open_psi.bin pack_bsr.py
	python3 pack_bsr.py $< $@

$(BUILD_DIR)/open_psi_ram.elf: $(RAM_OBJS) linker_ram.ld
	$(LD) $(LDFLAGS_RAM) $(RAM_OBJS) -o $@

$(BUILD_DIR)/open_psi_ram.bin: $(BUILD_DIR)/open_psi_ram.elf
	$(OBJCOPY) -O binary $< $@

dis: $(BUILD_DIR)/open_psi.elf
	$(OBJDUMP) -d $<

dis-ram: $(BUILD_DIR)/open_psi_ram.elf
	$(OBJDUMP) -d $<

# ---------------------------------------------------------------------------
# `make check` - verification gate (AGENTS.md section 7)
#
# 1. ISA discipline: the build must be pure 32-bit ARM for ARMv6KZ. ARMv6T2 /
#    ARMv7 mnemonics (movw/movt, bfc/bfi, ubfx/sbfx, rbit, mls, dmb/dsb/isb,
#    sdiv/udiv) and any 16-bit Thumb encoding are forbidden - the core does not
#    implement them and they would fault at runtime.
#    Both ELFs keep .ARM.attributes now, so objdump decodes every instruction
#    (the old flash linker script discarded the attributes and printed
#    "<UNDEFINED>" for valid ARMv6 code, hiding real violations).
# 2. Embedded host blobs: openIFWD/src/open_psi_*_embedded.c must be byte-equal
#    to build/*.bin (AGENTS.md 7.7).
# ---------------------------------------------------------------------------
ISA_CHECK := tools/check_isa.sh

check: all
	@sh $(ISA_CHECK) $(BUILD_DIR)/open_psi.elf
	@sh $(ISA_CHECK) $(BUILD_DIR)/open_psi_ram.elf
	@python3 gen_embedded.py --check || { \
	    echo "ERROR: embedded images are stale; run python3 gen_embedded.py" >&2; \
	    exit 1; }
	@echo "[check] ISA discipline and embedded images OK"

clean:
	rm -rf $(BUILD_DIR)

DEPS := $(wildcard $(BUILD_DIR)/*.d)
-include $(DEPS)

.PHONY: all ram clean dis dis-ram check
