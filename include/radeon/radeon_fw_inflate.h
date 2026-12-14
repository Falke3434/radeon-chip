/* SPDX-License-Identifier: MIT */
#ifndef RADEON_FW_INFLATE_H
#define RADEON_FW_INFLATE_H
#include <stddef.h>
#include <stdint.h>
/* Exact-length raw RFC1951 stream. No allocation, no OS or libc calls.
 * CRC32 is checked before the caller can publish the decoded buffer. */
int radeon_fw_inflate(const uint8_t *src, size_t in_len, uint8_t *dst,
                      size_t out_len, uint32_t expected_crc);
#endif
