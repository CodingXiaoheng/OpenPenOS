/* SPDX-License-Identifier: GPL-2.0 */
#ifndef OPENPENOS_KEXEC_STOCK_H
#define OPENPENOS_KEXEC_STOCK_H

/*
 * Load and kexec-boot the original Youdao X3S 4.19.161 kernel + DTB.
 * Searches fit_override_path first (if non-NULL), then:
 *   1. /mnt/userdisk/.openpenos_stock/boot_stock.img
 *   2. /userdisk/.openpenos_stock/boot_stock.img
 *   3. /dev/mmcblk1p6 (untouched factory boot_a FIT partition)
 *
 * If dry_run != 0, performs FIT extraction, FDT patching, and SYS_kexec_load
 * validation without shutting down devices or jumping.
 */
int openpen_kexec_to_stock(const char *fit_override_path, int dry_run);

/*
 * Load and kexec-boot the full OpenPenOS 6.1+ kernel, DTB, and initramfs from
 * /mnt/userdisk/.openpenos_boot/ (or boot_dir_override if non-NULL).
 */
int openpen_kexec_to_openpenos(const char *boot_dir_override, int dry_run);

#endif
