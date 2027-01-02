#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Private-directory controls for the experimental V4 publication order."""

from dataclasses import replace
import hashlib
import os
from pathlib import Path
import tempfile
import unittest

import chunk_v4_inode_model as inodes
import chunk_v4_posix_fixture as posix
import chunk_v4_publication_model as publication
import chunk_v4_model as generations
from test_chunk_v4_inode_model import fixture as inode_fixture
from test_chunk_v4_publication_model import FILE, INO, REQUEST, STORE, SUPER, fixture


class PosixPublicationTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="reffs-v4-posix-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.before, self.after, self.old_slot, self.new_slot, \
            self.receipt, _ = fixture()
        base = inode_fixture()
        self.preparing = replace(base, store_id=STORE, super_id=SUPER,
                                 file_id=FILE, inode_no=INO,
                                 metadata=replace(base.metadata, size=64))
        self.enabled = inodes.enable_candidate(self.preparing, 2)

    def seed(self):
        selected = posix.publish(self.root, self.before, self.old_slot, 0)
        self.assertEqual(selected.manifest.sequence, 1)
        self.assertEqual(posix.cold_open(self.root).manifest.sequence, 1)

    def test_complete_publication_cold_reopens_new_and_exact_receipt(self):
        self.seed()
        selected = posix.publish(self.root, self.after, self.new_slot, 1)
        self.assertEqual(selected.manifest.sequence, 2)
        cold = posix.cold_open(self.root)
        self.assertEqual(cold.manifest.sequence, 2)
        self.assertEqual(publication.retry_receipt(
            cold, STORE, FILE, 0, 11, 13, 17, REQUEST), self.receipt)
        self.assertTrue((self.root / "slot0").is_file())
        self.assertTrue((self.root / "slot1").is_file())

    def test_every_failure_boundary_withholds_stable_return(self):
        cuts = ("object_file_sync", "object_rename", "object_dir_sync",
                "slot_file_sync", "slot_rename", "slot_dir_sync")
        for cut in cuts:
            with self.subTest(cut=cut):
                with tempfile.TemporaryDirectory(
                        prefix="reffs-v4-cut-") as root:
                    posix.publish(root, self.before, self.old_slot, 0)
                    with self.assertRaises(posix.PublishStop) as raised:
                        posix.publish(root, self.after, self.new_slot, 1,
                                      fault=cut)
                    self.assertEqual(raised.exception.stage, cut)
                    self.assertEqual(raised.exception.slot_renamed,
                                     cut == "slot_dir_sync")
                    expected = 2 if cut == "slot_dir_sync" else 1
                    self.assertEqual(posix.cold_open(root).manifest.sequence,
                                     expected)

    def test_missing_reference_or_damaged_present_slot_refuses(self):
        self.seed()
        posix.publish(self.root, self.after, self.new_slot, 1)
        name = "obj-" + hashlib.sha256(self.after).hexdigest()
        (self.root / name).unlink()
        with self.assertRaises(FileNotFoundError):
            posix.cold_open(self.root)
        (self.root / name).write_bytes(self.after)
        bad = bytearray(self.new_slot)
        bad[-1] ^= 1
        (self.root / "slot1").write_bytes(bad)
        with self.assertRaisesRegex(ValueError, "snapshot digest"):
            posix.cold_open(self.root)

    def test_visible_object_from_interrupted_attempt_is_resynced(self):
        self.seed()
        with self.assertRaises(posix.PublishStop) as raised:
            posix.publish(self.root, self.after, self.new_slot, 1,
                          fault="object_dir_sync")
        self.assertEqual(raised.exception.stage, "object_dir_sync")
        self.assertEqual(posix.cold_open(self.root).manifest.sequence, 1)
        # The retry must still reach the object sync boundary, even though
        # the content-addressed object name is already visible.
        with self.assertRaises(posix.PublishStop) as raised:
            posix.publish(self.root, self.after, self.new_slot, 1,
                          fault="object_file_sync")
        self.assertEqual(raised.exception.stage, "object_file_sync")
        self.assertEqual(posix.cold_open(self.root).manifest.sequence, 1)
        self.assertEqual(posix.publish(self.root, self.after,
                                       self.new_slot, 1).manifest.sequence, 2)

    def test_occupied_slot_and_wrong_object_refuse_without_replacement(self):
        self.seed()
        with self.assertRaises(posix.PublishStop) as raised:
            posix.publish(self.root, self.before, self.old_slot, 0)
        self.assertEqual(raised.exception.stage, "start")
        self.assertFalse(raised.exception.slot_renamed)
        self.assertEqual((self.root / "slot0").read_bytes(), self.old_slot)
        unrelated = generations.encode_generation(
            replace(generations.decode_generation(self.after).identity,
                    generation_id=3), b"unrelated")
        with self.assertRaisesRegex(ValueError, "not referenced"):
            posix.publish(self.root, unrelated, self.new_slot, 1)
        self.assertFalse((self.root / "slot1").exists())

    def test_symlink_and_oversized_slot_refuse(self):
        self.seed()
        os.symlink("slot0", self.root / "slot1")
        with self.assertRaises(OSError):
            posix.cold_open(self.root)
        (self.root / "slot1").unlink()
        (self.root / "slot1").write_bytes(bytes(posix.MAX_SNAPSHOT + 1))
        with self.assertRaisesRegex(ValueError, "oversized fixture"):
            posix.cold_open(self.root)

    def test_encoded_inode_controls_cold_admission(self):
        with self.assertRaises(FileNotFoundError):
            posix.cold_open_bound(self.root)
        posix.publish_inode(self.root, inodes.encode(self.preparing))
        selection = posix.cold_open_bound(self.root)
        self.assertEqual(selection.phase, "preparing")
        self.assertIsNone(selection.snapshot)
        with self.assertRaises(posix.InodePublishStop) as raised:
            posix.publish_inode(self.root, inodes.encode(self.enabled))
        self.assertEqual(raised.exception.stage, "start")
        self.assertEqual((self.root / "inode").read_bytes(),
                         inodes.encode(self.preparing))
        self.seed()
        posix.publish_inode(self.root, inodes.encode(self.enabled))
        self.assertEqual(posix.cold_open_bound(self.root)
                         .snapshot.manifest.sequence, 1)
        posix.publish(self.root, self.after, self.new_slot, 1)
        self.assertEqual(posix.cold_open_bound(self.root)
                         .snapshot.manifest.sequence, 2)
        self.assertEqual(posix.publish_inode(
            self.root, inodes.encode(self.enabled)), self.enabled)

    def test_enabled_retry_revalidates_referenced_root(self):
        posix.publish_inode(self.root, inodes.encode(self.preparing))
        self.seed()
        posix.publish_inode(self.root, inodes.encode(self.enabled))
        name = "obj-" + hashlib.sha256(self.before).hexdigest()
        (self.root / name).unlink()
        with self.assertRaises(posix.InodePublishStop) as raised:
            posix.publish_inode(self.root, inodes.encode(self.enabled))
        self.assertEqual(raised.exception.stage, "start")
        self.assertFalse(raised.exception.inode_renamed)
        self.assertEqual((self.root / "inode").read_bytes(),
                         inodes.encode(self.enabled))

    def test_inode_publication_cuts_withhold_stable_return(self):
        cuts = ("inode_file_sync", "inode_rename", "inode_dir_sync")
        for cut in cuts:
            with self.subTest(phase="preparing", cut=cut):
                with tempfile.TemporaryDirectory(prefix="reffs-v4-inode-") as root:
                    with self.assertRaises(posix.InodePublishStop) as raised:
                        posix.publish_inode(root, inodes.encode(self.preparing),
                                            fault=cut)
                    self.assertEqual(raised.exception.stage, cut)
                    self.assertEqual(raised.exception.inode_renamed,
                                     cut == "inode_dir_sync")
                    if cut == "inode_dir_sync":
                        self.assertEqual(posix.cold_open_bound(root).phase,
                                         "preparing")
                    else:
                        with self.assertRaises(FileNotFoundError):
                            posix.cold_open_bound(root)
            with self.subTest(phase="enabled", cut=cut):
                with tempfile.TemporaryDirectory(prefix="reffs-v4-inode-") as root:
                    posix.publish_inode(root, inodes.encode(self.preparing))
                    posix.publish(root, self.before, self.old_slot, 0)
                    with self.assertRaises(posix.InodePublishStop) as raised:
                        posix.publish_inode(root, inodes.encode(self.enabled),
                                            fault=cut)
                    self.assertEqual(raised.exception.stage, cut)
                    self.assertEqual(raised.exception.inode_renamed,
                                     cut == "inode_dir_sync")
                    selection = posix.cold_open_bound(root)
                    self.assertEqual(selection.phase,
                                     "enabled" if cut == "inode_dir_sync"
                                     else "preparing")

    def test_wrong_root_binding_and_damaged_inode_refuse(self):
        wrong = replace(self.preparing, super_id=b"x" * 16)
        posix.publish_inode(self.root, inodes.encode(wrong))
        self.seed()
        with self.assertRaises(posix.InodePublishStop) as raised:
            posix.publish_inode(self.root, inodes.encode(
                inodes.enable_candidate(wrong, 2)))
        self.assertEqual(raised.exception.stage, "start")
        self.assertEqual(posix.cold_open_bound(self.root).phase, "preparing")
        damaged = bytearray((self.root / "inode").read_bytes())
        damaged[-1] ^= 1
        (self.root / "inode").write_bytes(damaged)
        with self.assertRaisesRegex(ValueError, "digest"):
            posix.cold_open_bound(self.root)

    def test_old_inode_bytes_and_symlink_refuse(self):
        (self.root / "inode").write_bytes(b"V1" + bytes(inodes.MIN_RECORD))
        with self.assertRaises(ValueError):
            posix.cold_open_bound(self.root)
        (self.root / "inode").unlink()
        os.symlink("slot0", self.root / "inode")
        with self.assertRaises(OSError):
            posix.cold_open_bound(self.root)


if __name__ == "__main__":
    unittest.main()
