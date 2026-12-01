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
CFLAGS    := $(CPUFLAGS) -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -Isrc
ASFLAGS   := $(CPUFLAGS)
LDFLAGS   := -T linker.ld -nostdlib

BUILD_DIR := build
OBJS      := $(BUILD_DIR)/start.o $(BUILD_DIR)/main.o $(BUILD_DIR)/onenand.o
TARGET    := open_psi

all: $(BUILD_DIR)/$(TARGET).bin $(BUILD_DIR)/$(TARGET)_packed.bin

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/start.o: src/start.S | $(BUILD_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/onenand.o: src/onenand.c src/onenand.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/main.o: src/main.c src/onenand.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/$(TARGET).elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

$(BUILD_DIR)/$(TARGET).bin: $(BUILD_DIR)/$(TARGET).elf
	$(OBJCOPY) -O binary $< $@

$(BUILD_DIR)/$(TARGET)_packed.bin: $(BUILD_DIR)/$(TARGET).bin pack_bsr.py
	python3 pack_bsr.py $< $@

dis: $(BUILD_DIR)/$(TARGET).elf
	$(OBJDUMP) -d $<

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all clean dis
