#ifndef RESTAURANT_CRC32_H
#define RESTAURANT_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* 首段傳入 0，後續傳入上一段的回傳值。 */
uint32_t crc32_update(uint32_t previous, const void *data, size_t len);

#endif
