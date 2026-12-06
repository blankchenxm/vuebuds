#pragma once
#include <stddef.h>
#include <stdint.h>

// CRC-32 (IEEE), the same value as Zephyr's crc32_ieee_update(crc, p, n); faster (slice-by-8, hub #160).
uint32_t crc32Fast(uint32_t crc, const uint8_t *p, size_t n);
