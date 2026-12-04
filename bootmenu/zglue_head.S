/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Position-independent ARM64 self-extracting LZ4 zImage glue header for Youdao X3S boot_b.
 * Loaded by stock uboot_b at 0x00a80000 (compression = "none", bootm-no-reloc = "y"):
 *   +0x000000 : Valid 64-byte ARM64 Linux Image header -> branches to _zglue_entry
 *   +0x000080 : uint64_t lz4_payload_size (patched by pack-boot-b.sh)
 *   +0x001000 : Embedded Linux 6.1 rk3566-youdao-x3s.dtb (4 KiB aligned)
 *   +0x040000 : LZ4 Legacy compressed Linux 6.1 Image (with built-in XZ initramfs)
 *
 * Decompresses payload to 0x02400000 (exact 2 MiB boundary), flushes caches, sets
 * x0 = &_embedded_dtb, and branches directly to 0x02400000 with zero kexec needed.
 */

	.section .text.head, "ax"
	.globl _zglue_base
_zglue_base:
	nop					/* +0x00: code0 */
	b	_zglue_entry			/* +0x04: code1 */
	.quad	0x00080000			/* +0x08: text_offset (matches 0x00a80000) */
	.quad	0x01500000			/* +0x10: image_size (patched by pack-boot-b.sh) */
	.quad	0x0000000a			/* +0x18: flags (LE, 4K pages) */
	.quad	0				/* +0x20: res2 */
	.quad	0				/* +0x28: res3 */
	.quad	0				/* +0x30: res4 */
	.ascii	"ARM\x64"			/* +0x38: magic */
	.long	0				/* +0x3c: res5 */

	.org 0x80
	.globl _zglue_lz4_size
_zglue_lz4_size:
	.quad	0				/* +0x80: patched with Image.lz4 byte size */
_zglue_dst_addr:
	.quad	0x0000000002400000		/* +0x88: 2 MiB-aligned target physical base */
_zglue_stack_top:
	.quad	0x00000000023f0000		/* +0x90: scratch stack below 0x02400000 */

	.align 4
_zglue_entry:
	msr	daifset, #0xf
	ic	iallu
	dsb	sy
	isb

	/* Enable L1 I-cache (SCTLR_ELx.I = bit 12) so LZ4 loop runs at full CPU speed */
	mrs	x9, CurrentEL
	cmp	x9, #(2 << 2)
	b.ne	1f
	mrs	x10, sctlr_el2
	orr	x10, x10, #(1 << 12)
	msr	sctlr_el2, x10
	isb
	b	2f
1:
	mrs	x10, sctlr_el1
	orr	x10, x10, #(1 << 12)
	msr	sctlr_el1, x10
	isb
2:
	adr	x19, _zglue_base
	ldr	x9, _zglue_stack_top
	mov	sp, x9

	/* x0 = src (_zglue_base + 0x40000), x1 = src_len, x2 = dst (0x02400000) */
	add	x0, x19, #0x40, lsl #12
	ldr	x1, _zglue_lz4_size
	ldr	x20, _zglue_dst_addr
	mov	x2, x20
	bl	zglue_lz4_decompress
	mov	x21, x0				/* x21 = decompressed byte length */

	/* Clean & invalidate D-cache lines over [dst, dst + out_len) to PoC */
	mrs	x9, ctr_el0
	ubfx	x9, x9, #16, #4
	mov	x10, #4
	lsl	x10, x10, x9			/* x10 = D-cache line size */
	sub	x11, x10, #1
	bic	x12, x20, x11
	add	x13, x20, x21
3:
	cmp	x12, x13
	b.hs	4f
	dc	civac, x12
	add	x12, x12, x10
	b	3b
4:
	dsb	sy

	/* Restore SCTLR_ELx.I = 0 and invalidate I-cache per ARM64 booting protocol */
	mrs	x9, CurrentEL
	cmp	x9, #(2 << 2)
	b.ne	5f
	mrs	x10, sctlr_el2
	bic	x10, x10, #(1 << 12)
	msr	sctlr_el2, x10
	b	6f
5:
	mrs	x10, sctlr_el1
	bic	x10, x10, #(1 << 12)
	msr	sctlr_el1, x10
6:
	ic	iallu
	dsb	sy
	isb

	/* Jump to 2 MiB-aligned Linux 6.1 Image at 0x02400000 with x0 = embedded 6.1 DTB */
	add	x0, x19, #0x1, lsl #12		/* +0x1000 = embedded 6.1 DTB */
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x20
