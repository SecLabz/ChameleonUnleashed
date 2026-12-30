/* SPDX-License-Identifier: GPL-3.0-only */
/* Host unit test for PicoPass CRC-16, cipher, diversification, and 2KS session emulator. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "picopass/picopass.h"
#include "crypto/ulc_3des.h"

int main(void) {
    ulc_3des_init();

    /* 1. CRC-16/iCLASS known vectors (blocks 0, 1, 2, 5). */
    uint8_t b0[] = {0x00, 0, 0}; picopass_append_crc(b0, 1);
    assert(b0[1] == 0x73 && b0[2] == 0x33);
    uint8_t b1[] = {0x01, 0, 0}; picopass_append_crc(b1, 1);
    assert(b1[1] == 0xFA && b1[2] == 0x22);
    uint8_t b2[] = {0x02, 0, 0}; picopass_append_crc(b2, 1);
    assert(b2[1] == 0x61 && b2[2] == 0x10);
    uint8_t b5[] = {0x05, 0, 0}; picopass_append_crc(b5, 1);
    assert(b5[1] == 0xDE && b5[2] == 0x64);
    assert(picopass_check_crc(b5, 3));

    /* 2. Key permutation vector from public Dismantling iClass literature. */
    uint8_t pk_in[8]  = {0x6C, 0x8D, 0x44, 0xF9, 0x2A, 0x2D, 0x01, 0xBF};
    uint8_t pk_exp[8] = {0x8A, 0x0D, 0xB9, 0x88, 0xBB, 0xA7, 0x90, 0xEA};
    uint8_t pk_out[8], pk_back[8];
    picopass_permutekey(pk_in, pk_out);
    assert(memcmp(pk_out, pk_exp, 8) == 0);
    picopass_permutekey_rev(pk_out, pk_back);
    assert(memcmp(pk_back, pk_in, 8) == 0);

    /* 3. hash2 demo vector from public loclass test vector (5B7C62C491C11B39). */
    uint8_t h2_key[8] = {0x5B, 0x7C, 0x62, 0xC4, 0x91, 0xC1, 0x1B, 0x39};
    uint8_t h2_table[128];
    picopass_hash2(h2_key, h2_table);
    uint8_t h2_first16[16] = {0xF1, 0x35, 0x59, 0xA1, 0x0D, 0x5A, 0x26, 0x7F,
                              0x18, 0x60, 0x0B, 0x96, 0x8A, 0xC0, 0x25, 0xC1};
    uint8_t h2_last16[16]  = {0x43, 0x08, 0xA0, 0x2F, 0xFE, 0xB3, 0x26, 0xD7,
                              0x98, 0x0B, 0x34, 0x7B, 0x47, 0x70, 0xA0, 0xAB};
    assert(memcmp(h2_table, h2_first16, 16) == 0);
    assert(memcmp(h2_table + 112, h2_last16, 16) == 0);

    /* 4. Synthetic key diversification + MAC consistency + full 2KS emulator handshake. */
    uint8_t csn[8]      = {0x03, 0x1F, 0xEC, 0x8A, 0xF7, 0xFF, 0x12, 0xE0};
    uint8_t test_key[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint8_t div_key[8];
    picopass_calc_div_key(csn, test_key, div_key, false);

    uint8_t image[PICOPASS_IMAGE_SIZE];
    memset(image, 0xFF, sizeof(image));
    memcpy(image + 0 * 8, csn, 8);
    uint8_t conf[8] = {0x12, 0xFF, 0xFF, 0xFF, 0x7F, 0x1F, 0xFF, 0x3C};
    uint8_t cc[8]   = {0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t blk6[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x34};
    memcpy(image + 1 * 8, conf, 8);
    memcpy(image + 2 * 8, cc, 8);
    memcpy(image + 3 * 8, div_key, 8);
    memcpy(image + 6 * 8, blk6, 8);

    assert(picopass_session_configure(image));
    picopass_session_init();

    iso15693_frame_t f = {0};
    nfcv_reply_t r = {0};
    bool sof = false;

    /* ACTALL -> SOF only */
    f.bytes[0] = 0x0A; f.byte_count = 1;
    assert(picopass_session_handle(&f, &r, &sof) && sof && r.len == 0);

    /* IDENTIFY -> rotated anti-CSN + CRC */
    f.bytes[0] = 0x0C; f.byte_count = 1;
    assert(picopass_session_handle(&f, &r, &sof) && !sof && r.len == 10 && picopass_check_crc(r.bytes, 10));

    /* SELECT -> real CSN + CRC */
    uint8_t anti[8]; memcpy(anti, r.bytes, 8);
    f.bytes[0] = 0x81; memcpy(f.bytes + 1, anti, 8); f.byte_count = 9;
    assert(picopass_session_handle(&f, &r, &sof) && r.len == 10 && memcmp(r.bytes, csn, 8) == 0);

    /* READ(6) before auth -> blocked (0xFF..FF) */
    f.bytes[0] = 0x0C; f.bytes[1] = 6; picopass_append_crc(f.bytes + 1, 1); f.byte_count = 4;
    assert(picopass_session_handle(&f, &r, &sof) && r.len == 10 && r.bytes[0] == 0xFF);

    /* READCHECK(2) -> 8-byte e-Purse (no CRC) */
    f.bytes[0] = 0x88; f.bytes[1] = 2; f.byte_count = 2;
    assert(picopass_session_handle(&f, &r, &sof) && r.len == 8 && memcmp(r.bytes, cc, 8) == 0);

    /* CHECK -> 4-byte Tag MAC (no CRC) */
    uint8_t cc_nr[12], nr[4] = {0x11, 0x22, 0x33, 0x44}, rmac[4], tmac[4];
    memcpy(cc_nr, cc, 8); memcpy(cc_nr + 8, nr, 4);
    picopass_do_reader_mac(cc_nr, div_key, rmac);
    picopass_do_tag_mac(cc_nr, div_key, tmac);
    f.bytes[0] = 0x05; memcpy(f.bytes + 1, nr, 4); memcpy(f.bytes + 5, rmac, 4); f.byte_count = 9;
    assert(picopass_session_handle(&f, &r, &sof) && r.len == 4 && memcmp(r.bytes, tmac, 4) == 0);

    /* READ(6) after auth -> real block 6 */
    f.bytes[0] = 0x0C; f.bytes[1] = 6; picopass_append_crc(f.bytes + 1, 1); f.byte_count = 4;
    assert(picopass_session_handle(&f, &r, &sof) && r.len == 10 && memcmp(r.bytes, blk6, 8) == 0);

    /* Captured MAC log check */
    picopass_captured_mac_t macs[4];
    assert(picopass_session_get_macs(macs, 4, true) == 1);
    assert(memcmp(macs[0].mac, rmac, 4) == 0);

    printf("ALL PICOPASS TESTS PASSED\n");
    return 0;
}
