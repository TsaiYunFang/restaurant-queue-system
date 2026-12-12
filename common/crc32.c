#include "crc32.h"

/* CRC-32/ISO-HDLC，最低位元優先。封包很短，逐位計算即可。 */
uint32_t crc32_update(uint32_t previous, const void *data, size_t len)
{
    const uint8_t *bytes = data;
    uint32_t crc = previous ^ UINT32_MAX;
    for (size_t i = 0; i < len; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
    }
    return crc ^ UINT32_MAX;
}
