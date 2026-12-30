/* SPDX-License-Identifier: GPL-3.0-only */
#include "picopass_reader.h"
#include "hf_radio.h"
#include "picopass/picopass.h"
#include "app_status.h"
#include "bsp_wdt.h"
#include "data_cmd.h"
#include <string.h>

#define PICOPASS_MAX_KEYS_PER_DUMP 16u

static uint16_t pp_select(uint8_t csn[8], uint8_t conf[8], uint8_t epurse[8],
                          uint8_t aia[8], uint8_t *flags_out, bool use_credit) {
    uint8_t reply[24];
    size_t rlen = 0;
    uint8_t flags = 0;

    /* 1. ACTALL (0x0A) -> card responds with SOF only (continue to IDENTIFY even if weak). */
    const uint8_t actall[1] = {PICOPASS_CMD_ACTALL};
    hf_radio_exchange_raw(actall, 1, true, reply, sizeof(reply), &rlen);

    /* 2. IDENTIFY (0x0C) -> 8B anti-CSN + 2B PicoPass CRC. */
    const uint8_t identify[1] = {PICOPASS_CMD_READ_OR_IDENTIFY};
    uint16_t st = hf_radio_exchange_raw(identify, 1, false, reply, sizeof(reply), &rlen);
    if (st != STATUS_HF_TAG_OK || rlen != 10u || !picopass_check_crc(reply, 10u)) {
        /* Retry ACTALL + IDENTIFY once in case first wake was during carrier ramp. */
        hf_radio_exchange_raw(actall, 1, true, reply, sizeof(reply), &rlen);
        st = hf_radio_exchange_raw(identify, 1, false, reply, sizeof(reply), &rlen);
        if (st != STATUS_HF_TAG_OK || rlen != 10u || !picopass_check_crc(reply, 10u)) {
            return STATUS_HF_TAG_NO;
        }
    }

    /* 3. SELECT (0x81 + 8B anti-CSN) -> 8B real CSN + 2B PicoPass CRC. */
    uint8_t sel[9];
    sel[0] = 0x80u | PICOPASS_CMD_SELECT;
    memcpy(sel + 1, reply, 8);
    st = hf_radio_exchange_raw(sel, sizeof(sel), false, reply, sizeof(reply), &rlen);
    if (st != STATUS_HF_TAG_OK || rlen != 10u || !picopass_check_crc(reply, 10u)) {
        return STATUS_HF_TAG_NO;
    }
    memcpy(csn, reply, 8);
    flags |= 0x01u;

    /* 4. READ(1) Configuration block -> 8B + 2B CRC. */
    uint8_t rd[4] = {PICOPASS_CMD_READ_OR_IDENTIFY, 0x01u, 0, 0};
    picopass_append_crc(rd + 1, 1);
    st = hf_radio_exchange_raw(rd, sizeof(rd), false, reply, sizeof(reply), &rlen);
    if (st != STATUS_HF_TAG_OK || rlen != 10u || !picopass_check_crc(reply, 10u)) {
        *flags_out = flags;
        return STATUS_HF_TAG_OK;
    }
    memcpy(conf, reply, 8);
    flags |= 0x02u;

    uint8_t pm = (uint8_t)((conf[7] & (PICOPASS_FUSE_CRYPT0 | PICOPASS_FUSE_CRYPT1)) >> 3u);
    if (pm == PICOPASS_PAGEMODE_NON_SECURE) {
        flags |= 0x10u;
        /* Non-secure card: AIA is in block 2. */
        rd[1] = 0x02u;
        picopass_append_crc(rd + 1, 1);
        st = hf_radio_exchange_raw(rd, sizeof(rd), false, reply, sizeof(reply), &rlen);
        if (st == STATUS_HF_TAG_OK && rlen == 10u && picopass_check_crc(reply, 10u)) {
            memcpy(aia, reply, 8);
            flags |= 0x08u;
        }
    } else {
        /* Secure card: AIA in block 5, e-Purse via READCHECK block 2. */
        rd[1] = 0x05u;
        picopass_append_crc(rd + 1, 1);
        st = hf_radio_exchange_raw(rd, sizeof(rd), false, reply, sizeof(reply), &rlen);
        if (st == STATUS_HF_TAG_OK && rlen == 10u && picopass_check_crc(reply, 10u)) {
            memcpy(aia, reply, 8);
            flags |= 0x08u;
        }
        uint8_t rc[2] = {(uint8_t)((use_credit ? 0x10u : 0x80u) | PICOPASS_CMD_READCHECK), 0x02u};
        st = hf_radio_exchange_raw(rc, sizeof(rc), false, reply, sizeof(reply), &rlen);
        if (st == STATUS_HF_TAG_OK && rlen == 8u) {
            memcpy(epurse, reply, 8);
            flags |= 0x04u;
        }
    }
    *flags_out = flags;
    return STATUS_HF_TAG_OK;
}

static bool pp_auth(const uint8_t epurse[8], const uint8_t div_key[8], bool use_credit, bool send_readcheck) {
    uint8_t reply[24];
    size_t rlen = 0;
    uint8_t cc[8];
    if (send_readcheck) {
        uint8_t rc[2] = {(uint8_t)((use_credit ? 0x10u : 0x80u) | PICOPASS_CMD_READCHECK), 0x02u};
        uint16_t st = hf_radio_exchange_raw(rc, sizeof(rc), false, reply, sizeof(reply), &rlen);
        if (st != STATUS_HF_TAG_OK || rlen != 8u) {
            return false;
        }
        memcpy(cc, reply, 8);
    } else {
        memcpy(cc, epurse, 8);
    }

    uint8_t cc_nr[12];
    static const uint8_t nr[4] = {0x01u, 0x02u, 0x03u, 0x04u};
    memcpy(cc_nr, cc, 8);
    memcpy(cc_nr + 8, nr, 4);

    uint8_t rmac[4], tmac[4];
    picopass_do_reader_mac(cc_nr, div_key, rmac);
    picopass_do_tag_mac(cc_nr, div_key, tmac);

    uint8_t chk[9];
    chk[0] = PICOPASS_CMD_CHECK;
    memcpy(chk + 1, nr, 4);
    memcpy(chk + 5, rmac, 4);
    uint16_t st = hf_radio_exchange_raw(chk, sizeof(chk), false, reply, sizeof(reply), &rlen);
    return st == STATUS_HF_TAG_OK && rlen == 4u && memcmp(reply, tmac, 4) == 0;
}

static bool pp_read_block(uint8_t block, uint8_t out[8]) {
    uint8_t rd[4] = {PICOPASS_CMD_READ_OR_IDENTIFY, block, 0, 0};
    picopass_append_crc(rd + 1, 1);
    uint8_t reply[24];
    size_t rlen = 0;
    for (unsigned attempt = 0; attempt < 2u; attempt++) {
        uint16_t st = hf_radio_exchange_raw(rd, sizeof(rd), false, reply, sizeof(reply), &rlen);
        if (st == STATUS_HF_TAG_OK && rlen == 10u && picopass_check_crc(reply, 10u)) {
            memcpy(out, reply, 8);
            return true;
        }
    }
    return false;
}

uint16_t picopass_reader_command(uint16_t command, uint16_t length, const uint8_t *data,
                                 uint8_t *output, size_t capacity, uint16_t *size) {
    *size = 0;
    if (command == DATA_CMD_PICOPASS_RAW) {
        if (length < 2u || length > 23u || capacity < 24u) {
            return STATUS_PAR_ERR;
        }
        bool sof_only = (data[0] & 0x01u) != 0u;
        size_t rlen = 0;
        uint16_t st = hf_radio_exchange_raw(data + 1, length - 1u, sof_only, output, 24u, &rlen);
        if (st == STATUS_HF_TAG_OK) {
            *size = (uint16_t)rlen;
        }
        return st;
    }

    if (command == DATA_CMD_PICOPASS_SCAN) {
        if (length != 0u || capacity < 33u) {
            return STATUS_PAR_ERR;
        }
        uint8_t csn[8] = {0}, conf[8] = {0}, epurse[8] = {0}, aia[8] = {0};
        uint8_t flags = 0;
        uint16_t st = pp_select(csn, conf, epurse, aia, &flags, false);
        if (st != STATUS_HF_TAG_OK) {
            return st;
        }
        output[0] = flags;
        memcpy(output + 1, csn, 8);
        memcpy(output + 9, conf, 8);
        memcpy(output + 17, epurse, 8);
        memcpy(output + 25, aia, 8);
        *size = 33u;
        return STATUS_HF_TAG_OK;
    }

    if (command == DATA_CMD_PICOPASS_DUMP) {
        bool has_keys = (length >= 9u && ((length - 1u) % 8u) == 0u);
        unsigned key_count = has_keys ? (unsigned)((length - 1u) / 8u) : 0u;
        if ((length != 0u && (!has_keys || key_count > PICOPASS_MAX_KEYS_PER_DUMP)) || capacity < 266u) {
            return STATUS_PAR_ERR;
        }
        uint8_t csn[8] = {0}, conf[8] = {0}, epurse[8] = {0}, aia[8] = {0};
        uint8_t sel_flags = 0;
        bool use_elite = has_keys && ((data[0] & 0x01u) != 0u);
        bool use_raw_div = has_keys && ((data[0] & 0x02u) != 0u);
        bool use_credit = has_keys && ((data[0] & 0x04u) != 0u);

        uint16_t st = pp_select(csn, conf, epurse, aia, &sel_flags, use_credit);
        if (st != STATUS_HF_TAG_OK) {
            return st;
        }

        uint8_t *mem = output + 10;
        memset(mem, 0xFF, PICOPASS_IMAGE_SIZE);
        memcpy(mem + 0u * 8u, csn, 8);
        if (sel_flags & 0x02u) memcpy(mem + 1u * 8u, conf, 8);
        if (sel_flags & 0x04u) memcpy(mem + 2u * 8u, epurse, 8);
        if (sel_flags & 0x08u) {
            memcpy(mem + ((sel_flags & 0x10u) ? 2u : 5u) * 8u, aia, 8);
        }

        uint8_t out_flags = 0;
        uint8_t matched_idx = 0xFFu;
        uint8_t div_key[8];
        memset(div_key, 0xFF, sizeof(div_key));

        if (sel_flags & 0x10u) {
            out_flags |= 0x02u; /* non-secure: no auth required */
        } else if (has_keys && (sel_flags & 0x04u)) {
            for (unsigned k = 0; k < key_count && !hf_radio_expired(); k++) {
                const uint8_t *key_in = data + 1u + k * 8u;
                if (use_raw_div) {
                    memcpy(div_key, key_in, 8);
                } else {
                    picopass_calc_div_key(csn, key_in, div_key, use_elite);
                }
                if (pp_auth(epurse, div_key, use_credit, k != 0u)) {
                    out_flags |= 0x01u;
                    if (use_elite) out_flags |= 0x04u;
                    if (use_credit) out_flags |= 0x08u;
                    matched_idx = (uint8_t)k;
                    break;
                }
                bsp_wdt_feed();
            }
            if (out_flags & 0x01u) {
                memcpy(mem + (use_credit ? 4u : 3u) * 8u, div_key, 8);
            } else {
                memset(div_key, 0xFF, sizeof(div_key));
            }
        }

        if (out_flags & (0x01u | 0x02u)) {
            uint8_t start_blk = (out_flags & 0x02u) ? 0u : 6u;
            for (uint8_t b = start_blk; b < PICOPASS_2KS_BLOCKS && !hf_radio_expired(); b++) {
                if (!pp_read_block(b, mem + b * 8u)) {
                    break;
                }
                bsp_wdt_feed();
            }
        }

        output[0] = out_flags;
        output[1] = matched_idx;
        memcpy(output + 2, div_key, 8);
        *size = 266u;
        return STATUS_HF_TAG_OK;
    }

    return STATUS_INVALID_CMD;
}
