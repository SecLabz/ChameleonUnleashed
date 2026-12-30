#!/usr/bin/env python3
"""Package installation.hex into a signed Nordic Secure DFU application ZIP without nrfutil."""
import hashlib
import json
import sys
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'resource/tools'))
import nordic_update
import project_version
import web_update


def encode_varint(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def field_varint(number: int, value: int) -> bytes:
    return encode_varint((number << 3) | 0) + encode_varint(value)


def field_bytes(number: int, payload: bytes) -> bytes:
    return encode_varint((number << 3) | 2) + encode_varint(len(payload)) + payload


def build_init_packet(app_bin: bytes, app_version: int, key_path: Path) -> bytes:
    sha_le = hashlib.sha256(app_bin).digest()[::-1]
    hash_msg = field_varint(1, 3) + field_bytes(2, sha_le)  # SHA256
    boot_val = field_varint(1, 1) + field_bytes(2, b'')     # VALIDATE_GENERATED_CRC
    init_msg = (
        field_varint(1, app_version)
        + field_varint(2, 0)          # hw_version = 0 (Ultra)
        + field_varint(3, 0x0100)     # sd_req = S140 7.2.0
        + field_varint(4, 0)          # type = APPLICATION (0)
        + field_varint(5, 0)          # sd_size
        + field_varint(6, 0)          # bl_size
        + field_varint(7, len(app_bin))
        + field_bytes(8, hash_msg)
        + field_varint(9, 0)          # is_debug = false
        + field_bytes(10, boot_val)
    )
    cmd_msg = field_varint(1, 1) + field_bytes(2, init_msg)  # OP_INIT
    priv = serialization.load_pem_private_key(key_path.read_bytes(), password=None)
    der_sig = priv.sign(init_msg, ec.ECDSA(hashes.SHA256()))
    r, s = utils.decode_dss_signature(der_sig)
    sig_le = r.to_bytes(32, 'little') + s.to_bytes(32, 'little')
    signed_msg = (
        field_bytes(1, cmd_msg)
        + field_varint(2, 0)          # ECDSA_P256_SHA256
        + field_bytes(3, sig_le)
    )
    return field_bytes(2, signed_msg)


def main() -> None:
    objects = REPO / 'firmware/objects'
    out_zip = Path(sys.argv[1]) if len(sys.argv) > 1 else objects / 'chameleon-unleashed-app.zip'
    web_update.prepare(objects)
    mem = web_update.read_hex(objects / 'installation.hex')
    app_bin = bytes(mem.get(i, web_update.FLASH_ERASED_BYTE) for i in range(web_update.RECOVERY_START, max(mem) + 1))
    app_version = web_update.version_number(project_version.read_version(REPO))
    dat = build_init_packet(app_bin, app_version, REPO / 'resource/dfu_key/chameleon.pem')
    manifest = {
        'manifest': {
            'application': {
                'bin_file': 'application.bin',
                'dat_file': 'application.dat',
            }
        }
    }
    out_zip.parent.mkdir(parents=True, exist_ok=True)
    with ZipFile(out_zip, 'w', ZIP_DEFLATED) as zf:
        zf.writestr('manifest.json', json.dumps(manifest, indent=2) + '\n')
        zf.writestr('application.bin', app_bin)
        zf.writestr('application.dat', dat)
    info = nordic_update.inspect_zip(out_zip.read_bytes(), verify=True)
    print(f'Verified OK: {out_zip} ({len(app_bin)} bytes, sha256={info["application"]["sha256"][:16]}...)')


if __name__ == '__main__':
    main()
