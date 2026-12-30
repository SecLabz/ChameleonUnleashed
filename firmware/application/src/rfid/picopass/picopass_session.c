/* SPDX-License-Identifier: GPL-3.0-only */
#include "picopass.h"
#include <string.h>

typedef enum {
    PP_IDLE = 0,
    PP_ACTIVATED,
    PP_SELECTED,
    PP_HALTED,
} picopass_state_e;

static uint8_t *image_mem;
static uint8_t anticoll_csn[8];
static picopass_cipher_state_t state_kd, state_kc;
static bool kd_valid, kc_valid;

static picopass_state_e chip_state;
static uint8_t auth_key; /* 0 = none, 3 = Kd, 4 = Kc */
static bool using_kc;

static picopass_captured_mac_t captured_macs[PICOPASS_MAX_CAPTURED_MACS];
static unsigned captured_count;

static bool is_all_ff(const uint8_t b[8]) {
    for (unsigned i = 0; i < 8u; i++) {
        if (b[i] != 0xFFu) return false;
    }
    return true;
}

static uint8_t pagemode(void) {
    return (uint8_t)((image_mem[8 + 7] & (PICOPASS_FUSE_CRYPT0 | PICOPASS_FUSE_CRYPT1)) >> 3u);
}

static bool read_allowed(uint8_t block) {
    uint8_t pm = pagemode();
    if (pm == PICOPASS_PAGEMODE_NON_SECURE) return true;
    if (block == 3u || block == 4u) return false;
    if (image_mem[8 + 7] & PICOPASS_FUSE_RA) return true;
    if (pm == PICOPASS_PAGEMODE_AUTH_DISABLED) return block < 2u;
    if (image_mem[8 + 7] & PICOPASS_FUSE_FPERS) return block < 5u || auth_key == 3u;
    if (block < 6u) return true;
    if (auth_key == 0u) return false;
    if ((image_mem[8 + 5] & 0x01u) == 0u) return true;
    return auth_key == (block <= image_mem[8 + 0] ? 3u : 4u);
}

bool picopass_image_valid(const uint8_t *image, size_t len) {
    return image && len == PICOPASS_IMAGE_SIZE;
}

bool picopass_session_configure(uint8_t *image) {
    if (!image) return false;
    image_mem = image;
    picopass_rotate_csn(image_mem, anticoll_csn);
    kd_valid = !is_all_ff(image_mem + 3u * 8u);
    kc_valid = !is_all_ff(image_mem + 4u * 8u);
    state_kd = picopass_mac_init(image_mem + 2u * 8u, image_mem + 3u * 8u);
    state_kc = picopass_mac_init(image_mem + 2u * 8u, image_mem + 4u * 8u);
    return true;
}

void picopass_session_save(uint8_t *image) {
    if (image_mem && image && image != image_mem) {
        memcpy(image, image_mem, PICOPASS_IMAGE_SIZE);
    }
}

void picopass_session_init(void) {
    chip_state = PP_IDLE;
    auth_key = 0;
    using_kc = false;
}

void picopass_session_field_lost(void) {
    chip_state = PP_IDLE;
    auth_key = 0;
    using_kc = false;
}

unsigned picopass_session_get_macs(picopass_captured_mac_t *out, unsigned max_count, bool clear) {
    unsigned n = captured_count < max_count ? captured_count : max_count;
    if (out && n) {
        memcpy(out, captured_macs, n * sizeof(picopass_captured_mac_t));
    }
    if (clear) {
        captured_count = 0;
    }
    return n;
}

static void record_mac(const uint8_t nr[4], const uint8_t rmac[4]) {
    unsigned idx = captured_count < PICOPASS_MAX_CAPTURED_MACS
                       ? captured_count++
                       : (PICOPASS_MAX_CAPTURED_MACS - 1u);
    memcpy(captured_macs[idx].csn, image_mem, 8);
    memcpy(captured_macs[idx].cc, image_mem + 2u * 8u, 8);
    memcpy(captured_macs[idx].nr, nr, 4);
    memcpy(captured_macs[idx].mac, rmac, 4);
}

bool picopass_session_handle(const iso15693_frame_t *frame, nfcv_reply_t *response, bool *sof_only) {
    *sof_only = false;
    response->len = 0;
    if (!image_mem || !frame || frame->byte_count == 0) {
        return false;
    }
    const uint8_t *rx = frame->bytes;
    uint16_t len = frame->byte_count;
    uint8_t cmd = rx[0] & 0x0Fu;
    uint8_t options = (uint8_t)(rx[0] >> 4u);

    if (cmd == PICOPASS_CMD_ACTALL && len == 1u) {
        chip_state = PP_ACTIVATED;
        auth_key = 0;
        using_kc = false;
        *sof_only = true;
        return true;
    }

    if (cmd == PICOPASS_CMD_READ_OR_IDENTIFY && len == 1u) {
        if (chip_state == PP_ACTIVATED || chip_state == PP_SELECTED) {
            memcpy(response->bytes, anticoll_csn, 8);
            picopass_append_crc(response->bytes, 8);
            response->len = 10;
            return true;
        }
        return false;
    }

    if (cmd == PICOPASS_CMD_SELECT && len == 9u) {
        if (chip_state == PP_ACTIVATED || chip_state == PP_SELECTED) {
            if (memcmp(rx + 1, anticoll_csn, 8) == 0) {
                memcpy(response->bytes, image_mem, 8);
                picopass_append_crc(response->bytes, 8);
                response->len = 10;
                chip_state = PP_SELECTED;
                return true;
            }
            chip_state = PP_IDLE;
            return false;
        }
        if ((chip_state == PP_HALTED || chip_state == PP_IDLE) &&
            memcmp(rx + 1, image_mem, 8) == 0) {
            memcpy(response->bytes, image_mem, 8);
            picopass_append_crc(response->bytes, 8);
            response->len = 10;
            chip_state = PP_SELECTED;
            return true;
        }
        return false;
    }

    if (chip_state != PP_SELECTED) {
        return false;
    }

    if (cmd == PICOPASS_CMD_HALT && options == 0u && len == 1u) {
        chip_state = PP_HALTED;
        auth_key = 0;
        *sof_only = true;
        return true;
    }

    if (cmd == PICOPASS_CMD_READ_OR_IDENTIFY && len == 4u) {
        if (!picopass_check_crc(rx + 1, 3)) return false;
        uint8_t blk = rx[1] & 0x1Fu;
        if (blk == 3u || blk == 4u || !read_allowed(blk)) {
            memset(response->bytes, 0xFF, 8);
        } else {
            memcpy(response->bytes, image_mem + blk * 8u, 8);
        }
        picopass_append_crc(response->bytes, 8);
        response->len = 10;
        return true;
    }

    if (cmd == PICOPASS_CMD_READ4 && len == 4u) {
        if (!picopass_check_crc(rx + 1, 3)) return false;
        uint8_t start = rx[1] & 0x1Fu;
        for (uint8_t i = 0; i < 4u; i++) {
            uint8_t blk = (uint8_t)((start + i) & 0x1Fu);
            if (blk == 3u || blk == 4u || !read_allowed(blk)) {
                memset(response->bytes + i * 8u, 0xFF, 8);
            } else {
                memcpy(response->bytes + i * 8u, image_mem + blk * 8u, 8);
            }
        }
        picopass_append_crc(response->bytes, 32);
        response->len = 34;
        return true;
    }

    if (cmd == PICOPASS_CMD_READCHECK && len == 2u) {
        uint8_t blk = rx[1] & 0x1Fu;
        using_kc = (rx[0] & 0x10u) != 0u;
        if (blk == 2u) {
            memcpy(response->bytes, image_mem + 2u * 8u, 8);
        } else if (blk == 3u || blk == 4u || !read_allowed(blk)) {
            memset(response->bytes, 0xFF, 8);
        } else {
            memcpy(response->bytes, image_mem + blk * 8u, 8);
        }
        /* READCHECK replies carry NO CRC. */
        response->len = 8;
        return true;
    }

    if (cmd == PICOPASS_CMD_CHECK && len == 9u) {
        const uint8_t *nr = rx + 1;
        const uint8_t *rmac_rx = rx + 5;
        record_mac(nr, rmac_rx);

        bool key_ok = using_kc ? kc_valid : kd_valid;
        const uint8_t *div_key = using_kc ? (image_mem + 4u * 8u) : (image_mem + 3u * 8u);
        picopass_cipher_state_t st = using_kc ? state_kc : state_kd;
        uint8_t expected_rmac[4], tmac[4];
        picopass_do_both_mac_2(st, nr, expected_rmac, tmac, div_key);

        if (key_ok && memcmp(expected_rmac, rmac_rx, 4) != 0) {
            if (using_kc) auth_key = 0;
            return false;
        }
        auth_key = using_kc ? 4u : 3u;
        /* CHECK replies carry NO CRC (4 bytes Tag MAC). */
        memcpy(response->bytes, tmac, 4);
        response->len = 4;
        return true;
    }

    if (cmd == PICOPASS_CMD_PAGESEL && len == 4u) {
        if (!picopass_check_crc(rx + 1, 3)) return false;
        if (rx[1] == 0u) {
            memcpy(response->bytes, image_mem + 1u * 8u, 8);
            picopass_append_crc(response->bytes, 8);
            response->len = 10;
            return true;
        }
        return false;
    }

    return false;
}
