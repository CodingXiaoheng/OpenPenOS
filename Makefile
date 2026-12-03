BOARD ?= youdao-x3s
JOBS  ?= $(shell nproc)

.PHONY: all bootstrap kernel dtb ramboot rootfs clean

all: kernel ramboot

bootstrap:
	./scripts/bootstrap.sh

kernel:
	BOARD=$(BOARD) JOBS=$(JOBS) ./scripts/build-kernel.sh

dtb:
	@make -C sources/kernel O=$(CURDIR)/build/kernel-$(BOARD) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(JOBS) rockchip/rk3566-$(BOARD).dtb
	@cp -f build/kernel-$(BOARD)/arch/arm64/boot/dts/rockchip/rk3566-$(BOARD).dtb out/$(BOARD)/rk3566-$(BOARD).dtb

ramboot:
	BOARD=$(BOARD) ./tools/build-initramfs.sh
	BOARD=$(BOARD) ./tools/pack-ramboot.sh

rootfs:
	./rootfs/build-debian-rootfs.sh

clean:
	rm -rf build out
