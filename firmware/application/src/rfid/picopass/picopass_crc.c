/* SPDX-License-Identifier: GPL-3.0-only */
#include "picopass.h"

/* Reflected CRC-16/iCLASS matching Proxmark3 crc16_iclass (poly 0x8408, init 0xE012, xorout 0x0000). */
uint16_t picopass_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0xE012u;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8u; b++) {
            if (crc & 1u) {
                crc = (crc >> 1u) ^ 0x8408u;
            } else {
                crc >>= 1u;
            }
        }
    }
    return crc;
}

void picopass_append_crc(uint8_t *data, size_t len) {
    uint16_t crc = picopass_crc16(data, len);
    data[len] = (uint8_t)(crc & 0xFFu);
    data[len + 1] = (uint8_t)(crc >> 8u);
}

bool picopass_check_crc(const uint8_t *data, size_t len) {
    if (len < PICOPASS_CRC_SIZE) {
        return false;
    }
    uint16_t crc = picopass_crc16(data, len - PICOPASS_CRC_SIZE);
    return data[len - 2] == (uint8_t)(crc & 0xFFu) &&
           data[len - 1] == (uint8_t)(crc >> 8u);
}

void picopass_rotate_csn(const uint8_t csn[8], uint8_t anticoll[8]) {
    for (unsigned i = 0; i < 8u; i++) {
        anticoll[i] = (uint8_t)((csn[i] >> 3u) | (csn[(i + 1u) & 7u] << 5u));
    }
}
