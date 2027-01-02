/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_manifest_codec.h"

/* Independently packed Python literal: one committed generation at index 0. */
static const char literal_hex[] =
	"464656324d4e46340000000400000001000000600102030405060708090a0b0c0d0e0f"
	"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f30"
	"000000000000001100000000000000020000000000001000000000010000000000000000"
	"00000000000000070102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
	"00000000000000000000000000000000000000000000000000000000000000000000000000000000"
	"00000000000000000000000000000000000000000000000000000000000000000000000000000000"
	"7319017a75a715e14656222051eb9d516f1851e99935726575b60bc3dd1e9e53";

static uint8_t hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return (uint8_t)(c - '0');
	return (uint8_t)(c - 'a' + 10);
}

static void literal(uint8_t out[256])
{
	ck_assert_uint_eq(strlen(literal_hex), 512);
	for (size_t i = 0; i < 256; i++)
		out[i] = (hex_nibble(literal_hex[2 * i]) << 4) |
			 hex_nibble(literal_hex[2 * i + 1]);
}

static void reseal(uint8_t *bytes, size_t length)
{
	ck_assert_ptr_nonnull(SHA256(bytes, length - SHA256_DIGEST_LENGTH,
				     bytes + length - SHA256_DIGEST_LENGTH));
}

static void refuse_unchanged(const uint8_t *bytes, size_t length)
{
	struct reffs_v4_manifest *sentinel = (void *)0x1;
	struct reffs_v4_manifest *out = sentinel;
	ck_assert_int_ne(reffs_v4_manifest_decode(bytes, length, &out), 0);
	ck_assert_ptr_eq(out, sentinel);
}

START_TEST(test_literal_success)
{
	uint8_t bytes[256];
	struct reffs_v4_manifest *out = NULL;
	literal(bytes);
	ck_assert_int_eq(reffs_v4_manifest_decode(bytes, sizeof(bytes), &out),
			 0);
	ck_assert_ptr_nonnull(out);
	ck_assert_uint_eq(out->inode_no, 17);
	ck_assert_uint_eq(out->sequence, 2);
	ck_assert_uint_eq(out->high_water, 4096);
	ck_assert_uint_eq(out->count, 1);
	ck_assert_uint_eq(out->entries[0].index, 0);
	ck_assert_uint_eq(out->entries[0].committed.generation_id, 7);
	ck_assert_uint_eq(out->entries[0].private_ref.generation_id, 0);
	ck_assert_uint_eq(out->entries[0].predecessor.generation_id, 0);
	ck_assert_uint_eq(out->store_id[0], 1);
	ck_assert_uint_eq(out->file_id[15], 48);
	reffs_v4_manifest_free(out);
}
END_TEST

static void encode_refuses_unchanged(const struct reffs_v4_manifest *manifest,
				     size_t capacity, int expected)
{
	uint8_t bytes[384];
	size_t length = 77;

	memset(bytes, 0xa5, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_manifest_encode(manifest, bytes, capacity,
						  &length),
			 expected);
	ck_assert_uint_eq(length, 77);
	for (size_t i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
}

START_TEST(test_encode_matches_independent_manifest)
{
	uint8_t original[256], encoded[256];
	struct reffs_v4_manifest *manifest = NULL;
	size_t length = 0;

	literal(original);
	ck_assert_int_eq(reffs_v4_manifest_decode(original, sizeof(original),
						  &manifest),
			 0);
	ck_assert_int_eq(reffs_v4_manifest_encode(manifest, encoded,
						  sizeof(encoded), &length),
			 0);
	ck_assert_uint_eq(length, sizeof(original));
	ck_assert_mem_eq(encoded, original, length);
	encode_refuses_unchanged(manifest, sizeof(encoded) - 1, -ENOSPC);
	memset(manifest->entries[0].committed.digest, 0, 32);
	encode_refuses_unchanged(manifest, sizeof(encoded), -EINVAL);
	manifest->entries[0].committed.generation_id = 0;
	encode_refuses_unchanged(manifest, sizeof(encoded), -EINVAL);
	manifest->entries[0].committed.generation_id = 7;
	memcpy(manifest->entries[0].committed.digest, original + 112, 32);
	manifest->high_water = 0;
	encode_refuses_unchanged(manifest, sizeof(encoded), -EINVAL);
	reffs_v4_manifest_free(manifest);
}
END_TEST

START_TEST(test_length_header_and_seal_refusals)
{
	uint8_t bytes[257];
	literal(bytes);
	refuse_unchanged(bytes, 255);
	refuse_unchanged(bytes, 257);
	bytes[8] = 1; /* unsupported version, even with a valid seal */
	reseal(bytes, 256);
	refuse_unchanged(bytes, 256);
	literal(bytes);
	bytes[92] = 1; /* count exceeds cap */
	reseal(bytes, 256);
	refuse_unchanged(bytes, 256);
	literal(bytes);
	memset(bytes + 52, 0, 16); /* zero file birth identity */
	reseal(bytes, 256);
	refuse_unchanged(bytes, 256);
	literal(bytes);
	bytes[96] = 1; /* changed entry without resealing */
	refuse_unchanged(bytes, 256);
}
END_TEST

START_TEST(test_reference_and_order_refusals)
{
	uint8_t bytes[384] = { 0 };
	literal(bytes);
	bytes[104 + 7] = 0; /* nonzero digest with zero committed ID */
	reseal(bytes, 256);
	refuse_unchanged(bytes, 256);
	literal(bytes);
	memset(bytes + 112, 0, 32); /* nonzero ID with zero digest */
	reseal(bytes, 256);
	refuse_unchanged(bytes, 256);
	literal(bytes);
	bytes[92] = 0;
	bytes[93] = 0;
	bytes[94] = 0;
	bytes[95] = 2;
	memcpy(bytes + 224, bytes + 96, 128); /* duplicate index */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
}
END_TEST

START_TEST(test_empty_and_two_entry_success)
{
	uint8_t bytes[384] = { 0 };
	struct reffs_v4_manifest *out = NULL;
	literal(bytes);
	bytes[95] = 0;
	reseal(bytes, 128);
	ck_assert_int_eq(reffs_v4_manifest_decode(bytes, 128, &out), 0);
	ck_assert_uint_eq(out->count, 0);
	uint8_t encoded[384];
	size_t length = 0;
	ck_assert_int_eq(reffs_v4_manifest_encode(out, encoded, sizeof(encoded),
						  &length),
			 0);
	ck_assert_uint_eq(length, 128);
	ck_assert_mem_eq(encoded, bytes, length);
	reffs_v4_manifest_free(out);
	out = NULL;
	literal(bytes);
	bytes[95] = 2;
	memcpy(bytes + 224, bytes + 96, 128);
	bytes[224 + 7] = 1; /* next index */
	memset(bytes + 224 + 8, 0, 40); /* private-only generation */
	bytes[224 + 48 + 7] = 8;
	memset(bytes + 224 + 56, 0x77, 32);
	reseal(bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_manifest_decode(bytes, sizeof(bytes), &out),
			 0);
	ck_assert_uint_eq(out->count, 2);
	ck_assert_uint_eq(out->entries[1].index, 1);
	ck_assert_uint_eq(out->entries[1].committed.generation_id, 0);
	ck_assert_uint_eq(out->entries[1].private_ref.generation_id, 8);
	ck_assert_int_eq(reffs_v4_manifest_encode(out, encoded, sizeof(encoded),
						  &length),
			 0);
	ck_assert_uint_eq(length, sizeof(bytes));
	ck_assert_mem_eq(encoded, bytes, length);
	out->entries[1].index = out->entries[0].index;
	encode_refuses_unchanged(out, sizeof(encoded), -EINVAL);
	reffs_v4_manifest_free(out);
}
END_TEST

START_TEST(test_chunk_high_water_bounds_rows)
{
	uint8_t bytes[256];
	struct reffs_v4_manifest *out = NULL;
	literal(bytes);
	memset(bytes + 84, 0, 8);
	bytes[91] = 1; /* one chunk: index zero is valid */
	reseal(bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_manifest_decode(bytes, sizeof(bytes), &out),
			 0);
	ck_assert_uint_eq(out->high_water, 1);
	reffs_v4_manifest_free(out);
	memset(bytes + 84, 0, 8); /* same row is now beyond EOF */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
	bytes[89] = 0x10;
	bytes[91] = 1; /* MAX_CHUNKS + 1 */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_manifest_codec");
	TCase *tc = tcase_create("bounded syntax");
	tcase_add_test(tc, test_literal_success);
	tcase_add_test(tc, test_encode_matches_independent_manifest);
	tcase_add_test(tc, test_length_header_and_seal_refusals);
	tcase_add_test(tc, test_reference_and_order_refusals);
	tcase_add_test(tc, test_empty_and_two_entry_success);
	tcase_add_test(tc, test_chunk_high_water_bounds_rows);
	suite_add_tcase(suite, tc);
	SRunner *runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	int failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
