/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * PicoPass / HID iCLASS stream cipher and key diversification.
 * Based on "Dismantling iClass" (Garcia, de Koning Gans, Verdult, Meriac)
 * and the GPL-3.0 optimized cipher in Proxmark3 / loclass.
 */
#include "picopass.h"
#include "ulc_3des.h"
#include <string.h>

static const uint8_t select_lut[256] = {
    00, 03, 02, 01, 02, 03, 00, 01, 04, 07, 07, 04, 06, 07, 05, 04,
    01, 02, 03, 00, 02, 03, 00, 01, 05, 06, 06, 05, 06, 07, 05, 04,
    06, 05, 04, 07, 04, 05, 06, 07, 06, 05, 05, 06, 04, 05, 07, 06,
    07, 04, 05, 06, 04, 05, 06, 07, 07, 04, 04, 07, 04, 05, 07, 06,
    06, 05, 04, 07, 04, 05, 06, 07, 02, 01, 01, 02, 00, 01, 03, 02,
    03, 00, 01, 02, 00, 01, 02, 03, 07, 04, 04, 07, 04, 05, 07, 06,
    00, 03, 02, 01, 02, 03, 00, 01, 00, 03, 03, 00, 02, 03, 01, 00,
    05, 06, 07, 04, 06, 07, 04, 05, 05, 06, 06, 05, 06, 07, 05, 04,
    02, 01, 00, 03, 00, 01, 02, 03, 06, 05, 05, 06, 04, 05, 07, 06,
    03, 00, 01, 02, 00, 01, 02, 03, 07, 04, 04, 07, 04, 05, 07, 06,
    02, 01, 00, 03, 00, 01, 02, 03, 02, 01, 01, 02, 00, 01, 03, 02,
    03, 00, 01, 02, 00, 01, 02, 03, 03, 00, 00, 03, 00, 01, 03, 02,
    04, 07, 06, 05, 06, 07, 04, 05, 00, 03, 03, 00, 02, 03, 01, 00,
    01, 02, 03, 00, 02, 03, 00, 01, 05, 06, 06, 05, 06, 07, 05, 04,
    04, 07, 06, 05, 06, 07, 04, 05, 04, 07, 07, 04, 06, 07, 05, 04,
    01, 02, 03, 00, 02, 03, 00, 01, 01, 02, 02, 01, 02, 03, 01, 00
};

static inline void opt_successor(const uint8_t *k, picopass_cipher_state_t *s, uint8_t y) {
    uint16_t tt = s->t & 0xC533u;
    tt ^= tt >> 1u;
    tt ^= tt >> 4u;
    tt ^= tt >> 10u;
    tt ^= tt >> 8u;

    s->t = (uint16_t)((s->t >> 1u) | ((tt ^ (s->r >> 7u) ^ (s->r >> 3u)) << 15u));

    uint8_t ob = s->b;
    ob ^= s->b >> 6u;
    ob ^= s->b >> 5u;
    ob ^= s->b >> 4u;

    s->b = (uint8_t)((s->b >> 1u) | ((ob ^ s->r) << 7u));

    uint8_t lut = select_lut[s->r];
    uint8_t sel = (uint8_t)((lut & 0x04u) |
                            ((lut ^ ((tt ^ y) << 1u)) & 0x02u) |
                            ((lut ^ tt) & 0x01u));

    uint8_t r = s->r;
    s->r = (uint8_t)((k[sel] ^ s->b) + s->l);
    s->l = (uint8_t)(s->r + r);
}

static void opt_suc(const uint8_t *k, picopass_cipher_state_t *s, const uint8_t *in,
                    size_t length, bool add32zeros) {
    for (size_t i = 0; i < length; i++) {
        uint8_t head = in[i];
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head); head >>= 1u;
        opt_successor(k, s, head);
    }
    if (add32zeros) {
        for (unsigned i = 0; i < 8u; i++) {
            opt_successor(k, s, 0);
            opt_successor(k, s, 0);
            opt_successor(k, s, 0);
            opt_successor(k, s, 0);
        }
    }
}

static void opt_output(const uint8_t *k, picopass_cipher_state_t *s, uint8_t out[4]) {
    for (unsigned times = 0; times < 4u; times++) {
        uint8_t bout = 0;
        bout |= (uint8_t)((s->r & 0x04u) >> 2u); opt_successor(k, s, 0);
        bout |= (uint8_t)((s->r & 0x04u) >> 1u); opt_successor(k, s, 0);
        bout |= (uint8_t)(s->r & 0x04u);         opt_successor(k, s, 0);
        bout |= (uint8_t)((s->r & 0x04u) << 1u); opt_successor(k, s, 0);
        bout |= (uint8_t)((s->r & 0x04u) << 2u); opt_successor(k, s, 0);
        bout |= (uint8_t)((s->r & 0x04u) << 3u); opt_successor(k, s, 0);
        bout |= (uint8_t)((s->r & 0x04u) << 4u); opt_successor(k, s, 0);
        bout |= (uint8_t)((s->r & 0x04u) << 5u); opt_successor(k, s, 0);
        out[times] = bout;
    }
}

static picopass_cipher_state_t state_start(const uint8_t div_key[8]) {
    picopass_cipher_state_t s = {
        .l = (uint8_t)((div_key[0] ^ 0x4Cu) + 0xECu),
        .r = (uint8_t)((div_key[0] ^ 0x4Cu) + 0x21u),
        .b = 0x4Cu,
        .t = 0xE012u,
    };
    return s;
}

picopass_cipher_state_t picopass_mac_init(const uint8_t cc[8], const uint8_t div_key[8]) {
    picopass_cipher_state_t s = state_start(div_key);
    opt_suc(div_key, &s, cc, 8, false);
    return s;
}

void picopass_do_reader_mac(const uint8_t cc_nr[12], const uint8_t div_key[8], uint8_t mac[4]) {
    picopass_cipher_state_t s = state_start(div_key);
    opt_suc(div_key, &s, cc_nr, 12, false);
    opt_output(div_key, &s, mac);
}

void picopass_do_tag_mac(const uint8_t cc_nr[12], const uint8_t div_key[8], uint8_t mac[4]) {
    picopass_cipher_state_t s = state_start(div_key);
    opt_suc(div_key, &s, cc_nr, 12, true);
    opt_output(div_key, &s, mac);
}

void picopass_do_both_mac_2(picopass_cipher_state_t init, const uint8_t nr[4],
                            uint8_t rmac[4], uint8_t tmac[4], const uint8_t div_key[8]) {
    opt_suc(div_key, &init, nr, 4, false);
    opt_output(div_key, &init, rmac);
    opt_output(div_key, &init, tmac);
}

/* Single-DES ECB via existing ulc_3des (2-key 3DES with K1 == K2 equals single DES). */
static void des_ecb_enc(const uint8_t key8[8], const uint8_t in[8], uint8_t out[8]) {
    ulc_3des_init();
    uint8_t key16[16];
    uint8_t iv[8] = {0};
    memcpy(key16, key8, 8);
    memcpy(key16 + 8, key8, 8);
    ulc_tdes_enc_cbc(out, in, 8, key16, iv);
}

static void des_ecb_dec(const uint8_t key8[8], const uint8_t in[8], uint8_t out[8]) {
    ulc_3des_init();
    uint8_t key16[16];
    uint8_t iv[8] = {0};
    memcpy(key16, key8, 8);
    memcpy(key16 + 8, key8, 8);
    ulc_tdes_dec_cbc(out, in, 8, key16, iv);
}

void picopass_permutekey(const uint8_t key[8], uint8_t dest[8]) {
    for (int i = 0; i < 8; i++) {
        dest[i] = (uint8_t)((((key[7] & (0x80u >> i)) >> (7 - i)) << 7) |
                            (((key[6] & (0x80u >> i)) >> (7 - i)) << 6) |
                            (((key[5] & (0x80u >> i)) >> (7 - i)) << 5) |
                            (((key[4] & (0x80u >> i)) >> (7 - i)) << 4) |
                            (((key[3] & (0x80u >> i)) >> (7 - i)) << 3) |
                            (((key[2] & (0x80u >> i)) >> (7 - i)) << 2) |
                            (((key[1] & (0x80u >> i)) >> (7 - i)) << 1) |
                            (((key[0] & (0x80u >> i)) >> (7 - i)) << 0));
    }
}

void picopass_permutekey_rev(const uint8_t key[8], uint8_t dest[8]) {
    for (int i = 0; i < 8; i++) {
        dest[7 - i] = (uint8_t)((((key[0] & (0x80u >> i)) >> (7 - i)) << 7) |
                                (((key[1] & (0x80u >> i)) >> (7 - i)) << 6) |
                                (((key[2] & (0x80u >> i)) >> (7 - i)) << 5) |
                                (((key[3] & (0x80u >> i)) >> (7 - i)) << 4) |
                                (((key[4] & (0x80u >> i)) >> (7 - i)) << 3) |
                                (((key[5] & (0x80u >> i)) >> (7 - i)) << 2) |
                                (((key[6] & (0x80u >> i)) >> (7 - i)) << 1) |
                                (((key[7] & (0x80u >> i)) >> (7 - i)) << 0));
    }
}

static const uint8_t hash0_pi[35] = {
    0x0F, 0x17, 0x1B, 0x1D, 0x1E, 0x27, 0x2B, 0x2D,
    0x2E, 0x33, 0x35, 0x39, 0x36, 0x3A, 0x3C, 0x47,
    0x4B, 0x4D, 0x4E, 0x53, 0x55, 0x56, 0x59, 0x5A,
    0x5C, 0x63, 0x65, 0x66, 0x69, 0x6A, 0x6C, 0x71,
    0x72, 0x74, 0x78
};

static uint8_t get6(uint64_t c, int n) {
    return (uint8_t)((c >> (42 - 6 * n)) & 0x3Fu);
}

static void put6(uint64_t *c, uint8_t z, int n) {
    uint64_t shift = (uint64_t)(42 - 6 * n);
    *c = (*c & ~(0x3FULL << shift)) | ((uint64_t)(z & 0x3Fu) << shift);
}

static uint64_t ck_rec(int i, int j, uint64_t z) {
    if (i == 1 && j == -1) return z;
    if (j == -1) return ck_rec(i - 1, i - 2, z);
    if (get6(z, i) == get6(z, j)) {
        uint64_t newz = 0;
        for (int c = 0; c < 4; c++) {
            put6(&newz, c == i ? (uint8_t)j : get6(z, c), c);
        }
        return ck_rec(i, j - 1, newz);
    }
    return ck_rec(i, j - 1, z);
}

void picopass_hash0(uint64_t c, uint8_t k[8]) {
    uint64_t swapped = c & 0xFFFF000000000000ULL;
    for (int n = 0; n < 8; n++) {
        put6(&swapped, get6(c, n), 7 - n);
    }
    uint8_t x = (uint8_t)(swapped >> 56);
    uint8_t y = (uint8_t)(swapped >> 48);
    uint64_t zp = 0;
    for (int n = 0; n < 4; n++) {
        put6(&zp, (uint8_t)((get6(swapped, n) % (63 - n)) + n), n);
        put6(&zp, (uint8_t)((get6(swapped, n + 4) % (64 - n)) + n), n + 4);
    }
    uint64_t ck1 = ck_rec(3, 2, zp) & 0x0000FFFFFF000000ULL;
    uint64_t ck2 = ck_rec(3, 2, zp << 24) & 0x0000FFFFFF000000ULL;
    uint64_t zcaret = ck1 | (ck2 >> 24);

    uint8_t p = hash0_pi[x % 35u];
    if (x & 1u) p = (uint8_t)~p;

    /* Permute 8 6-bit elements guided by p from LSB to MSB (tailBit). */
    uint64_t ztilde = 0;
    int l = 0, r = 4;
    for (int step = 0; step < 8; step++) {
        uint8_t val = (p & (1u << step)) ? (uint8_t)(get6(zcaret, l++) + 1u) : get6(zcaret, r++);
        put6(&ztilde, val, step);
    }

    for (int i = 0; i < 8; i++) {
        uint8_t ki = (uint8_t)((y << (7 - i)) & 0x80u);
        uint8_t zti = (uint8_t)(get6(ztilde, i) << 1u);
        uint8_t pi = (uint8_t)((p >> i) & 1u);
        if (ki) {
            ki |= (uint8_t)((~zti) & 0x7Eu);
            ki |= pi;
            ki = (uint8_t)(ki + 1u);
        } else {
            ki |= (uint8_t)(zti & 0x7Eu);
            ki |= (uint8_t)((~pi) & 1u);
        }
        k[i] = ki;
    }
}

static uint8_t rr8(uint8_t v) { return (uint8_t)((v >> 1u) | (v << 7u)); }
static uint8_t rl8(uint8_t v) { return (uint8_t)((v << 1u) | (v >> 7u)); }
static uint8_t swap8(uint8_t v) { return (uint8_t)((v >> 4u) | (v << 4u)); }

void picopass_hash1(const uint8_t csn[8], uint8_t k[8]) {
    k[0] = (uint8_t)(csn[0] ^ csn[1] ^ csn[2] ^ csn[3] ^ csn[4] ^ csn[5] ^ csn[6] ^ csn[7]);
    k[1] = (uint8_t)(csn[0] + csn[1] + csn[2] + csn[3] + csn[4] + csn[5] + csn[6] + csn[7]);
    k[2] = rr8(swap8((uint8_t)(csn[2] + k[1])));
    k[3] = rl8(swap8((uint8_t)(csn[3] + k[0])));
    k[4] = (uint8_t)(~rr8((uint8_t)(csn[4] + k[2])) + 1u);
    k[5] = (uint8_t)(~rl8((uint8_t)(csn[5] + k[3])) + 1u);
    k[6] = rr8((uint8_t)(csn[6] + (k[4] ^ 0x3Cu)));
    k[7] = rl8((uint8_t)(csn[7] + (k[5] ^ 0xC3u)));
    for (int i = 0; i < 8; i++) k[i] &= 0x7Fu;
}

static void des_enc_iclass(const uint8_t ikey[8], const uint8_t in[8], uint8_t out[8]) {
    uint8_t std[8];
    picopass_permutekey_rev(ikey, std);
    des_ecb_enc(std, in, out);
}

static void des_dec_iclass(const uint8_t ikey[8], const uint8_t in[8], uint8_t out[8]) {
    uint8_t std[8];
    picopass_permutekey_rev(ikey, std);
    des_ecb_dec(std, in, out);
}

void picopass_hash2(const uint8_t key64[8], uint8_t out_keytable[128]) {
    uint8_t key_neg[8];
    uint8_t z[8][8], y[8][8], rot[8];
    for (int i = 0; i < 8; i++) key_neg[i] = (uint8_t)~key64[i];
    des_enc_iclass(key64, key_neg, z[0]);
    des_dec_iclass(z[0], key_neg, y[0]);
    for (int i = 1; i < 8; i++) {
        memcpy(rot, key64, 8);
        for (int s = 0; s < i; s++) {
            for (int j = 0; j < 8; j++) rot[j] = rl8(rot[j]);
        }
        des_dec_iclass(rot, z[i - 1], z[i]);
        des_enc_iclass(rot, y[i - 1], y[i]);
    }
    for (int i = 0; i < 8; i++) {
        memcpy(out_keytable + i * 16, y[i], 8);
        memcpy(out_keytable + i * 16 + 8, z[i], 8);
    }
}

void picopass_diversify_key(const uint8_t csn[8], const uint8_t key[8], uint8_t div_key[8]) {
    uint8_t enc[8];
    des_ecb_enc(key, csn, enc);
    uint64_t val = 0;
    for (int i = 0; i < 8; i++) val = (val << 8) | enc[i];
    picopass_hash0(val, div_key);
}

void picopass_calc_div_key(const uint8_t csn[8], const uint8_t key[8], uint8_t div_key[8], bool elite) {
    if (!elite) {
        picopass_diversify_key(csn, key, div_key);
        return;
    }
    uint8_t keytable[128], idx[8], sel[8], sel_p[8];
    picopass_hash2(key, keytable);
    picopass_hash1(csn, idx);
    for (int i = 0; i < 8; i++) sel[i] = keytable[idx[i]];
    picopass_permutekey_rev(sel, sel_p);
    picopass_diversify_key(csn, sel_p, div_key);
}
