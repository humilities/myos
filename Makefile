# MyOS Makefile (RISC-V 64 / OpenSBI / QEMU virt)

# Auto-detect available RISC-V cross toolchain
ifeq ($(CROSS_PREFIX),)
  ifneq ($(shell which riscv64-unknown-elf-gcc 2>/dev/null),)
    CROSS_PREFIX := riscv64-unknown-elf-
  else ifneq ($(shell which riscv64-linux-gnu-gcc 2>/dev/null),)
    CROSS_PREFIX := riscv64-linux-gnu-
  else
    CROSS_PREFIX := riscv64-linux-gnu-
  endif
endif

CC      := $(CROSS_PREFIX)gcc
LD      := $(CROSS_PREFIX)ld
OBJCOPY := $(CROSS_PREFIX)objcopy
OBJDUMP := $(CROSS_PREFIX)objdump
QEMU    := qemu-system-riscv64

BUILD_DIR := build
KERNEL_ELF := $(BUILD_DIR)/myos.elf
KERNEL_BIN := $(BUILD_DIR)/myos.bin

CFLAGS := -Wall -Wextra -Werror \
          -std=gnu11 \
          -ffreestanding -fno-builtin -fno-stack-protector \
          -fno-pie -fno-pic \
          -mcmodel=medany \
          -march=rv64gc -mabi=lp64 \
          -O2 -g \
          -Isrc/include

ASFLAGS := -mcmodel=medany -march=rv64gc -mabi=lp64 -g -Isrc/include
LDFLAGS := -T linker.ld -nostdlib

ASM_SRCS := \
	src/boot/entry.S \
	src/arch/riscv64/trap_entry.S \
	src/arch/riscv64/switch.S

C_SRCS := \
	src/kernel/kmain.c \
	src/arch/riscv64/sbi.c \
	src/arch/riscv64/trap.c \
	src/drivers/uart.c \
	src/drivers/plic.c \
	src/mm/dtb.c \
	src/mm/pmm.c \
	src/mm/vmm.c \
	src/mm/kmalloc.c \
	src/lib/string.c \
	src/lib/spinlock.c \
	src/lib/kprintf.c \
	src/proc/sched.c

OBJS := \
	$(patsubst src/%.S,$(BUILD_DIR)/%.o,$(ASM_SRCS)) \
	$(patsubst src/%.c,$(BUILD_DIR)/%.o,$(C_SRCS))

QEMU_FLAGS := -machine virt \
              -bios default \
              -m 128M \
              -smp 1 \
              -nographic \
              -kernel $(KERNEL_ELF)

.PHONY: all run debug disasm clean

all: $(KERNEL_ELF) $(KERNEL_BIN)

$(BUILD_DIR)/%.o: src/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL_ELF): $(OBJS) linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

$(KERNEL_BIN): $(KERNEL_ELF)
	$(OBJCOPY) -O binary $< $@

run: $(KERNEL_ELF)
	$(QEMU) $(QEMU_FLAGS)

debug: $(KERNEL_ELF)
	$(QEMU) $(QEMU_FLAGS) -s -S

disasm: $(KERNEL_ELF)
	$(OBJDUMP) -d -S $(KERNEL_ELF) | less

clean:
	rm -rf $(BUILD_DIR)
