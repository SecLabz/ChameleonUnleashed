/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iso15693/frame.h"
#include "iso15693/reply.h"

#define PICOPASS_BLOCK_SIZE 8u
#define PICOPASS_2KS_BLOCKS 32u
#define PICOPASS_IMAGE_SIZE (PICOPASS_2KS_BLOCKS * PICOPASS_BLOCK_SIZE)
#define PICOPASS_CRC_SIZE 2u

/* PicoPass / HID iCLASS command low nibbles (ISO 15693-2 mode). */
#define PICOPASS_CMD_HALT             0x00u
#define PICOPASS_CMD_SELECT           0x01u
#define PICOPASS_CMD_PAGESEL          0x04u
#define PICOPASS_CMD_CHECK            0x05u
#define PICOPASS_CMD_READ4            0x06u
#define PICOPASS_CMD_UPDATE           0x07u
#define PICOPASS_CMD_READCHECK        0x08u
#define PICOPASS_CMD_ACTALL           0x0Au
#define PICOPASS_CMD_READ_OR_IDENTIFY 0x0Cu

/* Fuses in Configuration block byte 7 (block 1, offset 7). */
#define PICOPASS_FUSE_FPERS  0x80u
#define PICOPASS_FUSE_CRYPT1 0x10u
#define PICOPASS_FUSE_CRYPT0 0x08u
#define PICOPASS_FUSE_RA     0x01u

#define PICOPASS_PAGEMODE_NON_SECURE      0x00u
#define PICOPASS_PAGEMODE_AUTH_DISABLED   0x01u
#define PICOPASS_PAGEMODE_KEYS_LOCKED     0x02u
#define PICOPASS_PAGEMODE_KEYS_MODIFIABLE 0x03u

#define PICOPASS_MAX_CAPTURED_MACS 4u

typedef struct {
    uint8_t l;
    uint8_t r;
    uint8_t b;
    uint16_t t;
} picopass_cipher_state_t;

typedef struct {
    uint8_t csn[8];
    uint8_t cc[8];
    uint8_t nr[4];
    uint8_t mac[4];
} picopass_captured_mac_t;

/* CRC-16/iCLASS: reflected CCITT poly 0x8408, init 0xE012, xorout 0x0BC3. */
uint16_t picopass_crc16(const uint8_t *data, size_t len);
void picopass_append_crc(uint8_t *data, size_t len);
bool picopass_check_crc(const uint8_t *data, size_t len);
void picopass_rotate_csn(const uint8_t csn[8], uint8_t anticoll[8]);

/* PicoPass 64-bit stream cipher & key diversification. */
picopass_cipher_state_t picopass_mac_init(const uint8_t cc[8], const uint8_t div_key[8]);
void picopass_do_reader_mac(const uint8_t cc_nr[12], const uint8_t div_key[8], uint8_t mac[4]);
void picopass_do_tag_mac(const uint8_t cc_nr[12], const uint8_t div_key[8], uint8_t mac[4]);
void picopass_do_both_mac_2(picopass_cipher_state_t init, const uint8_t nr[4],
                            uint8_t rmac[4], uint8_t tmac[4], const uint8_t div_key[8]);
void picopass_permutekey(const uint8_t key[8], uint8_t dest[8]);
void picopass_permutekey_rev(const uint8_t key[8], uint8_t dest[8]);
void picopass_hash0(uint64_t c, uint8_t k[8]);
void picopass_hash1(const uint8_t csn[8], uint8_t k[8]);
void picopass_hash2(const uint8_t key64[8], uint8_t out_keytable[128]);
void picopass_diversify_key(const uint8_t csn[8], const uint8_t key[8], uint8_t div_key[8]);
void picopass_calc_div_key(const uint8_t csn[8], const uint8_t key[8], uint8_t div_key[8], bool elite);

/* PicoPass 2KS slot emulator + passive reader MAC capture (loclass). */
bool picopass_image_valid(const uint8_t *image, size_t len);
bool picopass_session_configure(uint8_t *image);
void picopass_session_save(uint8_t *image);
void picopass_session_init(void);
void picopass_session_field_lost(void);
bool picopass_session_handle(const iso15693_frame_t *frame, nfcv_reply_t *response, bool *sof_only);
unsigned picopass_session_get_macs(picopass_captured_mac_t *out, unsigned max_count, bool clear);
