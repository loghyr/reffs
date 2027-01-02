#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Deterministic controls for abstract FFv2 V4 publication boundaries."""

from dataclasses import replace
import hashlib
import struct
import unittest

import chunk_v4_model as generations
import chunk_v4_publication_model as publication


STORE = b"s" * 16
SUPER = b"u" * 16
FILE = b"f" * 16
INO = 17
REQUEST = b"canonical-request-entry-fixture"


def fixture():
    identity = generations.Generation(STORE, SUPER, FILE, INO, 0, 1, 7, 9,
                                      11, 13, 17, 19, 4)
    before = generations.encode_generation(identity, b"before")
    after = generations.encode_generation(replace(identity, generation_id=2,
                                                  guard_gen=8), b"after")
    old_entry = generations.Entry(0, generations.reference(before))
    new_entry = generations.Entry(0, generations.reference(before),
                                  private=generations.reference(after))
    old_manifest = generations.encode_manifest(generations.Manifest(
        STORE, SUPER, FILE, INO, 1, 64, (old_entry,)))
    new_manifest = generations.encode_manifest(generations.Manifest(
        STORE, SUPER, FILE, INO, 2, 64, (new_entry,)))
    receipt = publication.Receipt(
        STORE, FILE, 0, 11, 13, 17, publication.request_digest(REQUEST),
        2, 8, 9, 0, 2, False, b"verifier")
    old_slot = publication.encode_snapshot(old_manifest, ())
    new_slot = publication.encode_snapshot(new_manifest, (receipt,))
    return before, after, old_slot, new_slot, receipt, new_manifest


class PublicationModelTest(unittest.TestCase):
    def test_object_and_candidate_cuts_keep_prior_selection(self):
        before, after, old_slot, new_slot, _receipt, _manifest = fixture()
        for cut in ("before_object_sync", "after_object_sync",
                    "after_candidate_sync"):
            with self.subTest(cut=cut):
                images = publication.publication_images(
                    old_slot, new_slot, {(0, 1): before},
                    (0, 2), after, cut)
                self.assertEqual(len(images), 1)
                selected = publication.select_snapshot(*images[0])
                self.assertEqual(selected.manifest.sequence, 1)
                self.assertIsNone(publication.retry_receipt(
                    selected, STORE, FILE, 0, 11, 13, 17, REQUEST))

    def test_rename_uncertainty_is_two_explicit_cold_images(self):
        before, after, old_slot, new_slot, receipt, _manifest = fixture()
        images = publication.publication_images(
            old_slot, new_slot, {(0, 1): before},
            (0, 2), after, "after_slot_rename")
        self.assertEqual(len(images), 2)
        selected = [publication.select_snapshot(*image) for image in images]
        self.assertEqual([item.manifest.sequence for item in selected], [1, 2])
        self.assertIsNone(publication.retry_receipt(
            selected[0], STORE, FILE, 0, 11, 13, 17, REQUEST))
        self.assertEqual(publication.retry_receipt(
            selected[1], STORE, FILE, 0, 11, 13, 17, REQUEST), receipt)

    def test_synced_slot_selects_new_and_exact_result(self):
        before, after, old_slot, new_slot, receipt, _manifest = fixture()
        images = publication.publication_images(
            old_slot, new_slot, {(0, 1): before},
            (0, 2), after, "after_slot_sync")
        self.assertEqual(len(images), 1)
        selected = publication.select_snapshot(*images[0])
        self.assertEqual(selected.manifest.sequence, 2)
        self.assertEqual(publication.retry_receipt(
            selected, STORE, FILE, 0, 11, 13, 17, REQUEST), receipt)
        with self.assertRaisesRegex(ValueError, "changed request"):
            publication.retry_receipt(selected, STORE, FILE, 0, 11, 13, 17,
                                      REQUEST + b"changed")
        with self.assertRaisesRegex(ValueError, "different file"):
            publication.retry_receipt(selected, STORE, b"x" * 16,
                                      0, 11, 13, 17, REQUEST)

    def test_missing_object_refuses_even_with_receipt(self):
        before, after, old_slot, new_slot, _receipt, _manifest = fixture()
        with self.assertRaisesRegex(ValueError, "missing or changed"):
            publication.select_snapshot(old_slot, new_slot,
                                        {(0, 1): before})
        altered = after[:-1] + bytes([after[-1] ^ 1])
        with self.assertRaisesRegex(ValueError, "missing or changed"):
            publication.select_snapshot(old_slot, new_slot,
                                        {(0, 1): before, (0, 2): altered})

    def test_changed_or_unbound_receipt_refuses(self):
        before, after, old_slot, new_slot, receipt, manifest = fixture()
        bad = bytearray(new_slot)
        bad[-1] ^= 1
        with self.assertRaisesRegex(ValueError, "snapshot digest"):
            publication.select_snapshot(old_slot, bytes(bad),
                                        {(0, 1): before, (0, 2): after})
        with self.assertRaisesRegex(ValueError, "invalid or duplicate"):
            publication.encode_snapshot(manifest,
                                        (replace(receipt, generation_id=3),))
        with self.assertRaisesRegex(ValueError, "invalid or duplicate"):
            publication.encode_snapshot(manifest, (receipt, receipt))

    def test_invalid_receipt_field_is_checked_after_valid_seal(self):
        _before, _after, _old_slot, new_slot, _receipt, _manifest = fixture()
        raw = bytearray(new_slot)
        receipt_offset = (publication.HEADER.size +
                          publication.HEADER.unpack_from(raw)[2])
        # The encoded activation field precedes the verifier.
        struct.pack_into("!I", raw, receipt_offset + publication.RECEIPT.size - 12,
                         2)
        raw[-32:] = hashlib.sha256(raw[:-32]).digest()
        with self.assertRaisesRegex(ValueError, "invalid snapshot receipt"):
            publication.decode_snapshot(bytes(raw))

    def test_equal_sequence_receipt_divergence_refuses(self):
        before, after, old_slot, new_slot, receipt, manifest = fixture()
        divergent = publication.encode_snapshot(
            manifest, (replace(receipt, request_digest=b"z" * 32),))
        with self.assertRaisesRegex(ValueError, "ambiguous equal-sequence"):
            publication.select_snapshot(new_slot, divergent,
                                        {(0, 1): before, (0, 2): after})

    def test_receipt_owner_and_guard_must_match_object(self):
        before, after, old_slot, _new_slot, receipt, manifest = fixture()
        for changed in (replace(receipt, owner_id=18),
                        replace(receipt, guard_gen=9)):
            with self.subTest(changed=changed):
                slot = publication.encode_snapshot(manifest, (changed,))
                with self.assertRaisesRegex(ValueError,
                                            "receipt and generation identity"):
                    publication.select_snapshot(old_slot, slot,
                                                {(0, 1): before,
                                                 (0, 2): after})

    def test_invalid_cut_and_snapshot_length_refuse(self):
        before, after, old_slot, new_slot, _receipt, _manifest = fixture()
        with self.assertRaisesRegex(ValueError, "unknown publication cut"):
            publication.publication_images(old_slot, new_slot,
                                           {(0, 1): before}, (0, 2), after,
                                           "reply_sent")
        with self.assertRaisesRegex(ValueError, "snapshot length mismatch"):
            publication.decode_snapshot(new_slot + b"x")


if __name__ == "__main__":
    unittest.main()
