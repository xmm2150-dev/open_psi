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
# Allowed: ARMv6 (UXTH/SXTH/PKH/SEL/REV/SSAT/SMLAD...), ARMv6K
#   (LDREX/STREX/CLREX/LDREXD/STREXD, WFI/WFE), CPS/SETEND, SRS/RFE.
# Forbidden (ARMv6T2/v7, not emitted by armv6zk): MOVW/MOVT, BFC/BFI,
#   UBFX/SBFX, RBIT, MLS, DMB/DSB/ISB, SDIV/UDIV, LDREXB/H/STREXB/H, Thumb-2.
# VFP: -mfpu=vfp -mfloat-abi=softfp (verify on the specific revision first).
ifeq ($(ARMV5),1)
ARCH_FLAGS := -mcpu=arm926ej-s -march=armv5tej
else
ARCH_FLAGS := -mcpu=arm1176jzf-s -march=armv6zk
endif
CPUFLAGS := $(ARCH_FLAGS) -marm -mfloat-abi=soft
CFLAGS   := $(CPUFLAGS) -O2 -Wall -Wextra -ffreestanding -fno-builtin -nostdlib -fno-stack-protector -I.
ASFLAGS  := $(CPUFLAGS)
LDFLAGS  := -T linker.ld -nostdlib

SRCS_C  := main.c onenand.c
OBJS    := start.o $(SRCS_C:.c=.o)
TARGET  := custom_psi

all: $(TARGET).bin $(TARGET)_packed.bin

start.o: start.S
	$(CC) $(ASFLAGS) -c $< -o $@

onenand.o: onenand.c onenand.h
	$(CC) $(CFLAGS) -c $< -o $@

main.o: main.c onenand.h
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET).elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

$(TARGET).bin: $(TARGET).elf
	$(OBJCOPY) -O binary $< $@

$(TARGET)_packed.bin: $(TARGET).bin pack_bsr.py
	python3 pack_bsr.py $< $@

dis: $(TARGET).elf
	$(OBJDUMP) -d $<

clean:
	rm -f *.o $(TARGET).elf $(TARGET).bin $(TARGET)_packed.bin

.PHONY: all clean dis
