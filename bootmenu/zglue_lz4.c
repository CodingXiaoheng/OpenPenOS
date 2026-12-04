// SPDX-License-Identifier: GPL-2.0
/*
 * Strictly-aligned, general-register-only bare-metal LZ4 Legacy decompressor.
 * Safe to execute on ARM64 with MMU disabled (SCTLR_ELx.M == 0).
 */

#include <stddef.h>
#include <stdint.h>

static inline void copy_bytes_strict(uint8_t *dst, const uint8_t *src, size_t n)
{
	/* Fast 64-bit copy when both pointers happen to share 8-byte alignment */
	if (n >= 16 && (((uintptr_t)dst | (uintptr_t)src) & 7U) == 0) {
		while (n >= 8) {
			*(volatile uint64_t *)dst = *(const volatile uint64_t *)src;
			dst += 8;
			src += 8;
			n -= 8;
		}
	}
	while (n--) {
		*(volatile uint8_t *)dst++ = *(const volatile uint8_t *)src++;
	}
}

size_t zglue_lz4_decompress(const uint8_t *src, size_t src_len, uint8_t *dst)
{
	if (src_len < 4)
		return 0;

	uint32_t magic = (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
			 ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
	if (magic != 0x184c2102U)
		return 0;

	size_t pos = 4;
	uint8_t *op = dst;

	while (pos + 4 <= src_len) {
		uint32_t bsz = (uint32_t)src[pos] | ((uint32_t)src[pos + 1] << 8) |
			       ((uint32_t)src[pos + 2] << 16) | ((uint32_t)src[pos + 3] << 24);
		pos += 4;
		if (bsz == 0x184c2102U)
			continue;
		if (bsz == 0 || pos + bsz > src_len)
			break;

		const uint8_t *ip = src + pos;
		const uint8_t *b_end = ip + bsz;
		pos += bsz;

		while (ip < b_end) {
			uint32_t token = *ip++;
			size_t lit_len = (size_t)(token >> 4);
			if (lit_len == 15) {
				uint8_t s;
				do {
					s = *ip++;
					lit_len += s;
				} while (s == 255);
			}
			copy_bytes_strict(op, ip, lit_len);
			op += lit_len;
			ip += lit_len;

			if (ip >= b_end)
				break;

			uint32_t offset = (uint32_t)ip[0] | ((uint32_t)ip[1] << 8);
			ip += 2;

			size_t match_len = (size_t)(token & 0x0fU) + 4U;
			if (match_len == 19U) {
				uint8_t s;
				do {
					s = *ip++;
					match_len += s;
				} while (s == 255);
			}

			const uint8_t *match = op - offset;
			if (offset >= 8 && match_len >= 16 &&
			    (((uintptr_t)op | (uintptr_t)match) & 7U) == 0) {
				while (match_len >= 8) {
					*(volatile uint64_t *)op = *(const volatile uint64_t *)match;
					op += 8;
					match += 8;
					match_len -= 8;
				}
			}
			while (match_len--)
				*(volatile uint8_t *)op++ = *(const volatile uint8_t *)match++;
		}
	}

	return (size_t)(op - dst);
}
