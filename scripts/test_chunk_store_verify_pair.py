#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Synthetic private-copy controls for V3 metadata/payload verification."""

import hashlib
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import chunk_store_inventory as v3
import chunk_store_verify_pair as verifier


def block(state, algorithm=1, checksum=b"", length=0):
    record = bytearray(v3.BLOCK_BYTES)
    struct.pack_into("@I", record, 0, state)
    struct.pack_into("@I", record, 24, algorithm)
    struct.pack_into("@I", record, 28, len(checksum))
    record[32:32 + len(checksum)] = checksum
    struct.pack_into("@I", record, 96, length)
    return bytes(record)


def pair(root, records, data, inode=11, stride=16):
    chunks = Path(root) / "chunks"
    chunks.mkdir()
    metadata = chunks / f"{inode}.meta"
    payload = Path(root) / f"ino_{inode}.dat"
    metadata.write_bytes(v3.HEADER.pack(v3.MAGIC, 3, len(records), inode,
                                        stride, 1, 0, v3.ESCROW_BYTES) +
                         b"".join(records))
    payload.write_bytes(data)
    return metadata, payload


class VerifyPairTest(unittest.TestCase):
    def test_legacy_checksum_known_answers_match_c_vectors(self):
        self.assertEqual(verifier._checksum(1, b"123456789"),
                         bytes.fromhex("cbf43926"))
        self.assertEqual(verifier._checksum(2, b"123456789"),
                         bytes.fromhex("e3069283"))
        self.assertEqual(verifier._checksum(3,
                         bytes.fromhex("01000000020000000300000004000000")),
                         bytes.fromhex("000000000000000a0000000000000014"
                                       "00000000000000230000000000000038"))
        self.assertEqual(verifier._checksum(4, b"abc"),
                         bytes.fromhex("ba7816bf8f01cfea414140de5dae2223"
                                       "b00361a396177a9cb410ff61f20015ad"))
        self.assertEqual(verifier._checksum(5, b"abc"),
                         hashlib.sha512(b"abc").digest())
        self.assertIsNone(verifier._checksum(6, b"abc"))

    def test_two_stored_blocks_use_nominal_stride_and_keep_inputs(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [
                block(3, 1, bytes.fromhex("cbf43926"), 9),
                block(2, 4, hashlib.sha256(b"abc").digest(), 3)],
                b"123456789" + bytes(7) + b"abc")
            before_meta, before_data = metadata.read_bytes(), \
                payload.read_bytes()
            code, receipt = verifier.verify_pair(metadata, payload)
            self.assertEqual(code, 0)
            self.assertEqual(receipt["status"], "PASS")
            self.assertEqual(receipt["verified"], 2)
            self.assertEqual(receipt["coverage"], "legacy-payload-only")
            self.assertEqual(receipt["metadata_sha256"],
                             hashlib.sha256(before_meta).hexdigest())
            self.assertEqual(receipt["payload_sha256"],
                             hashlib.sha256(before_data).hexdigest())
            self.assertEqual(metadata.read_bytes(), before_meta)
            self.assertEqual(payload.read_bytes(), before_data)

    def test_mismatched_payload_and_short_payload_fail_closed(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [
                block(3, 1, bytes.fromhex("cbf43926"), 9)], b"123456789")
            payload.write_bytes(b"12345678x")
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                verifier.verify_pair(metadata, payload)
            payload.write_bytes(b"123")
            with self.assertRaisesRegex(ValueError, "payload ends before"):
                verifier.verify_pair(metadata, payload)

    def test_none_blake3_and_pending_are_incomplete(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [
                block(2, 0, b"", 4), block(3, 6, bytes(32), 4),
                block(1, 1, bytes.fromhex("cbf43926"), 4)],
                b"data" + bytes(12) + b"more")
            code, receipt = verifier.verify_pair(metadata, payload)
            self.assertEqual(code, 2)
            self.assertEqual(receipt["status"], "INCOMPLETE")
            self.assertEqual(receipt["unverifiable"], 2)
            self.assertEqual(receipt["pending"], 1)

    def test_unknown_algorithm_is_incomplete_without_payload_claim(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [block(3, 99, b"x", 4)],
                                     b"data")
            code, receipt = verifier.verify_pair(metadata, payload)
            self.assertEqual(code, 2)
            self.assertEqual(receipt["status"], "INCOMPLETE")
            self.assertEqual(receipt["unverifiable"], 1)
            self.assertEqual(receipt["verified"], 0)

    def test_bad_checksum_shape_and_pairing_are_refused(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [block(3, 1, b"bad", 3)], b"abc")
            with self.assertRaisesRegex(ValueError, "checksum shape"):
                verifier.verify_pair(metadata, payload)
            renamed = payload.with_name("ino_12.dat")
            payload.rename(renamed)
            with self.assertRaisesRegex(ValueError, "do not pair"):
                verifier.verify_pair(metadata, renamed)

    def test_symlink_payload_is_refused(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [block(0)], b"")
            target = Path(root) / "private.dat"
            payload.rename(target)
            payload.symlink_to(target)
            with self.assertRaises(OSError):
                verifier.verify_pair(metadata, payload)

    def test_payload_name_replacement_is_not_a_stable_receipt(self):
        with tempfile.TemporaryDirectory() as root:
            metadata, payload = pair(root, [
                block(3, 1, bytes.fromhex("cbf43926"), 9)], b"123456789")
            replacement = Path(root) / "replacement.dat"
            replacement.write_bytes(payload.read_bytes())
            original_hash = verifier._hash_file
            replaced = False

            def replace_after_payload_hash(fd, length):
                nonlocal replaced
                result = original_hash(fd, length)
                if not replaced and os.fstat(fd).st_ino == payload.stat().st_ino:
                    os.replace(replacement, payload)
                    replaced = True
                return result

            with patch.object(verifier, "_hash_file",
                              side_effect=replace_after_payload_hash):
                with self.assertRaisesRegex(ValueError, "identity changed"):
                    verifier.verify_pair(metadata, payload)
            self.assertTrue(replaced)


if __name__ == "__main__":
    unittest.main()
