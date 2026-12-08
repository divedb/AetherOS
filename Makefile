BUILD_DIR := build
BOOT_BUILD := $(BUILD_DIR)/boot
BOOT_DIR := arch/x86/boot/efi
BOOT_LDS := $(BOOT_DIR)/loader.lds
KERNEL_BUILD := $(BUILD_DIR)/kernel
ESP_DIR := $(BUILD_DIR)/esp

CC ?= gcc
LD ?= ld
NASM ?= nasm
OBJCOPY ?= objcopy

COMMON_WARN := -Wall -Wextra -Werror -Wno-unused-parameter
COMMON_CFLAGS := -std=c11 -ffreestanding -fno-builtin -fno-stack-protector \
	-fno-stack-check -fno-lto -m64 -mno-red-zone -mgeneral-regs-only \
	$(COMMON_WARN) -Iarch/x86/include -Iinclude \
	-Iarch/x86/include/uapi -Iinclude/uapi

KERNEL_CFLAGS := $(COMMON_CFLAGS) -O2 -fno-pic -fno-pie -mcmodel=kernel
BOOT_CFLAGS := $(COMMON_CFLAGS) -fpic -fshort-wchar -maccumulate-outgoing-args

KERNEL_LDFLAGS := -nostdlib -z max-page-size=0x1000 -T arch/x86/kernel/vmlinux.lds
BOOT_LDFLAGS := -nostdlib -shared -Bsymbolic -T $(BOOT_LDS)

KERNEL_C_SRCS := \
	init/main.c \
	drivers/acpi/acpi.c \
	arch/x86/kernel/apic/apic.c \
	arch/x86/kernel/cpu/common.c \
	arch/x86/kernel/gdt.c \
	arch/x86/kernel/idt.c \
	arch/x86/kernel/apic/io_apic.c \
	arch/x86/kernel/nmi_probe.c \
	arch/x86/kernel/smpboot.c \
	arch/x86/kernel/tss.c \
	arch/x86/mm/tlb.c \
	arch/x86/kernel/process.c \
	block/partitions/efi.c \
	drivers/block/ramblk.c \
	drivers/tty/console.c \
	drivers/video/fbdev/efifb.c \
	kernel/panic.c \
	drivers/tty/serial/serial.c \
	drivers/input/input.c \
	drivers/ata/ahci.c \
	drivers/nvme/host/nvme.c \
	drivers/usb/host/xhci.c \
	drivers/usb/storage/usb_msc.c \
	drivers/hid/usbhid/usb_hid.c \
	drivers/net/ethernet/intel/e1000/e1000.c \
	drivers/pci/pci.c \
	drivers/input/keyboard/ps2kbd.c \
	fs/binfmt_elf.c \
	fs/ext2/ext2.c \
	mm/filemap.c \
	fs/vfs.c \
	gui/desktop.c \
	gui/fb_draw.c \
	lib/fonts/font_8x16.c \
	gui/window.c \
	lib/string.c \
	mm/heap.c \
	mm/mm.c \
	mm/vmalloc.c \
	kernel/dma/direct.c \
	mm/page.c \
	mm/pmm.c \
	mm/page_alloc.c \
	arch/x86/lib/usercopy_64.c \
	arch/x86/mm/vmm.c \
	net/ipv4/arp.c \
	lib/checksum.c \
	net/ipv4/dhcp.c \
	net/ipv4/dns.c \
	net/ethernet/eth.c \
	net/ipv4/icmp.c \
	net/ipv4/ipv4.c \
	net/core/net.c \
	net/core/nic.c \
	net/socket.c \
	net/ipv4/tcp.c \
	net/ipv4/udp.c \
	fs/file.c \
	fs/fs_struct.c \
	fs/pipe.c \
	kernel/pid.c \
	kernel/exit.c \
	kernel/fork.c \
	kernel/sched/core.c \
	kernel/cred.c \
	kernel/locking/mutex.c \
	kernel/locking/spinlock.c \
	kernel/sys.c \
	lib/ktest/ktest.c \
	kernel/trace/ktrace.c \
	mm/tests/pmm_ktest.c \
	mm/tests/buddy_ktest.c \
	arch/x86/mm/tests/vmm_ktest.c \
	mm/tests/mm_ktest.c \
	lib/tests/string_ktest.c \
	mm/tests/heap_ktest.c \
	mm/tests/allocators_ktest.c \
	kernel/sched/tests/sched_ktest.c \
	kernel/tests/userspace_ktest.c \
	kernel/tests/proc_ktest.c \
	fs/tests/cache_ktest.c \
	fs/tests/dcache_ktest.c \
	fs/tests/vfs_ktest.c \
	fs/tests/vfsperm_ktest.c \
	fs/tests/pipe_ktest.c \
	drivers/block/tests/ramblk_ktest.c \
	block/tests/gpt_ktest.c \
	fs/ext2/tests/ext2oracle_ktest.c \
	kernel/tests/cred_ktest.c \
	lib/ktest/executor.c

KERNEL_ASM_SRCS := \
	arch/x86/kernel/head_64.asm \
	arch/x86/kernel/gdt_load.asm \
	arch/x86/entry/entry_64.asm \
	arch/x86/entry/entry_64_switch.asm \
	arch/x86/entry/entry_64_syscall.asm \
	arch/x86/realmode/rmpiggy.asm \
	drivers/input/keyboard/ps2kbd_isr.asm \
	arch/x86/mm/tlb_isr.asm \
	usr/hello_blob.asm \
	usr/shell_blob.asm

BOOT_C_SRCS := \
	$(BOOT_DIR)/main.c \
	$(BOOT_DIR)/platform.c \
	$(BOOT_DIR)/elf.c \
	$(BOOT_DIR)/paging.c

TRAMPOLINE_BIN := $(BUILD_DIR)/smp_trampoline.bin
HELLO_ELF := $(BUILD_DIR)/hello.elf
SHELL_ELF := $(BUILD_DIR)/shell.elf
DISK_IMG := $(BUILD_DIR)/disk.img
USB_IMG  := $(BUILD_DIR)/usb.img

LIBC_DIR  := user/libc
LIBC_SRCS := $(LIBC_DIR)/src/syscall.c $(LIBC_DIR)/src/stdio.c \
             $(LIBC_DIR)/src/string.c   $(LIBC_DIR)/src/stdlib.c \
             $(LIBC_DIR)/src/sha256.c   $(LIBC_DIR)/src/crypt.c \
             $(LIBC_DIR)/src/pwdb.c
LIBC_OBJS := $(LIBC_SRCS:$(LIBC_DIR)/src/%.c=$(BUILD_DIR)/libc/%.o)
LIBC_CRT0 := $(BUILD_DIR)/libc/crt0.o
LIBC_A    := $(BUILD_DIR)/libc.a

# -mgeneral-regs-only: the context switch (entry_64_switch.asm SCHED_ENTRY) saves the 15
# GP registers and nothing else -- there is no fxsave/fxrstor anywhere in the
# kernel.  Without this flag GCC emits SSE for struct copies and inlined memcpy,
# so two user processes sharing a CPU silently corrupt each other's XMM state.
# Remove it only once the scheduler actually saves FPU state.
USER_CFLAGS := -std=c11 -ffreestanding -fno-builtin -fno-stack-protector \
               -fno-stack-check -m64 -mno-red-zone -mgeneral-regs-only -O2 \
               -Wall -Wextra -Werror -Wno-unused-parameter -I$(LIBC_DIR)/include \
               -Iinclude/uapi -Iarch/x86/include/uapi

USER_BIN_NAMES := ls cat wc uname pwd mkdir rm rmdir cp mv wget grep touch head tail sort find login whoami id passwd useradd userdel sudo poweroff reboot sleep kill ps chmod chown stat free df
USER_ELFS := $(USER_BIN_NAMES:%=$(BUILD_DIR)/bin/%.elf)

# Host-side password hash generator.  Built with the HOST compiler from the same
# KDF sources as the target so the hash seeded into /etc/shadow by the image
# scripts is one the on-target crypt_verify() accepts.
HOSTCC   ?= cc
MKPASSWD := $(BUILD_DIR)/mkpasswd
STDIO_SELFTEST := $(BUILD_DIR)/stdio-selftest

KERNEL_OBJS := $(KERNEL_C_SRCS:%.c=$(BUILD_DIR)/%.o) \
	$(KERNEL_ASM_SRCS:%.asm=$(BUILD_DIR)/%.o)
BOOT_OBJS := $(BOOT_C_SRCS:%.c=$(BUILD_DIR)/%.o)

.PHONY: all clean esp iso disk usb flash check-deps run-qemu test boot-test userland-test userlibc mkpasswd stdio-selftest format

all: esp

check-deps:
	./scripts/check-deps.sh

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(if $(filter $(BOOT_DIR)/%,$<),$(BOOT_CFLAGS),$(KERNEL_CFLAGS)) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%.o: %.asm
	@mkdir -p $(@D)
	$(NASM) -f elf64 $< -o $@

# Flat-binary AP startup trampoline
$(TRAMPOLINE_BIN): arch/x86/realmode/rm/trampoline_64.asm
	@mkdir -p $(@D)
	$(NASM) -f bin -o $@ $<

# The blob object depends on the binary being present
$(BUILD_DIR)/arch/x86/realmode/rmpiggy.o: \
	arch/x86/realmode/rmpiggy.asm $(TRAMPOLINE_BIN)
	@mkdir -p $(@D)
	$(NASM) -f elf64 $< -o $@

# User-mode hello binary: compile C + link with tinylibc at 0x400000
$(BUILD_DIR)/hello.o: user/hello/hello.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(HELLO_ELF): $(BUILD_DIR)/hello.o $(LIBC_A) $(LIBC_CRT0)
	$(LD) -m elf_x86_64 -Ttext=0x400000 -e _start --build-id=none \
	    $(LIBC_CRT0) $(BUILD_DIR)/hello.o $(LIBC_A) -o $@

# The blob object depends on the ELF binary
$(BUILD_DIR)/usr/hello_blob.o: \
	usr/hello_blob.asm $(HELLO_ELF)
	@mkdir -p $(@D)
	$(NASM) -f elf64 $< -o $@

# Shell binary: compile C + link with tinylibc at 0x400000
$(BUILD_DIR)/shell.o: user/shell/shell.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(SHELL_ELF): $(BUILD_DIR)/shell.o $(LIBC_A) $(LIBC_CRT0)
	$(LD) -m elf_x86_64 -Ttext=0x400000 -e _start --build-id=none \
	    $(LIBC_CRT0) $(BUILD_DIR)/shell.o $(LIBC_A) -o $@

$(BUILD_DIR)/usr/shell_blob.o: \
	usr/shell_blob.asm $(SHELL_ELF)
	@mkdir -p $(@D)
	$(NASM) -f elf64 $< -o $@

# tinylibc
$(BUILD_DIR)/libc/%.o: $(LIBC_DIR)/src/%.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(LIBC_CRT0): $(LIBC_DIR)/src/crt0.asm
	@mkdir -p $(@D)
	$(NASM) -f elf64 -o $@ $<

$(LIBC_A): $(LIBC_OBJS)
	ar rcs $@ $^

# User programs
$(BUILD_DIR)/bin/%.o: user/bin/%.c
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(BUILD_DIR)/bin/%.elf: $(BUILD_DIR)/bin/%.o $(LIBC_A) $(LIBC_CRT0)
	$(LD) -m elf_x86_64 -Ttext=0x400000 -e _start --build-id=none \
	    $(LIBC_CRT0) $< $(LIBC_A) -o $@

# Host tool (not part of the OS image itself).  Its --selftest checks SHA-256
# against the FIPS vectors and the KDF against its own round trip; run it as a
# build step so a broken hash implementation fails the build rather than locking
# root out of the image.
$(MKPASSWD): scripts/mkpasswd.c $(LIBC_DIR)/src/crypt.c $(LIBC_DIR)/src/sha256.c
	@mkdir -p $(@D)
	@# -iquote, not -I: the quoted includes ("crypt.h") must come from tinylibc
	@# while the angled ones (<stdio.h>) must come from the HOST libc.  With -I
	@# the tinylibc stdio.h shadows the host's and fprintf/stderr vanish.
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -iquote $(LIBC_DIR)/include -o $@ $^
	@$@ --selftest

mkpasswd: $(MKPASSWD)

# tinylibc's snprintf has to honour the C99 return contract: callers detect
# truncation from the return value, and returning the truncated length instead
# silently disarmed every overflow guard in pwdb.c (see docs/audit-2026-08-12.md,
# N1).  Checked against the real stdio.c at build time, like mkpasswd above, so a
# regression fails the build rather than quietly truncating /etc/shadow.
$(STDIO_SELFTEST): tools/testing/selftests/libc/stdio-selftest.c $(LIBC_DIR)/src/stdio.c $(LIBC_DIR)/src/string.c
	@mkdir -p $(@D)
	@# -I (not -iquote): stdio.c includes <unistd.h>, so tinylibc must be on the
	@# angled path too, and we *want* its stdio.h to shadow the host's.
	@# -fno-builtin stops gcc substituting __builtin_snprintf and checking this
	@# against the host contract — the whole point is to test tinylibc's own.
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -fno-builtin -I $(LIBC_DIR)/include -I include/uapi -I arch/x86/include/uapi -o $@ $^
	@$@

stdio-selftest: $(STDIO_SELFTEST)

$(KERNEL_BUILD)/kernel.elf: $(KERNEL_OBJS) arch/x86/kernel/vmlinux.lds
	@mkdir -p $(@D)
	$(LD) $(KERNEL_LDFLAGS) -o $@ $(KERNEL_OBJS)

$(BOOT_BUILD)/bootloader.so: $(BOOT_OBJS) $(BOOT_LDS)
	@mkdir -p $(@D)
	$(LD) $(BOOT_LDFLAGS) -o $@ $(BOOT_OBJS)

$(BUILD_DIR)/BOOTX64.EFI: $(BOOT_BUILD)/bootloader.so
	$(OBJCOPY) -j .text -j .reloc -O pei-x86-64 \
		--subsystem=efi-app $< $@

esp: $(BUILD_DIR)/BOOTX64.EFI $(KERNEL_BUILD)/kernel.elf
	@mkdir -p $(ESP_DIR)/EFI/BOOT $(ESP_DIR)/EFI/OS
	cp $(BUILD_DIR)/BOOTX64.EFI $(ESP_DIR)/EFI/BOOT/BOOTX64.EFI
	cp $(KERNEL_BUILD)/kernel.elf $(ESP_DIR)/EFI/OS/KERNEL.ELF

# make-disk.sh also writes build/shell.elf and build/hello.elf into the image,
# so they must be prerequisites too — otherwise editing the shell rebuilds
# shell.elf but leaves the stale copy on the disk image, and the change is
# silently not under test.
$(DISK_IMG): $(USER_ELFS) $(SHELL_ELF) $(HELLO_ELF) scripts/make-disk.sh $(MKPASSWD) $(STDIO_SELFTEST)
	./scripts/make-disk.sh

disk: $(DISK_IMG)

$(USB_IMG): $(USER_ELFS) $(SHELL_ELF) $(HELLO_ELF) scripts/make-usb.sh esp $(MKPASSWD) $(STDIO_SELFTEST)
	./scripts/make-usb.sh

usb: $(USB_IMG)

flash: $(USB_IMG)
	@test -n "$(DISK)" || (echo "usage: make flash DISK=/dev/sdX" && exit 1)
	@echo "WARNING: this will erase $(DISK)"
	@read -p "Continue? [y/N] " yn && [ "$$yn" = "y" ]
	dd if=$(USB_IMG) of=$(DISK) bs=4M status=progress oflag=sync

run-qemu: esp disk
	./scripts/run-qemu.sh

iso: esp
	./arch/x86/boot/mkiso.sh

boot-test: iso disk
	./scripts/test-boot-qemu.sh

# Drives a real login session over the serial console and runs /bin programs.
# The boot test only proves the kernel comes up; this proves userland works.
userland-test: iso disk
	./scripts/test-userland-qemu.sh

test: boot-test

# Rewrite every C source and header in place against .clang-format.  This
# is deliberate, not part of any build: it converges files that predate
# the config (the tab-indented scheduler/arch/mm sources) and rewraps
# lines past the 80-column limit.  Assembly files are untouched: the
# finder is restricted to .c/.h on purpose.
format:
	clang-format -i $$(find arch block drivers fs gui include init kernel lib mm net user -name '*.c' -o -name '*.h')

clean:
	rm -rf $(BUILD_DIR)

-include $(KERNEL_OBJS:.o=.d)
-include $(BOOT_OBJS:.o=.d)
