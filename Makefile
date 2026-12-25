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

BUILD_DIR     := build
ROOTFS_DIR    := $(BUILD_DIR)/rootfs
INITRAMFS_TAR := $(BUILD_DIR)/initramfs.tar
DISK_IMG      := $(BUILD_DIR)/disk.img
KERNEL_ELF    := $(BUILD_DIR)/myos.elf
KERNEL_BIN    := $(BUILD_DIR)/myos.bin

COMMON_FLAGS := -Wall -Wextra -Werror \
                -std=gnu11 \
                -ffreestanding -fno-builtin -fno-stack-protector \
                -fno-pie -fno-pic \
                -mcmodel=medany \
                -march=rv64gc -mabi=lp64 \
                -O2 -g

CFLAGS     := $(COMMON_FLAGS) -Isrc/include
USER_FLAGS := $(COMMON_FLAGS) -Iuser
ASFLAGS    := -mcmodel=medany -march=rv64gc -mabi=lp64 -g -Isrc/include
LDFLAGS    := -T linker.ld -nostdlib
USER_LD    := -T user/user.ld -nostdlib

ASM_SRCS := \
	src/boot/entry.S \
	src/arch/riscv64/trap_entry.S \
	src/arch/riscv64/smp_entry.S \
	src/arch/riscv64/switch.S \
	src/arch/riscv64/fpu.S \
	src/fs/initramfs_blob.S

C_SRCS := \
	src/kernel/kmain.c \
	src/arch/riscv64/sbi.c \
	src/arch/riscv64/smp.c \
	src/arch/riscv64/trap.c \
	src/drivers/uart.c \
	src/drivers/tty.c \
	src/drivers/plic.c \
	src/drivers/virtio_blk.c \
	src/drivers/virtio_net.c \
	src/mm/dtb.c \
	src/mm/pmm.c \
	src/mm/vmm.c \
	src/mm/kmalloc.c \
	src/lib/string.c \
	src/lib/spinlock.c \
	src/lib/kprintf.c \
	src/fs/vfs.c \
	src/fs/pipe.c \
	src/fs/bcache.c \
	src/fs/ext2.c \
	src/fs/initramfs.c \
	src/net/net.c \
	src/net/tcp.c \
	src/net/socket.c \
	src/proc/elf.c \
	src/proc/sched.c \
	src/proc/syscall.c

OBJS := \
	$(patsubst src/%.S,$(BUILD_DIR)/%.o,$(ASM_SRCS)) \
	$(patsubst src/%.c,$(BUILD_DIR)/%.o,$(C_SRCS))

USER_PROGS := hello ls cat forktest echo wc grep binary phase5test phase9test sysmon ttytest smptest ping nc wget nettest
USER_BINS  := $(addprefix $(ROOTFS_DIR)/bin/,$(USER_PROGS))
BUSYBOX_CACHE := .cache/busybox
BUSYBOX_APK_NAME := busybox-static-1.38.0-r13.apk
BUSYBOX_URL_PRIMARY := https://mirrors.tuna.tsinghua.edu.cn/alpine/latest-stable/main/riscv64/$(BUSYBOX_APK_NAME)
BUSYBOX_URL_FALLBACK := https://dl-cdn.alpinelinux.org/alpine/latest-stable/main/riscv64/$(BUSYBOX_APK_NAME)

QEMU_FLAGS := -machine virt \
              -bios default \
              -m 128M \
              -smp 4 \
              -nographic \
              -global virtio-mmio.force-legacy=false \
              -drive file=$(DISK_IMG),if=none,format=raw,id=x0 \
              -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 \
              -netdev user,id=net0 \
              -device virtio-net-device,netdev=net0,bus=virtio-mmio-bus.1 \
              -kernel $(KERNEL_ELF)

.PHONY: all run debug disasm clean

all: $(KERNEL_ELF) $(KERNEL_BIN) $(DISK_IMG)

# ---------- User-space programs, USTAR initramfs & Ext2 disk image ----------

$(BUILD_DIR)/user/crt0.o: user/crt0.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/user/%.o: user/%.c user/ulib.h
	@mkdir -p $(dir $@)
	$(CC) $(USER_FLAGS) -c $< -o $@

$(ROOTFS_DIR)/bin/%: $(BUILD_DIR)/user/crt0.o $(BUILD_DIR)/user/ulib.o $(BUILD_DIR)/user/%.o user/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LD) -o $@ $(BUILD_DIR)/user/crt0.o $(BUILD_DIR)/user/ulib.o $(BUILD_DIR)/user/$*.o

$(ROOTFS_DIR)/etc/motd: user/etc/motd
	@mkdir -p $(dir $@)
	cp $< $@

$(BUSYBOX_CACHE):
	@mkdir -p .cache
	@echo "[fetch] downloading Alpine riscv64 $(BUSYBOX_APK_NAME)..."
	(curl -fsSL --max-time 60 $(BUSYBOX_URL_PRIMARY) -o .cache/$(BUSYBOX_APK_NAME) || \
	 curl -fsSL --max-time 60 $(BUSYBOX_URL_FALLBACK) -o .cache/$(BUSYBOX_APK_NAME))
	tar -xzf .cache/$(BUSYBOX_APK_NAME) -O bin/busybox.static > $@
	chmod 755 $@

$(ROOTFS_DIR)/bin/busybox: $(BUSYBOX_CACHE)
	@mkdir -p $(dir $@)
	cp $< $@
	chmod 755 $@

$(INITRAMFS_TAR): $(USER_BINS) $(ROOTFS_DIR)/bin/busybox $(ROOTFS_DIR)/etc/motd
	@mkdir -p $(ROOTFS_DIR)/bin $(ROOTFS_DIR)/dev $(ROOTFS_DIR)/etc $(ROOTFS_DIR)/proc $(ROOTFS_DIR)/tmp
	tar --format=ustar -cf $@ -C $(ROOTFS_DIR) .

$(DISK_IMG):
	@mkdir -p $(dir $@)
	dd if=/dev/zero of=$@ bs=1M count=4 status=none
	/usr/sbin/mkfs.ext2 -q -b 4096 -O filetype,^dir_index,^ext_attr -L MYOS_DISK -F $@

# ---------- Kernel ----------

$(BUILD_DIR)/fs/initramfs_blob.o: src/fs/initramfs_blob.S $(INITRAMFS_TAR)
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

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

run: $(KERNEL_ELF) $(DISK_IMG)
	$(QEMU) $(QEMU_FLAGS)

debug: $(KERNEL_ELF) $(DISK_IMG)
	$(QEMU) $(QEMU_FLAGS) -s -S

disasm: $(KERNEL_ELF)
	$(OBJDUMP) -d -S $(KERNEL_ELF) | less

clean:
	rm -rf $(BUILD_DIR)
