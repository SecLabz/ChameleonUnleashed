#!/usr/bin/env python3
"""Host CLI for PicoPass / HID iCLASS and backported LF protocols on Chameleon Ultra."""
import argparse
import glob
import struct
import sys
import time
from pathlib import Path

import serial

CMD_CHANGE_MODE = 1001
CMD_SET_ACTIVE_SLOT = 1003
CMD_SET_SLOT_TAG_TYPE = 1004
CMD_SET_SLOT_DATA_DEFAULT = 1005
CMD_SET_SLOT_ENABLE = 1006
CMD_SET_SLOT_TAG_NICK = 1007
CMD_SLOT_SAVE = 1009

CMD_PICOPASS_SCAN = 2320
CMD_PICOPASS_DUMP = 2321
CMD_PICOPASS_RAW = 2322
CMD_PICOPASS_GET_IMAGE = 4330
CMD_PICOPASS_SET_IMAGE = 4331
CMD_PICOPASS_GET_MACS = 4332

CMD_PYRAMID_SCAN = 3021
CMD_PARADOX_SCAN = 3022
CMD_INDALA_SCAN = 3026
CMD_PARADOX_GET_EMU_ID = 5015
CMD_INDALA_GET_EMU_ID = 5017
CMD_PYRAMID_GET_EMU_ID = 5019

TAG_TYPE_PYRAMID = 202
TAG_TYPE_PARADOX = 203
TAG_TYPE_INDALA = 300
TAG_TYPE_PICOPASS = 1510
SENSE_LF = 1
SENSE_HF = 2


def lrc(buf: bytes) -> int:
    return (-sum(buf)) & 0xFF


def encode_frame(cmd: int, status: int = 0, data: bytes = b'') -> bytes:
    hdr = struct.pack('>BBHHH', 0x11, 0xEF, cmd, status, len(data))
    hdr += bytes([lrc(hdr)])
    body = hdr + data
    return body + bytes([lrc(body)])


def find_port() -> str:
    for pattern in ('/dev/cu.usbmodem*', '/dev/ttyACM*'):
        ports = sorted(glob.glob(pattern))
        for port in ports:
            try:
                with serial.Serial(port, 115200, timeout=0.05) as ser:
                    st, _ = xfer(ser, 1000, timeout=0.5)
                    if st == 0x68:
                        return port
            except (OSError, serial.SerialException, TimeoutError):
                pass
    raise SystemExit('No Chameleon Ultra serial port found; pass --port explicitly')


def xfer(ser: serial.Serial, cmd: int, data: bytes = b'', timeout: float = 5.0):
    ser.reset_input_buffer()
    ser.write(encode_frame(cmd, 0, data))
    ser.flush()
    buf = bytearray()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        chunk = ser.read(ser.in_waiting or 1)
        if chunk:
            buf.extend(chunk)
        i = 0
        while i < len(buf):
            if buf[i] != 0x11:
                i += 1
                continue
            if len(buf) - i < 9:
                break
            if buf[i + 1] != 0xEF:
                i += 1
                continue
            if buf[i + 8] != lrc(buf[i:i + 8]):
                i += 1
                continue
            n = struct.unpack('>H', buf[i + 6:i + 8])[0]
            if len(buf) - i < n + 10:
                break
            if buf[i + n + 9] != lrc(buf[i:i + n + 9]):
                i += 1
                continue
            rcmd, rstatus = struct.unpack('>HH', buf[i + 2:i + 6])
            payload = bytes(buf[i + 9:i + 9 + n])
            if rcmd == cmd:
                return rstatus, payload
            i += n + 10
        if i:
            del buf[:i]
    raise TimeoutError(f'Timed out waiting for response to cmd {cmd}')


def load_keyfile(path: Path) -> list[bytes]:
    keys = []
    for raw_line in path.read_text().splitlines():
        line = raw_line.split('#', 1)[0].strip()
        if not line:
            continue
        hex_part = line.split()[0]
        if len(hex_part) == 16:
            try:
                keys.append(bytes.fromhex(hex_part))
            except ValueError:
                pass
    return keys


def decode_conf(conf: bytes) -> str:
    app_limit = conf[0]
    chip_cfg = conf[4]
    mem_cfg = conf[5]
    fuses = conf[7]
    pm = (fuses & 0x18) >> 3
    pm_names = {0: 'non-secure', 1: 'auth-disabled', 2: 'secure-keys-locked', 3: 'secure-keys-modifiable'}
    kb = 16 if (mem_cfg & 0x80) else 2
    books = 2 if (mem_cfg & 0x20) else 1
    pers = 'personalization' if (fuses & 0x80) else 'application'
    return (f'{kb}KS/{books}-book, app_limit={app_limit}, mode={pm_names.get(pm, pm)}, '
            f'state={pers}, chip_cfg=0x{chip_cfg:02X}, mem_cfg=0x{mem_cfg:02X}, fuses=0x{fuses:02X}')


def decode_credential(mem: bytes) -> str:
    blk6 = mem[6 * 8:7 * 8]
    blk7 = mem[7 * 8:8 * 8]
    if blk6[0] == 0x30:
        return f'SIO detected (ASN.1 tag 0x30, len={blk6[1]} bytes)'
    w = int.from_bytes(blk7, 'big')
    if w != 0 and w != 0xFFFFFFFFFFFFFFFF:
        if (w >> 26) == 1:
            fc = (w >> 17) & 0xFF
            cn = (w >> 1) & 0xFFFF
            return f'26-bit H10301: FC={fc} Card={cn} (raw=0x{w:016X})'
        return f'Block 6={blk6.hex().upper()} Block 7={blk7.hex().upper()}'
    return 'Empty/unauthenticated application blocks'


def main() -> None:
    p = argparse.ArgumentParser(description='PicoPass / HID iCLASS and LF helper for Chameleon Ultra')
    p.add_argument('--port', default=None, help='Serial port (auto-detected when omitted)')
    sub = p.add_subparsers(dest='cmd', required=True)
    sub.add_parser('scan', help='Identify a PicoPass / HID iCLASS card (CSN, config, e-Purse, AIA)')
    pd = sub.add_parser('dump', help='Authenticate (with --key or --keyfile) and dump a 2KS PicoPass card')
    pd.add_argument('--key', help='8-byte (16-hex-char) key')
    pd.add_argument('--keyfile', type=Path, help='Dictionary file of 16-hex-char keys (e.g. Proxmark3 .dic)')
    pd.add_argument('--elite', action='store_true', help='Use Elite key diversification')
    pd.add_argument('--raw', action='store_true', help='Key is already diversified')
    pd.add_argument('--credit', action='store_true', help='Authenticate with credit key (Kc)')
    pd.add_argument('--save', type=Path, help='Save 256-byte image to file')
    pd.add_argument('--slot', type=int, help='Also write image into 1-based Chameleon slot (1..8)')
    pd.add_argument('--nick', default='PicoPass', help='Slot HF nickname when --slot is set')
    pr = sub.add_parser('raw', help='Send raw 1-of-4 bytes without auto-CRC')
    pr.add_argument('hexdata')
    pr.add_argument('--sof', action='store_true', help='Expect SOF-only reply (e.g. ACTALL 0A)')
    pm = sub.add_parser('macs', help='Read reader MACs captured during PicoPass emulation')
    pm.add_argument('--clear', action='store_true')
    pl = sub.add_parser('load-slot', help='Load a saved 256-byte PicoPass dump into a slot')
    pl.add_argument('slot', type=int)
    pl.add_argument('file', type=Path)
    pl.add_argument('--nick', default='PicoPass')
    sub.add_parser('verify-slot', help='Read back a PicoPass slot image').add_argument('slot', type=int)
    sub.add_parser('self-test', help='Smoke-test Indala, Paradox, and Pyramid LF commands')
    args = p.parse_args()

    port = args.port or find_port()
    with serial.Serial(port, 115200, timeout=0.05) as ser:
        if args.cmd in ('scan', 'dump', 'raw'):
            st, _ = xfer(ser, CMD_CHANGE_MODE, bytes([1]))
            if st != 0x68:
                print(f'Warning: set reader mode status=0x{st:02X}')

        if args.cmd == 'scan':
            st, data = xfer(ser, CMD_PICOPASS_SCAN, b'', timeout=8.0)
            if st != 0x00 or len(data) != 33:
                print(f'SCAN failed: status=0x{st:02X}, len={len(data)}')
                sys.exit(1)
            flags = data[0]
            csn, conf, epurse, aia = data[1:9], data[9:17], data[17:25], data[25:33]
            print(f'PicoPass / HID iCLASS FOUND (flags=0x{flags:02X})')
            print(f'  CSN    (blk 0): {csn.hex(" ").upper()}')
            if flags & 0x02:
                print(f'  Config (blk 1): {conf.hex(" ").upper()}  [{decode_conf(conf)}]')
            if flags & 0x04:
                print(f'  ePurse (blk 2): {epurse.hex(" ").upper()}')
            if flags & 0x08:
                print(f'  AIA    (blk 5): {aia.hex(" ").upper()}')

        elif args.cmd == 'dump':
            keys: list[bytes] = []
            if args.key:
                key = bytes.fromhex(args.key)
                if len(key) != 8:
                    raise SystemExit('--key must be 8 bytes (16 hex chars)')
                keys.append(key)
            if args.keyfile:
                keys.extend(load_keyfile(args.keyfile))

            mode = (1 if args.elite else 0) | (2 if args.raw else 0) | (4 if args.credit else 0)
            batches = [keys[i:i + 16] for i in range(0, len(keys), 16)] if keys else [[]]
            result = None
            matched_global = -1
            for b_idx, batch in enumerate(batches):
                payload = (bytes([mode]) + b''.join(batch)) if batch else b''
                st, data = xfer(ser, CMD_PICOPASS_DUMP, payload, timeout=15.0)
                if st != 0x00 or len(data) != 266:
                    print(f'DUMP failed: status=0x{st:02X}, len={len(data)}')
                    sys.exit(1)
                result = data
                if data[0] & 0x03:
                    if data[0] & 0x01:
                        matched_global = b_idx * 16 + data[1]
                    break

            assert result is not None
            flags = result[0]
            div_key = result[2:10]
            mem = result[10:266]
            auth_str = 'OK' if (flags & 1) else ('NON-SEC' if (flags & 2) else 'UNAUTHENTICATED')
            print(f'PicoPass DUMP (flags=0x{flags:02X}, auth={auth_str}, key_idx={matched_global})')
            print(f'  CSN    : {mem[0:8].hex(" ").upper()}')
            print(f'  Config : {mem[8:16].hex(" ").upper()}  [{decode_conf(mem[8:16])}]')
            print(f'  DivKey : {div_key.hex(" ").upper()}')
            print(f'  Cred   : {decode_credential(mem)}')
            for b in range(32):
                blk = mem[b * 8:(b + 1) * 8]
                print(f'  [{b:02d}] {blk.hex(" ").upper()}')
            if args.save:
                args.save.write_bytes(mem)
                print(f'Saved 256-byte image to {args.save}')
            if args.slot:
                slot0 = args.slot - 1
                xfer(ser, CMD_CHANGE_MODE, bytes([0]))
                xfer(ser, CMD_SET_ACTIVE_SLOT, bytes([slot0]))
                xfer(ser, CMD_SET_SLOT_TAG_TYPE, struct.pack('>BH', slot0, TAG_TYPE_PICOPASS))
                xfer(ser, CMD_SET_SLOT_DATA_DEFAULT, struct.pack('>BH', slot0, TAG_TYPE_PICOPASS))
                xfer(ser, CMD_SET_SLOT_ENABLE, bytes([slot0, SENSE_HF, 1]))
                st2, _ = xfer(ser, CMD_PICOPASS_SET_IMAGE, mem)
                if args.nick:
                    xfer(ser, CMD_SET_SLOT_TAG_NICK, bytes([slot0, SENSE_HF]) + args.nick.encode()[:32])
                st3, _ = xfer(ser, CMD_SLOT_SAVE, b'')
                print(f'Loaded into slot {args.slot} (TAG_TYPE_PICOPASS): set=0x{st2:02X} save=0x{st3:02X}')

        elif args.cmd == 'raw':
            raw = bytes.fromhex(args.hexdata)
            st, data = xfer(ser, CMD_PICOPASS_RAW, bytes([1 if args.sof else 0]) + raw, timeout=5.0)
            print(f'status=0x{st:02X} len={len(data)} data={data.hex(" ").upper()}')

        elif args.cmd == 'macs':
            st, data = xfer(ser, CMD_PICOPASS_GET_MACS, bytes([1 if args.clear else 0]))
            if st != 0x68:
                print(f'GET_MACS failed: status=0x{st:02X}')
                sys.exit(1)
            cnt = data[0]
            print(f'Captured reader MACs: {cnt}')
            for i in range(cnt):
                rec = data[1 + i * 24:1 + (i + 1) * 24]
                print(f'  [{i}] CSN={rec[0:8].hex()} CC={rec[8:16].hex()} NR={rec[16:20].hex()} MAC={rec[20:24].hex()}')

        elif args.cmd == 'load-slot':
            mem = args.file.read_bytes()
            if len(mem) != 256:
                raise SystemExit('PicoPass 2KS image must be exactly 256 bytes')
            slot0 = args.slot - 1
            xfer(ser, CMD_CHANGE_MODE, bytes([0]))
            xfer(ser, CMD_SET_ACTIVE_SLOT, bytes([slot0]))
            xfer(ser, CMD_SET_SLOT_TAG_TYPE, struct.pack('>BH', slot0, TAG_TYPE_PICOPASS))
            xfer(ser, CMD_SET_SLOT_DATA_DEFAULT, struct.pack('>BH', slot0, TAG_TYPE_PICOPASS))
            xfer(ser, CMD_SET_SLOT_ENABLE, bytes([slot0, SENSE_HF, 1]))
            st2, _ = xfer(ser, CMD_PICOPASS_SET_IMAGE, mem)
            if args.nick:
                xfer(ser, CMD_SET_SLOT_TAG_NICK, bytes([slot0, SENSE_HF]) + args.nick.encode()[:32])
            st3, _ = xfer(ser, CMD_SLOT_SAVE, b'')
            print(f'Loaded {args.file} into slot {args.slot}: set=0x{st2:02X} save=0x{st3:02X}')

        elif args.cmd == 'verify-slot':
            slot0 = args.slot - 1
            xfer(ser, CMD_CHANGE_MODE, bytes([0]))
            xfer(ser, CMD_SET_ACTIVE_SLOT, bytes([slot0]))
            st, img = xfer(ser, CMD_PICOPASS_GET_IMAGE)
            print(f'Slot {args.slot} GET_IMAGE: status=0x{st:02X} len={len(img)}')
            if st == 0x68 and len(img) == 256:
                print(f'  CSN    : {img[0:8].hex(" ").upper()}')
                print(f'  Config : {img[8:16].hex(" ").upper()}  [{decode_conf(img[8:16])}]')
                print(f'  DivKey : {img[24:32].hex(" ").upper()}')

        elif args.cmd == 'self-test':
            slot0 = 7
            xfer(ser, CMD_CHANGE_MODE, bytes([0]))
            xfer(ser, CMD_SET_ACTIVE_SLOT, bytes([slot0]))
            for name, ttype, get_cmd, exp_len in [
                ('INDALA', TAG_TYPE_INDALA, CMD_INDALA_GET_EMU_ID, 8),
                ('PARADOX', TAG_TYPE_PARADOX, CMD_PARADOX_GET_EMU_ID, 6),
                ('PYRAMID', TAG_TYPE_PYRAMID, CMD_PYRAMID_GET_EMU_ID, 16),
            ]:
                s1, _ = xfer(ser, CMD_SET_SLOT_TAG_TYPE, struct.pack('>BH', slot0, ttype))
                s2, _ = xfer(ser, CMD_SET_SLOT_DATA_DEFAULT, struct.pack('>BH', slot0, ttype))
                s3, _ = xfer(ser, CMD_SET_SLOT_ENABLE, bytes([slot0, SENSE_LF, 1]))
                s4, val = xfer(ser, get_cmd)
                ok = (s1 == 0x68 and s2 == 0x68 and s3 == 0x68 and s4 == 0x68 and len(val) == exp_len)
                print(f'  LF {name:8s} slot-test: {"PASS" if ok else "FAIL"} (data={val.hex()})')
            xfer(ser, CMD_SET_SLOT_ENABLE, bytes([slot0, SENSE_LF, 0]))
            xfer(ser, CMD_CHANGE_MODE, bytes([1]))
            for name, scmd in [('INDALA', CMD_INDALA_SCAN), ('PARADOX', CMD_PARADOX_SCAN), ('PYRAMID', CMD_PYRAMID_SCAN)]:
                st, _ = xfer(ser, scmd, timeout=5.0)
                print(f'  LF {name:8s} scan-cmd : {"PASS" if st in (0x40, 0x41) else "FAIL"} (status=0x{st:02X})')


if __name__ == '__main__':
    main()
