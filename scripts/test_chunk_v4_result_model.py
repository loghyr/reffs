#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Full-cardinality and manifest-join controls for planned V4 results."""

from dataclasses import replace
import unittest

import chunk_v4_model as generations
import chunk_v4_publication_model as publication
import chunk_v4_result_model as results
from test_chunk_v4_publication_model import FILE, INO, STORE, SUPER, fixture


class WriteResultTest(unittest.TestCase):
    def setUp(self):
        before, after, _old, _new, _receipt, _manifest = fixture()
        third_identity = replace(generations.decode_generation(after).identity,
                                 index=2, owner_id=19)
        third = generations.encode_generation(third_identity, b"third")
        manifest = generations.Manifest(
            STORE, SUPER, FILE, INO, 3, 192,
            (generations.Entry(0, generations.reference(before),
                               private=generations.reference(after)),
             generations.Entry(2, generations.reference(third))))
        slot = publication.encode_snapshot(
            generations.encode_manifest(manifest), ())
        self.snapshot = publication.select_snapshot(
            slot, None, {(0, 1): before, (0, 2): after, (2, 2): third})
        self.blocks = (
            results.BlockResult(0, False, 11, 13, 17,
                                generations.reference(after)),
            results.BlockResult(10042, False, 11, 13, 18),
            results.BlockResult(0, True, 11, 13, 19,
                                generations.reference(third)),
        )
        self.result = results.WriteResult(
            STORE, FILE, bytes([1]) * 32, 0, 2, 2,
            b"verifier", self.blocks)

    def check(self, result, co_ids=(17, 18, 19), stability=1):
        results.validate(self.snapshot, 0, 11, 13, co_ids,
                         stability, result)

    def test_mixed_result_counts_successes_not_prefix(self):
        self.check(self.result)
        self.assertEqual(self.result.count, 2)
        self.assertEqual(len(self.result.blocks), 3)

    def test_zero_success_and_empty_request_keep_success_arm(self):
        failed = tuple(replace(block, status=10042, activated=False,
                               generation=generations.EMPTY)
                       for block in self.blocks)
        self.check(replace(self.result, count=0, blocks=failed))
        self.check(replace(self.result, count=0, blocks=()), co_ids=())

    def test_top_level_error_has_only_status(self):
        error = replace(self.result, status=10042, count=None,
                        stability=None, verifier=None, blocks=())
        self.check(error)
        for changed in (replace(error, count=0),
                        replace(error, blocks=self.blocks),
                        replace(error, blocks=None),
                        replace(error, verifier=b"verifier")):
            with self.subTest(changed=changed):
                with self.assertRaisesRegex(ValueError, "void result arm"):
                    self.check(changed)

    def test_refuses_short_array_or_wrong_count(self):
        with self.assertRaisesRegex(ValueError, "incomplete successful"):
            self.check(replace(self.result, blocks=self.blocks[:2]))
        with self.assertRaisesRegex(ValueError, "count differs"):
            self.check(replace(self.result, count=3))

    def test_rejected_slot_cannot_activate_or_name_generation(self):
        for changed in (replace(self.blocks[1], activated=True),
                        replace(self.blocks[1],
                                generation=self.blocks[0].generation)):
            with self.subTest(changed=changed):
                blocks = self.blocks[:1] + (changed,) + self.blocks[2:]
                with self.assertRaisesRegex(ValueError, "rejected block"):
                    self.check(replace(self.result, blocks=blocks))

    def test_refuses_wrong_owner_or_generation_join(self):
        for changed, message in (
                (replace(self.blocks[0], owner_id=20), "echoed owner"),
                (replace(self.blocks[0],
                         generation=generations.Reference(9, b"x" * 32)),
                 "not selected")):
            with self.subTest(message=message):
                blocks = (changed,) + self.blocks[1:]
                with self.assertRaisesRegex(ValueError, message):
                    self.check(replace(self.result, blocks=blocks))
        activated_wrong_role = replace(self.blocks[0], activated=True)
        with self.assertRaisesRegex(ValueError, "not selected"):
            self.check(replace(self.result,
                               blocks=(activated_wrong_role,) +
                               self.blocks[1:]))

    def test_refuses_file_identity_and_stability_mismatch(self):
        with self.assertRaisesRegex(ValueError, "request identity"):
            self.check(replace(self.result, file_id=b"x" * 16))
        with self.assertRaisesRegex(ValueError, "incomplete successful"):
            self.check(replace(self.result, stability=0), stability=1)
        with self.assertRaisesRegex(ValueError, "request identity"):
            self.check(replace(self.result, request_digest=b"short"))


if __name__ == "__main__":
    unittest.main()
