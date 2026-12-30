/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stddef.h>
#include <stdint.h>

/*
 * DATA_CMD_PICOPASS_SCAN (2320):
 *   Request:  0 bytes
 *   Response: 33 bytes: [flags(1B), csn(8B), conf(8B), epurse(8B), aia(8B)]
 *             flags: bit0=CSN, bit1=CONF, bit2=EPURSE, bit3=AIA, bit4=NON_SECURE
 *
 * DATA_CMD_PICOPASS_DUMP (2321):
 *   Request:  0 bytes (non-secure read or unauthenticated header-only dump)
 *          or 1 + 8*N bytes (1 <= N <= 16): [mode(1B), key_0(8B), ..., key_{N-1}(8B)]
 *             mode bit0=elite, bit1=raw_div_key, bit2=credit_key(Kc)
 *   Response: 266 bytes: [flags(1B), matched_key_idx(1B), div_key(8B), mem(256B)]
 *             flags: bit0=auth_ok, bit1=non_secure, bit2=elite_used, bit3=credit_key
 *
 * DATA_CMD_PICOPASS_RAW (2322):
 *   Request:  [flags(1B), tx_bytes(1..22B)]
 *             flags bit0=expect_sof_only
 *   Response: raw decoded bytes (0 bytes if SOF-only matched)
 */
uint16_t picopass_reader_command(uint16_t command, uint16_t length, const uint8_t *data,
                                 uint8_t *output, size_t capacity, uint16_t *size);
