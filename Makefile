BOARD ?= youdao-x3s
JOBS  ?= $(shell nproc)

.PHONY: all bootstrap sysroot kernel dtb bootmenu ramboot boot_b openfalcon aid rootfs clean

all: kernel bootmenu ramboot boot_b openfalcon aid

bootstrap:
	./scripts/bootstrap.sh

sysroot:
	./scripts/setup-bookworm-sysroot.sh

kernel:
	BOARD=$(BOARD) JOBS=$(JOBS) ./scripts/build-kernel.sh

dtb:
	@cp -f boards/$(BOARD)/dts/*.dts sources/kernel/arch/arm64/boot/dts/rockchip/
	@make -C sources/kernel O=$(CURDIR)/build/kernel-$(BOARD) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(JOBS) rockchip/rk3566-$(BOARD).dtb
	@cp -f build/kernel-$(BOARD)/arch/arm64/boot/dts/rockchip/rk3566-$(BOARD).dtb out/$(BOARD)/rk3566-$(BOARD).dtb

bootmenu:
	$(MAKE) -C bootmenu

ramboot: bootmenu
	BOARD=$(BOARD) ./tools/build-initramfs.sh
	BOARD=$(BOARD) ./tools/pack-ramboot.sh

boot_b: bootmenu
	BOARD=$(BOARD) JOBS=$(JOBS) ./tools/pack-boot-b.sh

openfalcon: sysroot
	$(MAKE) -C openfalcon -j$(JOBS) BOARD=$(BOARD) CROSS_COMPILE=aarch64-linux-gnu- SYSROOT=$(CURDIR)/build/bookworm-sysroot

aid: sysroot
	./scripts/setup-openpen-ai.sh
	$(MAKE) -C services/openpen-aid -j$(JOBS) TARGET=aarch64

rootfs: openfalcon aid
	BOARD=$(BOARD) ./rootfs/build-debian-rootfs.sh

clean:
	rm -rf build out
