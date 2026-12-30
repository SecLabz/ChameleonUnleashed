# Experimental PicoPass / HID iCLASS & LF Protocol Support

Chameleon Unleashed includes experimental **13.56 MHz PicoPass / HID iCLASS** support and backports of the newer **125 kHz LF** protocols from upstream [RfidResearchGroup/ChameleonUltra](https://github.com/RfidResearchGroup/ChameleonUltra) for the Chameleon Ultra.

> **Disclaimer:** Provided for authorized security research, education, and testing on your own hardware and credentials only. No proprietary master keys are embedded in this firmware or repository.

## Overview

### 1. Experimental PicoPass / HID iCLASS (13.56 MHz, ISO 15693-2 mode)
Reuses ChameleonUnleashed's software NFC-V PHY (`rc522_raw` I/Q ADC sampling + `HF_ANT_SEL` 423.75 kHz load modulation):
- **Reader (`firmware/application/src/rfid/reader/hf/picopass_reader.c`):**
  - `DATA_CMD_PICOPASS_SCAN` (`2320`): `ACTALL` → `IDENTIFY` → `SELECT` → Config, e-Purse, AIA.
  - `DATA_CMD_PICOPASS_DUMP` (`2321`): Authenticates using caller-supplied keys (standard, Elite, raw diversified, or credit key Kc; up to 16 keys per call) and dumps all 32 blocks (2KS).
  - `DATA_CMD_PICOPASS_RAW` (`2322`): Raw 1-of-4 frame exchange without automatic ISO 15693 CRC.
- **Emulator (`TAG_TYPE_PICOPASS = 1510`, `firmware/application/src/rfid/picopass/`):**
  - Full 2KS (256-byte) slot storage in FDS flash (`DATA_CMD_PICOPASS_GET_IMAGE = 4330`, `DATA_CMD_PICOPASS_SET_IMAGE = 4331`).
  - Handles `ACTALL` (SOF-only), `IDENTIFY`, `SELECT`, `READ`, `READ4`, `READCHECK`, `CHECK`, `PAGESEL`, and `HALT`.
  - Records reader `CHECK` challenges/MACs in a 4-entry ring buffer (`DATA_CMD_PICOPASS_GET_MACS = 4332`) for offline key-recovery research.

**Verification status:**
- **Reader (`scan` / `dump` / auth):** Verified live on physical PicoPass 2KS hardware.
- **Crypto / CRC / session state machine:** Verified via host unit tests (`tests/test_picopass.c`) and FDS slot persistence round-trips.
- **Physical wall-reader emulation:** Experimental — currently uses 100% ASK `NFCT->FIELDPRESENT` reception; readers using shallow 10% ASK modulation may require porting reception to the passive RC522 ADC path (similar to `nfc_st25tb_radio.c`).

### 2. Backported LF protocols + shared PWM buffer
Backported from `RfidResearchGroup/ChameleonUltra` with upstream-compatible tag type and command IDs:
- **Indala** (`TAG_TYPE_INDALA = 300`, `3026`/`3027`/`5016`/`5017`)
- **Farpointe / Pyramid** (`TAG_TYPE_FARPOINTE_PYRAMID = 202`, `3021`/`5018`/`5019`)
- **Paradox** (`TAG_TYPE_PARADOX = 203`, `3022`/`3023`/`5014`/`5015`)
- Consolidated all LF PWM sequence buffers into one shared 8 KiB `lf_shared_pwm_seq_vals` buffer (`protocols.h` / `lf_tag_em.c`), saving ~9.2 KiB of static RAM so total BSS remains smaller than upstream v2.2.0.

## Quick usage

```bash
# Run host unit tests for PicoPass CRC, cipher, diversification, and emulator
cc -Wall -Wextra -Werror \
  -Ifirmware/application/src/rfid -Ifirmware/application/src/rfid/crypto \
  tests/test_picopass.c \
  firmware/application/src/rfid/picopass/picopass_crc.c \
  firmware/application/src/rfid/picopass/picopass_cipher.c \
  firmware/application/src/rfid/picopass/picopass_session.c \
  firmware/application/src/rfid/crypto/ulc_3des.c \
  -o /tmp/test_picopass && /tmp/test_picopass

# Build application + recovery firmware (Arm GNU Toolchain 12.2.rel1)
make -C firmware/application -j8 GNU_INSTALL_ROOT=/path/to/arm-none-eabi/bin/
make -C firmware/recovery -j8 GNU_INSTALL_ROOT=/path/to/arm-none-eabi/bin/

# Package signed Nordic DFU application ZIP (no nrfutil required; needs cryptography)
python3 resource/tools/make_dfu.py firmware/objects/chameleon-unleashed-app.zip

# Scan or dump a PicoPass card with your own key or Proxmark3-format key dictionary
python3 software/script/picopass_cli.py scan
python3 software/script/picopass_cli.py dump --keyfile /path/to/keys.dic --save card.bin --slot 1
python3 software/script/picopass_cli.py macs
```

## License & Attribution

GPL-3.0-only. Built on [SecLabz/ChameleonUnleashed](https://github.com/SecLabz/ChameleonUnleashed) and [RfidResearchGroup/ChameleonUltra](https://github.com/RfidResearchGroup/ChameleonUltra), with PicoPass cipher and key-diversification algorithms derived from *"Dismantling iClass"* and the GPL-3.0 [Proxmark3](https://github.com/RfidResearchGroup/proxmark3) project.
