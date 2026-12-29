#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Independent byte and refusal controls for the experimental V4 inode."""

from dataclasses import replace
import hashlib
import stat
import unittest

import chunk_v4_inode_model as inode


STORE = bytes.fromhex("00112233445566778899aabbccddeeff")
SUPER = bytes.fromhex("102132435465768798a9babbdcddedef")
FILE = bytes.fromhex("ffeeddccbbaa99887766554433221100")


def fixture(label=b""):
    meta = inode.InodeMetadata(
        uid=1, gid=2, nlink=1, mode=stat.S_IFREG | 0o640, size=3,
        times=((1, 2), (3, 4), (5, 6), (7, 8)), changeid=9,
        attr_flags=10, parent_ino=11, dev_major=0, dev_minor=0,
        sec_label_lfs=12, sec_label_pi=13, sec_label=label)
    return inode.InodeRecord(STORE, SUPER, FILE, 17, 1,
                             inode.PREPARING, meta)


def u(value, width, signed=False):
    return value.to_bytes(width, "big", signed=signed)


def reseal(data):
    return data[:-32] + hashlib.sha256(
        b"REFFS-V4-INODE\0" + data[:-32]).digest()


class V4InodeCodecTest(unittest.TestCase):
    def test_literal_field_order_and_digest(self):
        record = fixture()
        raw = inode.encode(record)
        manual = (b"RFINODE4" + u(4, 2) + u(1, 2) + u(240, 4) +
                  STORE + SUPER + FILE + u(17, 8) + u(1, 8) +
                  u(1, 8) + u(2, 8) + u(1, 4) + u(0o100640, 4) +
                  u(3, 8, True) +
                  b"".join(u(sec, 8, True) + u(ns, 4)
                           for sec, ns in ((1, 2), (3, 4), (5, 6), (7, 8))) +
                  u(9, 8) + u(10, 8) + u(11, 8) +
                  u(0, 4) + u(0, 4) + u(12, 4) + u(13, 4) +
                  u(0, 2) * 4)
        self.assertEqual(len(manual), 208)
        expected = manual + hashlib.sha256(
            b"REFFS-V4-INODE\0" + manual).digest()
        self.assertEqual(raw, expected)
        self.assertEqual(raw[-32:].hex(),
                         "9fb74480f05b874f68e44b506d990d5c"
                         "dd7442b0715da94d71e1e5fc77118769")
        self.assertEqual(raw[16:32], STORE)
        self.assertEqual(raw[32:48], SUPER)
        self.assertEqual(raw[48:64], FILE)
        self.assertEqual(raw[64:72], u(17, 8))
        self.assertEqual(raw[72:80], u(1, 8))
        self.assertEqual(raw[200:202], u(0, 2))
        self.assertEqual(inode.decode(raw), record)

    def test_label_bound_and_exact_length(self):
        for length in (0, 1, 255, 256):
            with self.subTest(length=length):
                record = fixture(b"x" * length)
                raw = inode.encode(record)
                self.assertEqual(len(raw), 240 + length)
                self.assertEqual(raw[200:202], u(length, 2))
                self.assertEqual(inode.decode(raw), record)
        with self.assertRaisesRegex(ValueError, "metadata"):
            inode.encode(fixture(b"x" * 257))
        for raw in (inode.encode(fixture())[:-1],
                    inode.encode(fixture()) + b"x",
                    inode.encode(fixture()) + bytes(257)):
            with self.subTest(size=len(raw)):
                with self.assertRaises(ValueError):
                    inode.decode(raw)

    def test_unknown_version_phase_and_binding_refuse(self):
        original = inode.encode(fixture())
        cases = ((8, u(1, 2), "format"),
                 (10, u(3, 2), "phase"),
                 (16, bytes(16), "binding"),
                 (32, bytes(16), "binding"),
                 (48, bytes(16), "binding"),
                 (64, bytes(8), "binding"),
                 (72, bytes(8), "binding"))
        for offset, replacement, diagnostic in cases:
            with self.subTest(offset=offset):
                changed = bytearray(original)
                changed[offset:offset + len(replacement)] = replacement
                with self.assertRaisesRegex(ValueError, diagnostic):
                    inode.decode(reseal(bytes(changed)))
        v1_header = bytearray(original)
        v1_header[:8] = b"RFINODE1"
        with self.assertRaisesRegex(ValueError, "format"):
            inode.decode(reseal(bytes(v1_header)))

    def test_length_and_digest_refuse(self):
        original = inode.encode(fixture(b"x"))
        changed = bytearray(original)
        changed[12:16] = u(len(original) + 1, 4)
        with self.assertRaisesRegex(ValueError, "total length"):
            inode.decode(reseal(bytes(changed)))
        changed = bytearray(original)
        changed[200:202] = u(2, 2)
        with self.assertRaisesRegex(ValueError, "label length"):
            inode.decode(reseal(bytes(changed)))
        changed = bytearray(original)
        changed[80] ^= 1
        with self.assertRaisesRegex(ValueError, "digest"):
            inode.decode(bytes(changed))
        with self.assertRaisesRegex(ValueError, "bounds"):
            inode.decode(b"RFINODE4")

    def test_metadata_and_time_refuse(self):
        record = fixture()
        with self.assertRaisesRegex(ValueError, "metadata"):
            inode.encode(replace(record, metadata=replace(
                record.metadata, mode=stat.S_IFDIR | 0o755)))
        with self.assertRaisesRegex(ValueError, "metadata"):
            inode.encode(replace(record, metadata=replace(
                record.metadata, dacl_count=1)))
        with self.assertRaisesRegex(ValueError, "metadata"):
            inode.encode(replace(record, metadata=replace(
                record.metadata, size=-1)))
        with self.assertRaisesRegex(ValueError, "time"):
            inode.encode(replace(record, metadata=replace(
                record.metadata, times=((1, 1_000_000_000),) +
                record.metadata.times[1:])))
        changed = bytearray(inode.encode(record))
        changed[120:124] = u(1_000_000_000, 4)
        with self.assertRaisesRegex(ValueError, "time"):
            inode.decode(reseal(bytes(changed)))
        changed = bytearray(inode.encode(record))
        changed[202:204] = u(1, 2)
        with self.assertRaisesRegex(ValueError, "metadata"):
            inode.decode(reseal(bytes(changed)))

    def test_phase_advance_preserves_identity(self):
        preparing = fixture()
        enabled = inode.enable_candidate(preparing, 2)
        self.assertEqual(enabled.phase, inode.ENABLED)
        self.assertEqual(enabled.revision, 2)
        self.assertEqual((enabled.store_id, enabled.super_id,
                          enabled.file_id, enabled.inode_no,
                          enabled.metadata),
                         (preparing.store_id, preparing.super_id,
                          preparing.file_id, preparing.inode_no,
                          preparing.metadata))
        self.assertEqual(inode.decode(inode.encode(enabled)), enabled)
        for record, revision in ((preparing, 1), (enabled, 3)):
            with self.subTest(phase=record.phase, revision=revision):
                with self.assertRaisesRegex(ValueError, "phase advance"):
                    inode.enable_candidate(record, revision)


if __name__ == "__main__":
    unittest.main()
