#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Synthetic, offline controls for the read-only V3 inventory."""

import hashlib
import io
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import chunk_store_inventory as inventory


HEADER = struct.Struct("@IIQQIIII")


def make_store(chunks, inode, nblocks=0, version=3):
    payload = HEADER.pack(0x434B5354, version, nblocks, inode,
                          4096, 1, 0, 32) + bytes(184 * nblocks)
    path = chunks / f"{inode}.meta"
    path.write_bytes(payload)
    return path, payload


def make_record(state, checksum_len=0, chunk_len=0, checksum_algo=None):
    record = bytearray(inventory.BLOCK_BYTES)
    struct.pack_into("@I", record, 0, state)
    if checksum_algo is None:
        checksum_algo = 1 if checksum_len else 0
    struct.pack_into("@I", record, 24, checksum_algo)
    struct.pack_into("@I", record, 28, checksum_len)
    struct.pack_into("@I", record, 96, chunk_len)
    return bytes(record)


def make_record_store(chunks, inode, blocks, escrows=(), chunk_size=4096):
    payload = HEADER.pack(0x434B5354, 3, len(blocks), inode,
                          chunk_size, 1, len(escrows), 32) + \
        b"".join(blocks) + b"".join(escrows)
    path = chunks / f"{inode}.meta"
    path.write_bytes(payload)
    return path, payload


class InventoryTest(unittest.TestCase):
    def test_checksum_shapes_do_not_claim_payload_verification(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            path, original = make_record_store(chunks, 11, [
                make_record(0), make_record(1, 4, 4),
                make_record(2, 4, 4, checksum_algo=99),
                make_record(3, 12, 4, checksum_algo=4)])
            output = io.StringIO()

            self.assertEqual(inventory.inventory(root, output), 0)
            row = json.loads(output.getvalue().splitlines()[0])
            self.assertEqual(row["checksum_algorithms"], {
                "empty": {"none": 1}, "pending": {"crc32": 1},
                "finalized": {"unknown": 1},
                "committed": {"sha256": 1}})
            self.assertEqual(row["checksum_algorithm"], 1)
            self.assertEqual(row["checksum_length_mismatches"], {
                "empty": 0, "pending": 0, "finalized": 0,
                "committed": 1})
            self.assertEqual(row["sha256"],
                             hashlib.sha256(original).hexdigest())
            self.assertEqual(path.read_bytes(), original)

    def test_block_states_and_escrow_range_are_inventory_only(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            blocks = [make_record(0), make_record(1, 4, 4096),
                      make_record(2, 4, 2048), make_record(3, 4, 1)]
            escrow = inventory.ESCROW.pack(1, 2, 0, b"\x01" * 16)
            path, original = make_record_store(chunks, 12, blocks, [escrow])
            output = io.StringIO()

            self.assertEqual(inventory.inventory(root, output), 0)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual(rows[0]["block_states"],
                             {"empty": 1, "pending": 1,
                              "finalized": 1, "committed": 1})
            self.assertEqual(rows[0]["escrow_count"], 1)
            self.assertEqual(rows[0]["sha256"],
                             hashlib.sha256(original).hexdigest())
            self.assertEqual(path.read_bytes(), original)

    def test_loader_block_and_escrow_bounds_fail_without_mutation(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            bad = [
                ([make_record(4)], ()),
                ([make_record(1, 65, 1)], ()),
                ([make_record(1, 4, inventory.MAX_PAYLOAD_BYTES + 1)], ()),
                ([make_record(1, 4, 4097)], ()),
                ([make_record(1, 4, 0)], ()),
                ([make_record(0)],
                 (inventory.ESCROW.pack(0, 0, 0, b"\x01" * 16),)),
                ([make_record(0)],
                 (inventory.ESCROW.pack(0, 1, 0, bytes(16)),)),
                ([make_record(0)],
                 (inventory.ESCROW.pack(1, 1, 0, b"\x01" * 16),)),
            ]
            originals = []
            for inode, (blocks, escrows) in enumerate(bad, 20):
                originals.append(make_record_store(chunks, inode,
                                                   blocks, escrows))
            output = io.StringIO()

            self.assertEqual(inventory.inventory(root, output), 1)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual(len(rows), len(bad) + 1)
            self.assertTrue(all(row["kind"] == "error" for row in rows[:-1]))
            self.assertEqual(rows[-1]["errors"], len(bad))
            self.assertEqual(rows[-1]["stores"], 0)
            for path, original in originals:
                self.assertEqual(path.read_bytes(), original)

    def test_short_reads_preserve_record_scan_and_digest(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            path, original = make_record_store(
                chunks, 31, [make_record(3, 4, 4096)],
                [inventory.ESCROW.pack(0, 1, 0, b"\x02" * 16)])
            original_read = os.read

            def short_read(fd, length):
                return original_read(fd, min(length, 7))

            output = io.StringIO()
            with patch.object(inventory.os, "read", side_effect=short_read):
                self.assertEqual(inventory.inventory(root, output), 0)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual(rows[0]["block_states"]["committed"], 1)
            self.assertEqual(rows[0]["sha256"],
                             hashlib.sha256(original).hexdigest())
            self.assertEqual(path.read_bytes(), original)

    def test_sorted_identity_hash_and_no_mutation(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            one, one_bytes = make_store(chunks, 9, 1)
            two, two_bytes = make_store(chunks, 2)
            output = io.StringIO()

            self.assertEqual(inventory.inventory(root, output), 0)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual([row["name"] for row in rows[:-1]],
                             ["2.meta", "9.meta"])
            self.assertEqual(rows[0]["sha256"],
                             hashlib.sha256(two_bytes).hexdigest())
            self.assertEqual(rows[1]["sha256"],
                             hashlib.sha256(one_bytes).hexdigest())
            self.assertEqual(rows[0]["bytes"], HEADER.size)
            self.assertEqual(rows[1]["bytes"], HEADER.size + 184)
            self.assertEqual(rows[-1], {"kind": "summary", "stores": 2,
                                        "errors": 0, "status": "PASS"})
            self.assertEqual(one.read_bytes(), one_bytes)
            self.assertEqual(two.read_bytes(), two_bytes)

    def test_malformed_entries_fail_without_rewriting(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            good, good_bytes = make_store(chunks, 1)
            wrong_version, version_bytes = make_store(chunks, 2, version=4)
            wrong_size, size_bytes = make_store(chunks, 3, nblocks=1)
            wrong_size.write_bytes(size_bytes[:-1])
            wrong_inode, inode_bytes = make_store(chunks, 4)
            wrong_inode.write_bytes(HEADER.pack(0x434B5354, 3, 0, 7,
                                                4096, 1, 0, 32))
            (chunks / "5.meta").symlink_to(good)
            (chunks / "6.meta.tmp").write_bytes(b"unfinished")
            output = io.StringIO()

            self.assertEqual(inventory.inventory(root, output), 1)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertEqual([row["name"] for row in rows[:-1]],
                             ["1.meta", "2.meta", "3.meta", "4.meta",
                              "5.meta", "6.meta.tmp"])
            self.assertEqual(rows[0]["kind"], "store")
            self.assertTrue(all(row["kind"] == "error" for row in rows[1:-1]))
            self.assertEqual(rows[-1]["status"], "FAIL")
            self.assertEqual(rows[-1]["stores"], 1)
            self.assertEqual(rows[-1]["errors"], 5)
            self.assertEqual(good.read_bytes(), good_bytes)
            self.assertEqual(wrong_version.read_bytes(), version_bytes)
            self.assertEqual(wrong_size.read_bytes(), size_bytes[:-1])
            self.assertEqual(wrong_inode.read_bytes(),
                             HEADER.pack(0x434B5354, 3, 0, 7,
                                         4096, 1, 0, 32))

    def test_replaced_name_is_not_reported_as_a_stable_store(self):
        with tempfile.TemporaryDirectory() as root:
            chunks = Path(root) / "chunks"
            chunks.mkdir()
            victim, _ = make_store(chunks, 1)
            replacement = Path(root) / "replacement"
            replacement.write_bytes(victim.read_bytes())
            original_stat = os.stat
            replaced = False

            def replace_before_name_check(path, *args, **kwargs):
                nonlocal replaced
                if path == "1.meta" and kwargs.get("dir_fd") is not None \
                   and not replaced:
                    os.replace(replacement, victim)
                    replaced = True
                return original_stat(path, *args, **kwargs)

            output = io.StringIO()
            with patch.object(inventory.os, "stat",
                              side_effect=replace_before_name_check):
                self.assertEqual(inventory.inventory(root, output), 1)
            rows = [json.loads(line) for line in output.getvalue().splitlines()]
            self.assertTrue(replaced)
            self.assertEqual(rows[0]["kind"], "error")
            self.assertIn("changed during inventory", rows[0]["reason"])
            self.assertEqual(rows[-1]["status"], "FAIL")


if __name__ == "__main__":
    unittest.main()
