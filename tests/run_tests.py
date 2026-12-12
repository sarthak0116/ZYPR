#!/usr/bin/env python3
"""
End-to-end tests for zypr.

Makes ZIP files with Python's zipfile and zlib (and Info-ZIP's `zip` if it
is installed), runs zypr on them, and compares the extracted files with
the originals byte for byte.

Run:  make test
Set ZYPR=/path/to/binary to test a different build.
Only the Python standard library is used.
"""

import os
import random
import shutil
import struct
import subprocess
import tempfile
import unittest
import zipfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ZYPR = os.environ.get("ZYPR", os.path.join(ROOT, "zypr"))


def run_zypr(*args, cwd=None):
    # The timeout catches a decoder stuck in a loop.
    return subprocess.run([ZYPR, *args], cwd=cwd, capture_output=True, timeout=20)


def sample_files():
    """Files chosen to hit every part of the decoder."""
    rng = random.Random(1234)
    text = b"".join(b"line %d: the quick brown fox jumps over the lazy dog\n" % i
                    for i in range(20000))
    return {
        "empty.txt": b"",
        "hello.txt": b"Hello, zypr!\n",
        "text.txt": text,                       # many dynamic Huffman blocks
        "random.bin": rng.randbytes(200_000),   # incompressible: stored blocks
        "zeros.bin": bytes(1_000_000),          # long, overlapping copies
        "folder/nested/deep.txt": b"deep\n" * 100,
        "unicode-ñame.txt": "héllo wörld\n".encode(),
    }


def deflate_raw(data, level=6, strategy=zlib.Z_DEFAULT_STRATEGY):
    """Raw DEFLATE data, as stored in a ZIP (no zlib header)."""
    c = zlib.compressobj(level, zlib.DEFLATED, -15, 9, strategy)
    return c.compress(data) + c.flush()


def first_block_type(compressed):
    """BTYPE of the first DEFLATE block: bits 1-2 of the first byte."""
    return (compressed[0] >> 1) & 3


def build_zip(entries, comment=b""):
    """
    Write a ZIP by hand, so tests can control every field.

    Each entry is a dict with: name, data, and optionally method (0 or 8),
    compressed (bytes), flags, crc, data_descriptor (bool).
    """
    out = bytearray()
    central = bytearray()
    for e in entries:
        name = e["name"].encode()
        data = e.get("data", b"")
        method = e.get("method", 8)
        compressed = e.get("compressed")
        if compressed is None:
            compressed = deflate_raw(data) if method == 8 else data
        crc = e.get("crc", zlib.crc32(data))
        flags = e.get("flags", 0)
        descriptor = e.get("data_descriptor", False)
        if descriptor:
            flags |= 0x08

        offset = len(out)
        # With a data descriptor the local header leaves CRC and sizes at zero.
        local_crc, local_csize, local_usize = (0, 0, 0) if descriptor else \
            (crc, len(compressed), len(data))
        out += struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, flags, method, 0, 0x21,
                           local_crc, local_csize, local_usize, len(name), 0)
        out += name + compressed
        if descriptor:
            out += struct.pack("<IIII", 0x08074B50, crc, len(compressed), len(data))

        central += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, flags, method,
                               0, 0x21, crc, len(compressed), len(data), len(name),
                               0, 0, 0, 0, 0, offset)
        central += name

    cd_offset = len(out)
    out += central
    out += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries),
                       len(central), cd_offset, len(comment))
    out += comment
    return bytes(out)


class ZyprTestCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="zypr-test-")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def path(self, *parts):
        return os.path.join(self.tmp, *parts)

    def write(self, name, data):
        p = self.path(name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data)
        return p

    def extract(self, archive, out_name="out", expect_ok=True):
        out = self.path(out_name)
        result = run_zypr("-o", out, archive)
        if expect_ok:
            self.assertEqual(result.returncode, 0, result.stderr.decode())
        return out, result

    def assert_files(self, out_dir, files):
        for name, data in files.items():
            with open(os.path.join(out_dir, name), "rb") as f:
                self.assertEqual(f.read(), data, name)


class TestExtract(ZyprTestCase):
    def test_python_zipfile_all_levels(self):
        files = sample_files()
        modes = [(zipfile.ZIP_STORED, None)] + [(zipfile.ZIP_DEFLATED, lvl) for lvl in (0, 1, 6, 9)]
        for method, level in modes:
            with self.subTest(method=method, level=level):
                archive = self.path(f"py-{method}-{level}.zip")
                with zipfile.ZipFile(archive, "w", method, compresslevel=level) as z:
                    for name, data in files.items():
                        z.writestr(name, data)
                out, _ = self.extract(archive, f"out-{method}-{level}")
                self.assert_files(out, files)

    def test_every_block_type(self):
        files = sample_files()
        cases = {
            "fixed": dict(strategy=zlib.Z_FIXED),   # BTYPE 1
            "dynamic": dict(level=9),               # BTYPE 2 (and 0 for random data)
            "stored": dict(level=0),                # BTYPE 0
        }
        for label, options in cases.items():
            with self.subTest(label):
                entries = [{"name": n, "data": d, "compressed": deflate_raw(d, **options)}
                           for n, d in files.items()]
                text = next(e for e in entries if e["name"] == "text.txt")
                expected_type = {"fixed": 1, "dynamic": 2, "stored": 0}[label]
                self.assertEqual(first_block_type(text["compressed"]), expected_type)

                archive = self.write(f"{label}.zip", build_zip(entries))
                out, _ = self.extract(archive, f"out-{label}")
                self.assert_files(out, files)

    def test_random_data_uses_stored_blocks(self):
        data = sample_files()["random.bin"]
        self.assertEqual(first_block_type(deflate_raw(data, level=9)), 0)

    def test_info_zip_archives(self):
        if not shutil.which("zip"):
            self.skipTest("Info-ZIP zip is not installed")
        files = sample_files()
        src = self.path("src")
        for name, data in files.items():
            self.write(os.path.join("src", name), data)
        for flag in ("-0", "-6", "-9"):
            with self.subTest(flag=flag):
                archive = self.path(f"info{flag}.zip")
                subprocess.run(["zip", "-q", "-r", "-X", flag, archive, "."], cwd=src, check=True)
                out, _ = self.extract(archive, f"out{flag}")
                self.assert_files(out, files)
                self.assertTrue(os.path.isdir(os.path.join(out, "folder", "nested")))

    def test_data_descriptor(self):
        files = sample_files()
        entries = [{"name": n, "data": d, "data_descriptor": True} for n, d in files.items()]
        archive = self.write("descriptor.zip", build_zip(entries))
        out, _ = self.extract(archive)
        self.assert_files(out, files)

    def test_archive_comment(self):
        archive = self.path("comment.zip")
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("a.txt", b"aaa")
            z.comment = b"this is a comment " * 100
        out, _ = self.extract(archive)
        self.assert_files(out, {"a.txt": b"aaa"})

    def test_empty_archive(self):
        archive = self.path("empty.zip")
        zipfile.ZipFile(archive, "w").close()
        self.extract(archive)

    def test_extracts_into_current_directory_by_default(self):
        archive = self.path("a.zip")
        with zipfile.ZipFile(archive, "w") as z:
            z.writestr("x/y.txt", b"y")
        os.mkdir(self.path("cwd"))
        result = run_zypr(archive, cwd=self.path("cwd"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assert_files(self.path("cwd"), {"x/y.txt": b"y"})

    def test_demo_archive_skips_macos_metadata(self):
        out, _ = self.extract(os.path.join(ROOT, "demo", "wq.zip"))
        self.assert_files(out, {"abc.txt": b"Hello my name is Sarthak Singh!!"})
        self.assertFalse(os.path.exists(os.path.join(out, "__MACOSX")))


class TestList(ZyprTestCase):
    def test_lists_every_entry_without_extracting(self):
        files = sample_files()
        archive = self.path("list.zip")
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
            for name, data in files.items():
                z.writestr(name, data)
        result = run_zypr("-l", archive, cwd=self.tmp)
        self.assertEqual(result.returncode, 0)
        listing = result.stdout.decode()
        for name, data in files.items():
            line = next(l for l in listing.splitlines() if l.endswith(" " + name))
            self.assertEqual(int(line.split()[0]), len(data), name)
        self.assertEqual(sorted(os.listdir(self.tmp)), ["list.zip"])


class TestErrors(ZyprTestCase):
    def test_usage(self):
        self.assertEqual(run_zypr().returncode, 2)
        self.assertEqual(run_zypr("-x", "a.zip").returncode, 2)
        self.assertEqual(run_zypr("-h").returncode, 0)

    def test_missing_file(self):
        result = run_zypr(self.path("nope.zip"))
        self.assertEqual(result.returncode, 1)

    def test_not_a_zip(self):
        archive = self.write("fake.zip", b"definitely not a zip file" * 10)
        result = run_zypr(archive)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"not a ZIP", result.stderr)

    def test_zip_slip_is_refused(self):
        entries = [
            {"name": "../evil.txt", "data": b"evil"},
            {"name": "ok/../../evil2.txt", "data": b"evil"},
            {"name": self.path("absolute.txt"), "data": b"evil"},
            {"name": "good.txt", "data": b"good"},
        ]
        archive = self.write("slip.zip", build_zip(entries))
        out, result = self.extract(archive, "deep/out", expect_ok=False)
        self.assertEqual(result.returncode, 1)
        self.assertFalse(os.path.exists(self.path("deep", "evil.txt")))
        self.assertFalse(os.path.exists(self.path("evil2.txt")))
        self.assertFalse(os.path.exists(self.path("absolute.txt")))
        self.assert_files(out, {"good.txt": b"good"})

    def test_encrypted_entry(self):
        archive = self.write("enc.zip", build_zip([{"name": "a", "data": b"x", "flags": 1}]))
        _, result = self.extract(archive, expect_ok=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"encrypted", result.stderr)

    def test_unsupported_method(self):
        archive = self.write("bz.zip", build_zip([{"name": "a", "data": b"x", "method": 12,
                                                   "compressed": b"junk"}]))
        _, result = self.extract(archive, expect_ok=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"unsupported compression method", result.stderr)

    def test_crc_mismatch(self):
        archive = self.write("crc.zip", build_zip([{"name": "a.txt", "data": b"hello", "crc": 1234}]))
        out, result = self.extract(archive, expect_ok=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"CRC-32 mismatch", result.stderr)
        self.assertFalse(os.path.exists(os.path.join(out, "a.txt")))

    def test_truncated_archives_never_crash(self):
        archive = build_zip([{"name": "t.txt", "data": sample_files()["text.txt"]}])
        for cut in list(range(0, 200, 7)) + list(range(len(archive) - 200, len(archive), 7)):
            path = self.write("cut.zip", archive[:cut])
            result = run_zypr("-o", self.path("cut-out"), path)
            self.assertIn(result.returncode, (0, 1), f"cut at {cut}")

    def test_corrupt_deflate_data_never_crashes(self):
        """Flip random bytes in the compressed data. zypr must fail cleanly:
        exit 1 with a message, never crash, hang, or write bad data."""
        rng = random.Random(99)
        data = sample_files()["text.txt"][:50_000]
        for options in (dict(level=9), dict(strategy=zlib.Z_FIXED), dict(level=0)):
            compressed = deflate_raw(data, **options)
            archive = build_zip([{"name": "c.txt", "data": data, "compressed": compressed}])
            start = 30 + len("c.txt")
            for i in range(150):
                broken = bytearray(archive)
                for _ in range(rng.randint(1, 4)):
                    pos = start + rng.randrange(min(len(compressed), 400))
                    broken[pos] = rng.randrange(256)
                path = self.write("bad.zip", bytes(broken))
                result = run_zypr("-o", self.path("bad-out"), path)
                self.assertIn(result.returncode, (0, 1), f"{options} run {i}")
                if result.returncode == 0:
                    self.assert_files(self.path("bad-out"), {"c.txt": data})

    def test_corrupt_headers_never_crash(self):
        rng = random.Random(7)
        archive = build_zip([{"name": "a/b.txt", "data": b"abc" * 1000},
                             {"name": "c.txt", "data": b"", "method": 0}])
        for i in range(300):
            broken = bytearray(archive)
            for _ in range(rng.randint(1, 3)):
                broken[rng.randrange(len(broken))] = rng.randrange(256)
            path = self.write("hdr.zip", bytes(broken))
            result = run_zypr("-o", self.path("hdr-out"), path)
            self.assertIn(result.returncode, (0, 1), f"run {i}")


if __name__ == "__main__":
    if not os.path.exists(ZYPR):
        raise SystemExit(f"{ZYPR} not found, run `make` first")
    unittest.main(verbosity=2)
