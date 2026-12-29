#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Cold selection controls for a proposed V4 inode admission contract."""

from dataclasses import replace
import unittest

import chunk_v4_format_model as formats
import chunk_v4_model as generations
import chunk_v4_publication_model as publication
from test_chunk_v4_publication_model import FILE, INO, STORE, SUPER, fixture


class FormatSelectionTest(unittest.TestCase):
    def setUp(self):
        before, after, old_slot, new_slot, _receipt, _manifest = fixture()
        self.marker = formats.InodeMarker(INO, 4, STORE, SUPER, FILE,
                                          "enabled")
        self.preparing = replace(self.marker, phase="preparing")
        self.root = formats.V4Root(INO, STORE, SUPER, FILE, old_slot, new_slot,
                                   {(0, 1): before, (0, 2): after})

    def test_v1_keeps_staged_root_unselected(self):
        selected = formats.select_cold(formats.InodeMarker(INO, 1),
                                       self.root, v3_sidecar=True)
        self.assertEqual(selected.format, 1)
        self.assertEqual(selected.phase, "legacy")
        self.assertIsNone(selected.snapshot)
        with self.assertRaisesRegex(ValueError, "V1 marker"):
            formats.select_cold(formats.InodeMarker(INO, 1, STORE, SUPER, FILE))

    def test_exact_v4_binding_selects_complete_snapshot(self):
        selected = formats.select_cold(self.marker, self.root)
        self.assertEqual(selected.format, 4)
        self.assertEqual(selected.phase, "enabled")
        self.assertEqual(selected.snapshot.manifest.sequence, 2)

    def test_preparing_identity_never_selects_staged_bytes(self):
        for root in (None, self.root,
                     replace(self.root, slot0=None, slot1=None)):
            with self.subTest(root=root):
                selected = formats.select_cold(self.preparing, root)
                self.assertEqual(selected.phase, "preparing")
                self.assertIsNone(selected.snapshot)
        with self.assertRaisesRegex(ValueError, "root and inode"):
            formats.select_cold(self.preparing,
                                replace(self.root, birth_id=b"n" * 16))
        with self.assertRaisesRegex(ValueError, "root and inode"):
            formats.select_cold(self.preparing,
                                replace(self.root, super_id=b"n" * 16))

    def test_missing_or_damaged_root_refuses(self):
        with self.assertRaisesRegex(ValueError, "root and inode"):
            formats.select_cold(self.marker)
        with self.assertRaisesRegex(ValueError, "no manifest slot"):
            formats.select_cold(self.marker,
                                replace(self.root, slot0=None, slot1=None))
        damaged = self.root.slot1[:-1] + bytes([self.root.slot1[-1] ^ 1])
        with self.assertRaisesRegex(ValueError, "snapshot digest"):
            formats.select_cold(self.marker,
                                replace(self.root, slot1=damaged))
        old_only = {(0, 1): self.root.objects[(0, 1)]}
        with self.assertRaisesRegex(ValueError, "missing or changed"):
            formats.select_cold(self.marker,
                                replace(self.root, objects=old_only))

    def test_inode_reuse_requires_new_birth_and_root(self):
        new_birth = b"n" * 16
        reborn = replace(self.marker, birth_id=new_birth)
        with self.assertRaisesRegex(ValueError, "root and inode"):
            formats.select_cold(reborn, self.root)
        with self.assertRaisesRegex(ValueError, "root and inode"):
            formats.select_cold(replace(self.marker, inode_no=18), self.root)
        with self.assertRaisesRegex(ValueError, "snapshot and inode"):
            formats.select_cold(reborn,
                                replace(self.root, birth_id=new_birth))

    def test_superblock_and_inode_must_match_selected_manifest(self):
        for changed in (replace(self.root, super_id=b"x" * 16),
                        replace(self.root, inode_no=INO + 1)):
            with self.subTest(changed=changed):
                with self.assertRaisesRegex(ValueError, "root and inode"):
                    formats.select_cold(self.marker, changed)
        wrong_manifest = generations.Manifest(STORE, b"x" * 16, FILE,
                                               INO, 3, 0, ())
        wrong_slot = publication.encode_snapshot(
            generations.encode_manifest(wrong_manifest), ())
        root = replace(self.root, slot0=None, slot1=wrong_slot,
                       objects={})
        with self.assertRaisesRegex(ValueError, "snapshot and inode"):
            formats.select_cold(self.marker, root)

    def test_zero_truncate_retains_birth_and_selects_empty_snapshot(self):
        empty = generations.Manifest(STORE, SUPER, FILE, INO, 3, 0, ())
        slot = publication.encode_snapshot(
            generations.encode_manifest(empty), ())
        # Retain the prior selected slot and its referenced generation.
        old_only = {(0, 1): self.root.objects[(0, 1)]}
        truncated = replace(self.root, slot1=slot, objects=old_only)
        selected = formats.select_cold(self.marker, truncated)
        self.assertEqual(selected.snapshot.manifest.logical_size, 0)
        self.assertEqual(selected.snapshot.manifest.entries, ())
        with self.assertRaisesRegex(ValueError, "root and inode"):
            formats.select_cold(replace(self.marker, birth_id=b"n" * 16),
                                truncated)

    def test_v4_refuses_legacy_overlap_and_unknown_marker(self):
        for field in ("v3_sidecar", "legacy_payload"):
            with self.subTest(field=field):
                with self.assertRaisesRegex(ValueError, "overlaps legacy"):
                    formats.select_cold(self.marker, self.root,
                                        **{field: True})
        for marker in (formats.InodeMarker(INO, 5),
                       formats.InodeMarker(INO, 4, STORE, SUPER, bytes(16),
                                           "enabled"),
                       formats.InodeMarker(INO, 4, STORE, SUPER, FILE,
                                           "unknown"),
                       formats.InodeMarker(0, 4, STORE, SUPER, FILE,
                                           "enabled")):
            with self.subTest(marker=marker):
                with self.assertRaises(ValueError):
                    formats.select_cold(marker, self.root)

    def test_format_transition_cuts_never_enable_v4_early(self):
        old = formats.InodeMarker(INO, 1)
        expected = {
            "after_prepare_rename": ("legacy", "preparing"),
            "after_prepare_sync": ("preparing",),
            "before_root_sync": ("preparing", "preparing"),
            "after_root_sync": ("preparing",),
            "after_enable_rename": ("preparing", "enabled"),
            "after_enable_sync": ("enabled",),
        }
        for cut, phases in expected.items():
            with self.subTest(cut=cut):
                images = formats.transition_images(
                    old, self.preparing, self.marker, self.root, cut)
                selected = tuple(formats.select_cold(*image)
                                 for image in images)
                self.assertEqual(tuple(item.phase for item in selected),
                                 phases)
                self.assertEqual(tuple(item.snapshot is not None
                                       for item in selected),
                                 tuple(phase == "enabled" for phase in phases))

    def test_transition_refuses_invalid_root_before_marker_choice(self):
        old = formats.InodeMarker(INO, 1)
        for root in (None, replace(self.root, birth_id=b"n" * 16)):
            with self.subTest(root=root):
                with self.assertRaises(ValueError):
                    formats.transition_images(old, self.preparing,
                                              self.marker, root,
                                              "after_enable_rename")
        with self.assertRaisesRegex(ValueError, "changes identity or phase"):
            formats.transition_images(formats.InodeMarker(18, 1),
                                      self.preparing, self.marker, self.root,
                                      "after_enable_rename")
        with self.assertRaisesRegex(ValueError, "unknown format-transition"):
            formats.transition_images(old, self.preparing,
                                      self.marker, self.root, "invented_cut")


if __name__ == "__main__":
    unittest.main()
