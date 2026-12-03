/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Position-independent ARM64 kexec purgatory trampoline (EL1 / EL2 agnostic).
 * Invoked by arm64_relocate_new_kernel with MMU off and caches cleaned to PoC.
 */

	.text
	.align 4
	.globl openpen_kexec_trampoline
	.globl openpen_kexec_trampoline_dtb
	.globl openpen_kexec_trampoline_entry
	.globl openpen_kexec_trampoline_end

openpen_kexec_trampoline:
	ldr	x0, openpen_kexec_trampoline_dtb
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	ldr	x4, openpen_kexec_trampoline_entry
	br	x4

	.align 3
openpen_kexec_trampoline_dtb:
	.quad 0
openpen_kexec_trampoline_entry:
	.quad 0
openpen_kexec_trampoline_end:
