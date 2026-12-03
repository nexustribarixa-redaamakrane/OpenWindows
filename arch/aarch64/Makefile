# arch/aarch64/Makefile - per-ISA build rules, Linux arch/arm64/Makefile style.
#
# Builds the minimal bootable AArch64 ("Arch64") OpenWindows kernel image
# `openwinkrnl-aarch64.elf`, sharing the architecture-neutral IRQL/KIRQL
# engines with the x86-64 build.
#
# Usage (from anywhere):
#   make -C arch/aarch64            # uses clang + ld.lld (CROSS_COMPILE overridable)
#   make -f arch/aarch64/Makefile TOP=$PWD ...
#
# Toolchain: any clang with the AArch64 backend + ld.lld, or a GNU
# `aarch64-linux-gnu-` cross binutils + GCC.  Set CROSS_COMPILE accordingly.

TOP        ?= $(abspath $(CURDIR)/../..)
CROSS_COMPILE ?=

# Toolchain selection.  Default: LLVM (clang + ld.lld).  CROSS_COMPILE=aarch64-linux-gnu-
# switches to a GNU cross toolchain.
ifeq ($(CROSS_COMPILE),)
    CC      ?= clang
    LD      ?= ld.lld
    TARGET_FLAGS := --target=aarch64-none-elf
else
    CC      ?= $(CROSS_COMPILE)gcc
    LD      ?= $(CROSS_COMPILE)ld
    TARGET_FLAGS :=
endif

ARCH       := aarch64
OW_ARCH_DEF := -DOW_ARCH=OW_ARCH_AARCH64
INCLUDES   := -I$(TOP)/inc -I$(TOP)/arch/aarch64/include
CFLAGS     := $(TARGET_FLAGS) -ffreestanding -fno-stack-protector -fno-pic \
              -fno-pie -nostdlib -std=c99 -O2 -Wall -Wextra \
              -mgeneral-regs-only -mstrict-align \
              $(OW_ARCH_DEF) $(INCLUDES)
ASFLAGS    := $(TARGET_FLAGS)
LDFLAGS    := -nostdlib -static

OUT        ?= $(TOP)/build-arch64
BUILD      ?= $(OUT)/obj
KERNEL_ELF := $(OUT)/openwinkrnl-aarch64.elf

# Per-ISA sources (arch/aarch64/...).
ARCH_SRCS := \
    arch/aarch64/boot/boot_aarch64.S \
    arch/aarch64/boot/vectors_aarch64.S \
    arch/aarch64/kernel/ow_arch64_main.c \
    arch/aarch64/kernel/ow_uart_aarch64.c \
    arch/aarch64/kernel/ow_irq_backend_aarch64.c \
    arch/aarch64/kernel/ow_kprintf_aarch64.c \
    arch/aarch64/kernel/ow_diag_aarch64.c \
    arch/aarch64/kernel/ow_string_aarch64.c

# Shared architecture-neutral sources (common/, reused across ISAs - Linux style).
COMMON_SRCS := \
    arch/ow_arch.c \
    arch/ow_irq_backend_x86_64.c \
    arch/ow_irq_backend_stub.c \
    irql/ow_irql.c \
    kirql/ow_kirql.c \

SRCS := $(ARCH_SRCS) $(COMMON_SRCS)

# Object paths under build dir, preserving tree.
OBJS := $(patsubst %,$(BUILD)/%.o,$(SRCS))

LINK_SCRIPT := arch/aarch64/kernel/vmlinux.lds

.PHONY: all clean
all: $(KERNEL_ELF)

$(KERNEL_ELF): $(OBJS) $(TOP)/$(LINK_SCRIPT) | $(OUT)
	$(LD) $(LDFLAGS) -T $(TOP)/$(LINK_SCRIPT) -o $@ $(OBJS)
	@echo "AArch64 kernel image: $@"

# C sources.
$(BUILD)/%.c.o: $(TOP)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Assembly sources.
$(BUILD)/%.S.o: $(TOP)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT):
	@mkdir -p $(OUT)

clean:
	rm -rf $(BUILD) $(KERNEL_ELF)
