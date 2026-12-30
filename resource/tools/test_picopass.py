"""Host regression checks for PicoPass / HID iCLASS CRC, cipher, diversification, and 2KS session."""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RFID = ROOT / 'firmware/application/src/rfid'


class PicoPassTests(unittest.TestCase):
    def test_picopass_unit_suite(self):
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / 'test_picopass'
            subprocess.run([
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                '-fsanitize=address,undefined',
                '-I', str(RFID),
                '-I', str(RFID / 'crypto'),
                str(ROOT / 'tests/test_picopass.c'),
                str(RFID / 'picopass/picopass_crc.c'),
                str(RFID / 'picopass/picopass_cipher.c'),
                str(RFID / 'picopass/picopass_session.c'),
                str(RFID / 'crypto/ulc_3des.c'),
                '-o', str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
