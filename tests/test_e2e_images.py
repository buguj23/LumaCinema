#!/usr/bin/env python3
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest
import urllib.request
import zlib

SPEC = importlib.util.spec_from_file_location("verify_e2e", Path(__file__).with_name("verify_e2e.py"))
E2E = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(E2E)


def write_png(path, width, height, channels, pixels):
    def chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))

    header = struct.pack(">IIBBBBB", width, height, 8, 6 if channels == 4 else 2, 0, 0, 0)
    stride = width * channels
    scanlines = b"".join(b"\0" + pixels[offset:offset + stride] for offset in range(0, len(pixels), stride))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                     + chunk(b"IDAT", zlib.compress(scanlines)) + chunk(b"IEND", b""))


class CalibrationImageTests(unittest.TestCase):
    def test_channel_logo_is_served_from_the_local_fixture(self):
        server, port = E2E.start_mock_remote_server()
        try:
            opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
            with opener.open(f"http://127.0.0.1:{port}/channel.svg", timeout=2) as response:
                payload = response.read()
                self.assertEqual(response.headers["Content-Type"], "image/svg+xml")
                self.assertEqual(int(response.headers["Content-Length"]), len(payload))
                self.assertEqual(payload, (E2E.ROOT / "packaging/io.github.buguj23.LumaCinema.svg").read_bytes())
        finally:
            server.shutdown()
            server.server_close()

    def test_rgb_and_rgba_uniform_images_round_trip(self):
        for channels in (3, 4):
            with self.subTest(channels=channels), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "calibration.png"
                pixel = bytes((75, 86, 104, 255)[:channels])
                pixels = pixel * (64 * 64)
                write_png(path, 64, 64, channels, pixels)
                self.assertEqual(E2E.read_png_pixels(path), (64, 64, channels, bytearray(pixels)))
                E2E.assert_flat_calibration_frame(path)
                self.assertEqual(E2E.read_png_crimson_ratio(path), 0.0)

    def test_black_comb_corruption_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "corrupted.png"
            pixels = bytearray(bytes((75, 86, 104)) * (128 * 80))
            for row in range(16, 40):
                for column in range(13, 45, 4):
                    offset = (row * 128 + column) * 3
                    pixels[offset:offset + 3] = b"\0\0\0"
            write_png(path, 128, 80, 3, pixels)
            with self.assertRaisesRegex(AssertionError, "Nonuniform calibration panel"):
                E2E.assert_flat_calibration_frame(path)

    def test_separate_uniform_panels_may_have_different_brightness(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "split.png"
            row = bytes((75, 86, 104)) * 32 + bytes((95, 106, 124)) * 32
            write_png(path, 64, 64, 3, row * 64)
            E2E.assert_flat_calibration_frame(path)


if __name__ == "__main__":
    unittest.main()
