#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Small, offline controls for the experimental V4 selection model."""

from dataclasses import replace
import hashlib
import struct
import unittest

import chunk_v4_model as model


STORE = b"s" * 16
SUPER = b"u" * 16
FILE = b"f" * 16
INO = 17


def generation(gen_id=1, index=0, algorithm=1):
    return model.Generation(STORE, SUPER, FILE, INO, index, gen_id,
                            0x99aabbcc, 0xddeeff00,
                            0x0102030405060708, 9, 10, 11, algorithm)


def manifest(sequence, entries, store=STORE, super_id=SUPER, file=FILE,
             inode_no=INO):
    return model.Manifest(store, super_id, file, inode_no, sequence, 64,
                          tuple(entries))


class V4ModelTest(unittest.TestCase):
    def test_stored_header_matches_independent_corpus(self):
        gen = generation(algorithm=4)
        payload = bytes.fromhex("aabbcc")
        self.assertEqual(model._canonical_checksum(gen, payload).hex(),
                         "bc1548c53744cd537702d9f7925fb935"
                         "42b98619284f3b07164f38ca889da7f5")
        raw = model.encode_generation(gen, payload)
        decoded = model.decode_generation(raw)
        self.assertEqual(decoded.identity, gen)
        self.assertEqual(decoded.payload, payload)
        self.assertEqual(decoded.checksum.hex(),
                         "bc1548c53744cd537702d9f7925fb935"
                         "42b98619284f3b07164f38ca889da7f5")

    def test_stored_and_response_known_answers_all_supported_algorithms(self):
        # Derived separately from literal RFC 4506 words, bitwise CRC32C,
        # little-endian Fletcher4 words, and standard hashlib/zlib. CRC32
        # also matches the independent C checksum corpus's response vector.
        answers = {
            1: "a16ea731",
            2: "fe1be980",
            3: ("0000000120925d26000000134f5cb2f0"
                "000000b51f914c18000004bff2428069"),
            4: ("2415ee2480699d1604f389a7852f0715"
                "25bc607537fa584f647bb549895ccc4a"),
            5: ("6ebf564e2db9bb66ec9e7f2c7e2d15"
                "db9caa7360a2870d3d6c3e033a0d0a"
                "480dca9db621ed882fc3aa91d5565741"
                "c0d2edd102ae8030865886edb63a48e21b33"),
        }
        for algorithm, expected in answers.items():
            with self.subTest(algorithm=algorithm):
                payload = bytes.fromhex("aabbcc")
                if algorithm == 3:
                    payload += b"\0"
                accepted = replace(generation(algorithm=algorithm),
                                   guard_gen=0x99aabbcd)
                raw = model.encode_generation(accepted, payload)
                self.assertEqual(model.decode_generation(raw).checksum.hex(),
                                 expected)
                older_guard = replace(accepted, guard_gen=0x99aabbcc)
                old_raw = model.encode_generation(older_guard, payload)
                self.assertEqual(model.response_checksum(
                    old_raw, 0x99aabbcd, 0xddeeff00)[1].hex(), expected)
        with self.assertRaisesRegex(ValueError, "word-aligned"):
            model.encode_generation(generation(algorithm=3),
                                    bytes.fromhex("aabbcc"))

    def test_synthetic_zero_header_crc32_matches_corpus(self):
        gen = replace(generation(), guard_gen=0, guard_client=0,
                      owner_cohort=0, owner_client=0, owner_id=0,
                      payload_id=0)
        self.assertEqual(model._canonical_checksum(gen, bytes(3)).hex(),
                         "d3fe5d12")
        self.assertEqual(model.synthetic_hole_checksum(1, 3),
                         (1, bytes.fromhex("d3fe5d12")))

    def test_response_checksum_uses_current_guard_after_stored_check(self):
        raw = model.encode_generation(generation(algorithm=4),
                                      bytes.fromhex("aabbcc"))
        algorithm, value = model.response_checksum(
            raw, 0x10203040, 0x50607080)
        self.assertEqual(algorithm, 4)
        self.assertEqual(value.hex(),
                         "de03a7c9ff5b7b214c877621f91e9cf2"
                         "72aa42462f639f65f1fca137201f2fa0")
        self.assertNotEqual(value, model.decode_generation(raw).checksum)
        self.assertEqual(model.response_checksum(raw, 0x99aabbcc,
                                                 0xddeeff00)[1],
                         model.decode_generation(raw).checksum)

    def test_response_refuses_damaged_stored_object(self):
        raw = bytearray(model.encode_generation(generation(), b"payload"))
        raw[-1] ^= 1
        with self.assertRaisesRegex(ValueError, "generation digest"):
            model.response_checksum(bytes(raw), 1, 2)
        raw = model.encode_generation(generation(), b"payload")
        with self.assertRaisesRegex(ValueError, "current response guard"):
            model.response_checksum(raw, -1, 2)

    def test_hole_checksum_refuses_invalid_geometry(self):
        for algorithm, length in ((1, 0), (1, model.MAX_PAYLOAD + 1),
                                  (99, 3)):
            with self.subTest(algorithm=algorithm, length=length):
                with self.assertRaises(ValueError):
                    model.synthetic_hole_checksum(algorithm, length)

    def test_guard_owner_payload_and_length_are_bound(self):
        original = generation()
        baseline = model._canonical_checksum(original, b"payload")
        for changed in (
            replace(original, guard_gen=original.guard_gen + 1),
            replace(original, owner_id=original.owner_id + 1),
            replace(original, payload_id=original.payload_id + 1),
        ):
            self.assertNotEqual(model._canonical_checksum(changed,
                                                           b"payload"),
                                baseline)
        self.assertNotEqual(model._canonical_checksum(original, b"payload!"),
                            baseline)

    def test_changed_object_bytes_and_trailing_bytes_refuse(self):
        raw = model.encode_generation(generation(), b"payload")
        altered = bytearray(raw)
        altered[model.OBJECT_HEADER.size + 4] ^= 1
        with self.assertRaisesRegex(ValueError, "digest mismatch"):
            model.decode_generation(bytes(altered))
        with self.assertRaisesRegex(ValueError, "length or trailer"):
            model.decode_generation(raw + b"x")

    def test_changed_stored_checksum_refuses_even_with_new_object_digest(self):
        raw = bytearray(model.encode_generation(generation(), b"payload"))
        raw[model.OBJECT_HEADER.size] ^= 1
        raw[-32:] = hashlib.sha256(raw[:-32]).digest()
        with self.assertRaisesRegex(ValueError, "stored-generation checksum"):
            model.decode_generation(bytes(raw))

    def test_none_selects_with_internal_seal_and_empty_wire_value(self):
        raw = model.encode_generation(generation(algorithm=0), b"payload")
        self.assertEqual(model.decode_generation(raw).checksum, b"")
        entry = model.Entry(0, model.reference(raw))
        slot = model.encode_manifest(manifest(1, [entry]))
        self.assertEqual(model.select_cold(slot, None, {(0, 1): raw}).sequence,
                         1)
        self.assertEqual(model.response_checksum(raw, 1, 2), (0, b""))
        self.assertEqual(model.synthetic_hole_checksum(0, 3), (0, b""))
        damaged = bytearray(raw)
        damaged[-1] ^= 1
        with self.assertRaisesRegex(ValueError, "missing or changed"):
            model.select_cold(slot, None, {(0, 1): bytes(damaged)})

    def test_unsupported_nonzero_stored_algorithm_refuses(self):
        raw = bytearray(model.encode_generation(
            generation(algorithm=4), b"payload"))
        struct.pack_into("!I", raw, model.OBJECT_HEADER.size - 8, 6)
        raw[-model.HASH_BYTES:] = hashlib.sha256(
            raw[:-model.HASH_BYTES]).digest()
        with self.assertRaisesRegex(ValueError, "unsupported stored"):
            model.decode_generation(bytes(raw))

    def test_two_valid_slots_select_complete_newer_generation(self):
        before = model.encode_generation(generation(1), b"prior")
        after = model.encode_generation(generation(2), b"newer")
        previous = model.Entry(0, model.reference(before))
        current = model.Entry(0, model.reference(after),
                              predecessor=model.reference(before))
        slot_a = model.encode_manifest(manifest(1, [previous]))
        slot_b = model.encode_manifest(manifest(2, [current]))
        selected = model.select_cold(slot_a, slot_b,
                                     {(0, 1): before, (0, 2): after})
        self.assertEqual(selected.sequence, 2)
        self.assertEqual(selected.entries, (current,))

    def test_missing_changed_or_wrong_file_reference_refuses(self):
        raw = model.encode_generation(generation(), b"payload")
        ref = model.reference(raw)
        slot = model.encode_manifest(manifest(1, [model.Entry(0, ref)]))
        with self.assertRaisesRegex(ValueError, "missing or changed"):
            model.select_cold(slot, None, {})
        altered = raw[:-1] + bytes([raw[-1] ^ 1])
        with self.assertRaisesRegex(ValueError, "missing or changed"):
            model.select_cold(slot, None, {(0, 1): altered})
        other = model.encode_generation(replace(generation(),
                                                file_id=b"x" * 16), b"payload")
        other_slot = model.encode_manifest(manifest(
            1, [model.Entry(0, model.reference(other))]))
        with self.assertRaisesRegex(ValueError, "generation identity"):
            model.select_cold(other_slot, None, {(0, 1): other})

    def test_wrong_superblock_or_inode_reference_refuses(self):
        raw = model.encode_generation(generation(), b"payload")
        ref = model.reference(raw)
        for changed in (manifest(1, [model.Entry(0, ref)],
                                 super_id=b"x" * 16),
                        manifest(1, [model.Entry(0, ref)], inode_no=18)):
            with self.subTest(changed=changed):
                slot = model.encode_manifest(changed)
                with self.assertRaisesRegex(ValueError, "generation identity"):
                    model.select_cold(slot, None, {(0, 1): raw})

    def test_present_invalid_slot_does_not_silently_choose_old(self):
        raw = model.encode_generation(generation(), b"payload")
        slot = model.encode_manifest(manifest(
            1, [model.Entry(0, model.reference(raw))]))
        damaged = slot[:-1] + bytes([slot[-1] ^ 1])
        with self.assertRaisesRegex(ValueError, "manifest digest"):
            model.select_cold(slot, damaged, {(0, 1): raw})

    def test_equal_sequence_divergence_and_cross_file_slots_refuse(self):
        raw = model.encode_generation(generation(), b"payload")
        entry = model.Entry(0, model.reference(raw))
        first = model.encode_manifest(manifest(1, [entry]))
        different = model.encode_manifest(manifest(1, [entry], file=b"x" * 16))
        with self.assertRaisesRegex(ValueError, "different files"):
            model.select_cold(first, different, {(0, 1): raw})
        for changed in (manifest(1, [entry], super_id=b"x" * 16),
                        manifest(1, [entry], inode_no=18)):
            with self.subTest(changed=changed):
                with self.assertRaisesRegex(ValueError, "different files"):
                    model.select_cold(first, model.encode_manifest(changed),
                                      {(0, 1): raw})
        different = model.encode_manifest(replace(manifest(1, [entry]),
                                                  high_water=65))
        with self.assertRaisesRegex(ValueError, "ambiguous equal-sequence"):
            model.select_cold(first, different, {(0, 1): raw})
        self.assertEqual(model.select_cold(first, first, {(0, 1): raw}).sequence,
                         1)

    def test_duplicate_index_and_trailer_refuse(self):
        raw = model.encode_generation(generation(), b"payload")
        entry = model.Entry(0, model.reference(raw))
        with self.assertRaisesRegex(ValueError, "invalid manifest entry"):
            model.encode_manifest(manifest(1, [entry, entry]))
        slot = model.encode_manifest(manifest(1, [entry]))
        with self.assertRaisesRegex(ValueError, "length or trailer"):
            model.decode_manifest(slot + b"x")

    def test_header_limit_is_checked_before_any_entry_decode(self):
        slot = bytearray(model.encode_manifest(manifest(1, [])))
        struct.pack_into("!I", slot, model.MANIFEST_HEADER.size - 4,
                         model.MAX_ENTRIES + 1)
        with self.assertRaisesRegex(ValueError, "invalid manifest header"):
            model.decode_manifest(bytes(slot))
        with self.assertRaisesRegex(ValueError, "no manifest slot"):
            model.select_cold(None, None, {})

    def test_high_water_is_chunk_count_and_bounds_rows(self):
        raw = model.encode_generation(generation(), b"payload")
        entry = model.Entry(0, model.reference(raw))
        one = replace(manifest(1, [entry]), high_water=1)
        self.assertEqual(model.decode_manifest(model.encode_manifest(one)), one)
        with self.assertRaisesRegex(ValueError, "invalid manifest entry"):
            model.encode_manifest(replace(one, high_water=0))
        with self.assertRaisesRegex(ValueError, "invalid manifest identity"):
            model.encode_manifest(replace(one,
                                          high_water=model.MAX_CHUNKS + 1))
        empty = replace(manifest(1, []), high_water=0)
        self.assertEqual(model.decode_manifest(model.encode_manifest(empty)),
                         empty)
        slot = bytearray(model.encode_manifest(one))
        struct.pack_into("!Q", slot, 84, 0)
        slot[-model.HASH_BYTES:] = hashlib.sha256(
            slot[:-model.HASH_BYTES]).digest()
        with self.assertRaisesRegex(ValueError, "invalid manifest entry"):
            model.decode_manifest(bytes(slot))
        struct.pack_into("!Q", slot, 84, model.MAX_CHUNKS + 1)
        with self.assertRaisesRegex(ValueError, "invalid manifest header"):
            model.decode_manifest(bytes(slot))

    def test_coverage_tag_is_separate_from_checksum_algorithm(self):
        raw = bytearray(model.encode_generation(generation(), b"payload"))
        struct.pack_into("!I", raw, 12, 0)
        with self.assertRaisesRegex(ValueError, "invalid generation header"):
            model.decode_generation(bytes(raw))
        slot = bytearray(model.encode_manifest(manifest(1, [])))
        struct.pack_into("!I", slot, 12, 0)
        with self.assertRaisesRegex(ValueError, "invalid manifest header"):
            model.decode_manifest(bytes(slot))

    def test_object_length_and_algorithm_bounds(self):
        with self.assertRaisesRegex(ValueError, "payload length"):
            model.encode_generation(generation(), b"")
        with self.assertRaisesRegex(ValueError, "identity or algorithm"):
            model.encode_generation(generation(algorithm=-1), b"data")
        raw = bytearray(model.encode_generation(generation(), b"data"))
        # Payload length follows the final identity and algorithm fields.
        struct.pack_into("!I", raw, model.OBJECT_HEADER.size - 12,
                         model.MAX_PAYLOAD + 1)
        with self.assertRaisesRegex(ValueError, "invalid generation header"):
            model.decode_generation(bytes(raw))

    def test_manifest_entry_cap_and_invalid_reference(self):
        invalid = model.Entry(0, model.Reference(1, model.ZERO_HASH))
        with self.assertRaisesRegex(ValueError, "invalid manifest entry"):
            model.encode_manifest(manifest(1, [invalid]))
        oversized = model.Entry(0, model.Reference(1 << 64, b"a" * 32))
        with self.assertRaisesRegex(ValueError, "invalid manifest entry"):
            model.encode_manifest(manifest(1, [oversized]))
        predecessor_only = model.Entry(0, model.EMPTY, predecessor=
                                       model.Reference(1, b"a" * 32))
        with self.assertRaisesRegex(ValueError, "invalid manifest entry"):
            model.encode_manifest(manifest(1, [predecessor_only]))
        entries = tuple(model.Entry(i, model.Reference(1, b"a" * 32))
                        for i in range(model.MAX_ENTRIES + 1))
        with self.assertRaisesRegex(ValueError, "identity or count"):
            model.encode_manifest(manifest(1, entries))


if __name__ == "__main__":
    unittest.main()
