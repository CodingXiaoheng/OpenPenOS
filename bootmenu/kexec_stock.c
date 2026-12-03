// SPDX-License-Identifier: GPL-2.0
/*
 * Clean zero-dependency ARM64 kexec loader for Youdao X3S stock 4.19.161 FIT
 */

#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kexec.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <libfdt.h>
#include "kexec_stock.h"

#ifndef KEXEC_ARCH_AARCH64
#define KEXEC_ARCH_AARCH64 (183 << 16)
#endif

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define PAGE_SZ        4096UL

/* Safe mid-RAM physical placement clear of 0x00000000..0x03500000 and CMA >=0x3a800000 */
#define KEXEC_PHYS_BASE  0x10000000UL
#define KEXEC_DTB_PHYS   0x12000000UL
#define KEXEC_TRAMP_PHYS 0x12040000UL

extern const uint8_t openpen_kexec_trampoline[];
extern const uint8_t openpen_kexec_trampoline_dtb[];
extern const uint8_t openpen_kexec_trampoline_entry[];
extern const uint8_t openpen_kexec_trampoline_end[];

struct arm64_image_hdr {
	uint32_t code0;
	uint32_t code1;
	uint64_t text_offset;
	uint64_t image_size;
	uint64_t flags;
	uint64_t res2;
	uint64_t res3;
	uint64_t res4;
	uint32_t magic;
	uint32_t res5;
};

static void log_msg(const char *msg)
{
	fprintf(stderr, "[openpenos-kexec] %s\n", msg);
	int fd = open("/dev/pmsg0", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		dprintf(fd, "[openpenos-kexec] %s\n", msg);
		close(fd);
	}
}

static int pread_full(int fd, void *buf, size_t count, off_t offset)
{
	uint8_t *p = buf;
	size_t done = 0;

	while (done < count) {
		ssize_t n = pread(fd, p + done, count - done, offset + (off_t)done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static void read_device_serial(char *out, size_t out_sz)
{
	snprintf(out, out_sz, "2BB0600001918269");

	int fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;

	char buf[2048] = { 0 };
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;

	const char *key = "androidboot.serialno=";
	char *p = strstr(buf, key);
	if (!p)
		return;
	p += strlen(key);
	size_t i = 0;
	while (p[i] && p[i] != ' ' && p[i] != '\n' && p[i] != '\r' && i + 1 < out_sz) {
		out[i] = p[i];
		i++;
	}
	if (i > 0)
		out[i] = '\0';
}

static int extract_fit_component(int fd, const void *fit_hdr, const char *node_path,
				 void **out_buf, size_t *out_len)
{
	int noff = fdt_path_offset(fit_hdr, node_path);
	if (noff < 0)
		return -1;

	int len = 0;
	const void *inline_data = fdt_getprop(fit_hdr, noff, "data", &len);
	if (inline_data && len > 0) {
		void *buf = calloc(1, ALIGN_UP((size_t)len, PAGE_SZ));
		if (!buf)
			return -1;
		memcpy(buf, inline_data, (size_t)len);
		*out_buf = buf;
		*out_len = (size_t)len;
		return 0;
	}

	const fdt32_t *pos_p = fdt_getprop(fit_hdr, noff, "data-position", &len);
	if (!pos_p || len != 4)
		return -1;
	uint32_t data_pos = fdt32_to_cpu(*pos_p);

	const fdt32_t *sz_p = fdt_getprop(fit_hdr, noff, "data-size", &len);
	if (!sz_p || len != 4)
		return -1;
	uint32_t data_sz = fdt32_to_cpu(*sz_p);

	if (data_sz == 0 || data_sz > (64U * 1024U * 1024U))
		return -1;

	void *buf = calloc(1, ALIGN_UP((size_t)data_sz, PAGE_SZ));
	if (!buf)
		return -1;

	if (pread_full(fd, buf, data_sz, (off_t)data_pos) < 0) {
		free(buf);
		return -1;
	}

	*out_buf = buf;
	*out_len = data_sz;
	return 0;
}

static int load_stock_fit(const char *override_path,
			  void **kern_buf, size_t *kern_len,
			  void **dtb_buf, size_t *dtb_len,
			  char *used_path, size_t used_path_sz)
{
	const char *candidates[] = {
		override_path,
		"/mnt/userdisk/.openpenos_stock/boot_stock.img",
		"/userdisk/.openpenos_stock/boot_stock.img",
		"/dev/mmcblk1p6", /* Untouched factory boot_a */
	};

	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		const char *path = candidates[i];
		if (!path || !path[0])
			continue;

		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;

		uint8_t hdr_probe[65536];
		if (pread_full(fd, hdr_probe, 4096, 0) < 0 || fdt_check_header(hdr_probe) != 0) {
			close(fd);
			continue;
		}

		uint32_t fit_hdr_sz = fdt_totalsize(hdr_probe);
		void *fit_hdr = malloc(fit_hdr_sz);
		if (!fit_hdr) {
			close(fd);
			continue;
		}

		if (pread_full(fd, fit_hdr, fit_hdr_sz, 0) < 0) {
			free(fit_hdr);
			close(fd);
			continue;
		}

		int rc1 = extract_fit_component(fd, fit_hdr, "/images/kernel", kern_buf, kern_len);
		int rc2 = extract_fit_component(fd, fit_hdr, "/images/fdt", dtb_buf, dtb_len);
		free(fit_hdr);
		close(fd);

		if (rc1 == 0 && rc2 == 0) {
			snprintf(used_path, used_path_sz, "%s", path);
			return 0;
		}
		free(*kern_buf);
		free(*dtb_buf);
		*kern_buf = NULL;
		*dtb_buf = NULL;
	}

	return -1;
}

static int patch_stock_dtb(const void *raw_dtb, size_t raw_len, void **out_dtb, size_t *out_len)
{
	size_t cap = ALIGN_UP(raw_len + 16384, PAGE_SZ);
	void *fdt = calloc(1, cap);
	if (!fdt)
		return -1;

	if (fdt_open_into(raw_dtb, fdt, (int)cap) != 0) {
		free(fdt);
		return -1;
	}

	/* 1. Ensure /memory protects 0x00000000..0x009fffff (BL31 + ramoops + OP-TEE) */
	int mem_off = fdt_path_offset(fdt, "/memory");
	if (mem_off < 0)
		mem_off = fdt_add_subnode(fdt, 0, "memory");
	if (mem_off < 0) {
		free(fdt);
		return -1;
	}
	fdt_setprop_string(fdt, mem_off, "device_type", "memory");
	fdt32_t mem_reg[4] = {
		cpu_to_fdt32(0x00000000),
		cpu_to_fdt32(0x00a00000),
		cpu_to_fdt32(0x00000000),
		cpu_to_fdt32(0x3f600000),
	};
	fdt_setprop(fdt, mem_off, "reg", mem_reg, sizeof(mem_reg));

	/* 2. Disable unused GICv3 ITS so write-once GICR_CTLR_ENABLE_LPIS never conflicts */
	int its_off = fdt_path_offset(fdt, "/interrupt-controller@fd400000/interrupt-controller@fd440000");
	if (its_off >= 0)
		fdt_setprop_string(fdt, its_off, "status", "disabled");

	/* 3. Populate /chosen/bootargs matching stock Youdao X3S slot _b rootfs (mmcblk1p10) */
	int chosen_off = fdt_path_offset(fdt, "/chosen");
	if (chosen_off < 0)
		chosen_off = fdt_add_subnode(fdt, 0, "chosen");
	if (chosen_off < 0) {
		free(fdt);
		return -1;
	}
	fdt_delprop(fdt, chosen_off, "linux,initrd-start");
	fdt_delprop(fdt, chosen_off, "linux,initrd-end");

	char serial[64];
	read_device_serial(serial, sizeof(serial));

	char cmdline[1024];
	snprintf(cmdline, sizeof(cmdline),
		 "storagemedia=emmc androidboot.storagemedia=emmc androidboot.mode=normal "
		 "android_slotsufix=_b androidboot.slot_suffix=_b root=/dev/mmcblk1p10 "
		 "androidboot.serialno=%s rw rootwait "
		 "earlycon=uart8250,mmio32,0xfe660000 swiotlb=1 console=ttyFIQ0 "
		 "snd_aloop.index=7 snd_aloop.use_raw_jiffies=1",
		 serial);
	if (fdt_setprop_string(fdt, chosen_off, "bootargs", cmdline) != 0) {
		free(fdt);
		return -1;
	}

	fdt_pack(fdt);
	*out_dtb = fdt;
	*out_len = ALIGN_UP((size_t)fdt_totalsize(fdt), PAGE_SZ);
	return 0;
}

static void write_sysfs_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t unused = write(fd, val, strlen(val));
		(void)unused;
		close(fd);
	}
}

static void quiesce_drm_vop2(void)
{
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;

	ioctl(fd, DRM_IOCTL_SET_MASTER, 0);

	struct drm_mode_card_res res = { 0 };
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 && res.count_crtcs > 0) {
		uint32_t *crtcs = calloc(res.count_crtcs, sizeof(uint32_t));
		if (crtcs) {
			res.crtc_id_ptr = (uintptr_t)crtcs;
			res.count_fbs = 0;
			res.count_connectors = 0;
			res.count_encoders = 0;
			if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0) {
				for (uint32_t i = 0; i < res.count_crtcs; i++) {
					struct drm_mode_crtc crtc = { .crtc_id = crtcs[i] };
					ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
				}
			}
			free(crtcs);
		}
	}

	ioctl(fd, DRM_IOCTL_DROP_MASTER, 0);
	close(fd);
}

static void quiesce_hardware_for_kexec(void)
{
	write_sysfs_str("/sys/class/leds/scan-white/brightness", "0");
	write_sysfs_str("/sys/class/leds/scan-ir/brightness", "0");
	write_sysfs_str("/sys/kernel/config/usb_gadget/rockchip/UDC", "\n");

	quiesce_drm_vop2();

	/* Unload wireless/touch modules cleanly if loaded */
	const char *mods[] = {
		"8723ds", "sitronix_cf1216"
	};
	for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++)
		syscall(SYS_delete_module, mods[i], O_NONBLOCK);

	sync();

	/* Park secondary cores in PSCI CPU_OFF before jumping to 4.19 */
	write_sysfs_str("/sys/devices/system/cpu/cpu3/online", "0");
	write_sysfs_str("/sys/devices/system/cpu/cpu2/online", "0");
	write_sysfs_str("/sys/devices/system/cpu/cpu1/online", "0");
	usleep(50000);
}

int openpen_kexec_to_stock(const char *fit_override_path, int dry_run)
{
	void *kern_buf = NULL, *raw_dtb = NULL, *patched_dtb = NULL;
	size_t kern_len = 0, raw_dtb_len = 0, patched_dtb_len = 0;
	char fit_src[256] = { 0 };

	if (load_stock_fit(fit_override_path, &kern_buf, &kern_len,
			   &raw_dtb, &raw_dtb_len, fit_src, sizeof(fit_src)) < 0) {
		log_msg("ERROR: Could not locate valid stock FIT image");
		return -1;
	}

	if (kern_len < sizeof(struct arm64_image_hdr)) {
		log_msg("ERROR: Stock kernel image too small");
		free(kern_buf);
		free(raw_dtb);
		return -1;
	}

	const struct arm64_image_hdr *ih = kern_buf;
	if (ih->magic != 0x644d5241U) {
		log_msg("ERROR: Invalid ARM64 Image magic");
		free(kern_buf);
		free(raw_dtb);
		return -1;
	}

	uint64_t text_offset = ih->text_offset ? ih->text_offset : 0x80000UL;
	uint64_t image_size = ih->image_size ? ih->image_size : ALIGN_UP(kern_len + 0x400000UL, 0x200000UL);

	if (patch_stock_dtb(raw_dtb, raw_dtb_len, &patched_dtb, &patched_dtb_len) < 0) {
		log_msg("ERROR: Failed to patch stock DTB");
		free(kern_buf);
		free(raw_dtb);
		return -1;
	}
	free(raw_dtb);

	uint64_t kern_phys = KEXEC_PHYS_BASE + text_offset;
	size_t kern_memsz = ALIGN_UP((size_t)image_size, PAGE_SZ);
	size_t kern_bufsz = ALIGN_UP(kern_len, PAGE_SZ);
	if (kern_bufsz > kern_memsz)
		kern_memsz = kern_bufsz;

	uint8_t *tramp_page = calloc(1, PAGE_SZ);
	if (!tramp_page) {
		free(kern_buf);
		free(patched_dtb);
		return -1;
	}

	size_t tramp_sz = (size_t)(openpen_kexec_trampoline_end - openpen_kexec_trampoline);
	size_t dtb_slot_off = (size_t)(openpen_kexec_trampoline_dtb - openpen_kexec_trampoline);
	size_t entry_slot_off = (size_t)(openpen_kexec_trampoline_entry - openpen_kexec_trampoline);

	memcpy(tramp_page, openpen_kexec_trampoline, tramp_sz);
	uint64_t dtb_phys_val = KEXEC_DTB_PHYS;
	memcpy(tramp_page + dtb_slot_off, &dtb_phys_val, sizeof(uint64_t));
	memcpy(tramp_page + entry_slot_off, &kern_phys, sizeof(uint64_t));

	struct kexec_segment segs[3] = {
		{
			.buf = kern_buf,
			.bufsz = kern_bufsz,
			.mem = (void *)(uintptr_t)kern_phys,
			.memsz = kern_memsz,
		},
		{
			.buf = patched_dtb,
			.bufsz = patched_dtb_len,
			.mem = (void *)(uintptr_t)KEXEC_DTB_PHYS,
			.memsz = patched_dtb_len,
		},
		{
			.buf = tramp_page,
			.bufsz = PAGE_SZ,
			.mem = (void *)(uintptr_t)KEXEC_TRAMP_PHYS,
			.memsz = PAGE_SZ,
		},
	};

	char info[512];
	snprintf(info, sizeof(info),
		 "Loaded stock FIT from %s (kern=%zuB -> 0x%lx [memsz=0x%zx], dtb=%zuB -> 0x%lx, tramp=0x%lx)",
		 fit_src, kern_len, (unsigned long)kern_phys, kern_memsz,
		 patched_dtb_len, (unsigned long)KEXEC_DTB_PHYS, (unsigned long)KEXEC_TRAMP_PHYS);
	log_msg(info);

	long ret = syscall(SYS_kexec_load, KEXEC_TRAMP_PHYS, 3UL, segs, (unsigned long)KEXEC_ARCH_AARCH64);
	free(tramp_page);
	free(patched_dtb);
	free(kern_buf);

	if (ret != 0) {
		snprintf(info, sizeof(info), "ERROR: SYS_kexec_load failed: errno=%d (%s)", errno, strerror(errno));
		log_msg(info);
		return -1;
	}

	if (dry_run) {
		log_msg("Dry-run SYS_kexec_load succeeded! Unloading staging image.");
		syscall(SYS_kexec_load, 0UL, 0UL, NULL, (unsigned long)KEXEC_ARCH_AARCH64);
		return 0;
	}

	log_msg("Quiescing VOP2/USB/SMP and executing kexec jump to Stock 4.19.161...");
	quiesce_hardware_for_kexec();

	syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_KEXEC, NULL);
	perror("reboot(KEXEC)");
	return -1;
}
