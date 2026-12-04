CC      := aarch64-linux-gnu-gcc
LD      := aarch64-linux-gnu-ld
OBJCOPY := aarch64-linux-gnu-objcopy
STRIP   := aarch64-linux-gnu-strip
ROOT_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
LIBFDT_DIR := $(ROOT_DIR)/sources/kernel/scripts/dtc/libfdt
HDR_DIR    := $(ROOT_DIR)/build/usr-headers/include

CFLAGS  := -Os -Wall -Wextra -Wno-unused-parameter -static \
           -I$(LIBFDT_DIR) -I$(HDR_DIR)

LIBFDT_SRCS := \
	$(LIBFDT_DIR)/fdt.c \
	$(LIBFDT_DIR)/fdt_ro.c \
	$(LIBFDT_DIR)/fdt_wip.c \
	$(LIBFDT_DIR)/fdt_sw.c \
	$(LIBFDT_DIR)/fdt_rw.c \
	$(LIBFDT_DIR)/fdt_strerror.c \
	$(LIBFDT_DIR)/fdt_empty_tree.c \
	$(LIBFDT_DIR)/fdt_addresses.c

all: openpenboot openpenos-kexec-stock zglue.bin

zglue.bin: zglue_head.S zglue_lz4.c zglue.lds
	$(CC) -c -o zglue_head.o zglue_head.S
	$(CC) -Os -ffreestanding -fno-builtin -fno-stack-protector -mstrict-align -mgeneral-regs-only -fPIC -c -o zglue_lz4.o zglue_lz4.c
	$(LD) -T zglue.lds -nostdlib -o zglue.elf zglue_head.o zglue_lz4.o
	$(OBJCOPY) -O binary zglue.elf zglue.bin
	rm -f zglue_head.o zglue_lz4.o zglue.elf

$(HDR_DIR)/drm/drm.h:
	$(MAKE) -C $(ROOT_DIR)/sources/kernel O=$(ROOT_DIR)/build/kernel-youdao-x3s \
		ARCH=arm64 INSTALL_HDR_PATH=$(ROOT_DIR)/build/usr-headers headers_install

openpenboot: $(HDR_DIR)/drm/drm.h openpenboot.c font8x16.h kexec_stock.c trampoline.S $(LIBFDT_SRCS)
	$(CC) $(CFLAGS) -o $@ openpenboot.c kexec_stock.c trampoline.S $(LIBFDT_SRCS)
	$(STRIP) $@

openpenos-kexec-stock: $(HDR_DIR)/drm/drm.h kexec_stock_main.c kexec_stock.c trampoline.S $(LIBFDT_SRCS)
	$(CC) $(CFLAGS) -o $@ kexec_stock_main.c kexec_stock.c trampoline.S $(LIBFDT_SRCS)
	$(STRIP) $@

clean:
	rm -f openpenos-kexec-stock openpenboot zglue.bin zglue.elf zglue_head.o zglue_lz4.o
