/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <check.h>
#include <openssl/evp.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_retained_generation_codec.h"

static const uint8_t payload[] = { 0xaa, 0xbb, 0xcc };
/* Independently packed XDR header, CRC32 and domain-sealed object. */
static const char literal_hex[] =
	"5246563447454e5200000001000000980102030405060708090a0b0c0d0e0f"
	"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f30"
	"3132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f50"
	"0000000000000011000000000000000300000007000000080000000000000009"
	"0000000a0000000b0000000c0000000100000004000000037b76dfccaabbcc"
	"5d6a099e87c17940c812cda1a7819c3f4d7364b7b2ab6e90c50e8307636f178d";

static uint8_t nibble(char c)
{
	return c <= '9' ? (uint8_t)(c - '0') : (uint8_t)(c - 'a' + 10);
}

static struct reffs_v4_retained_generation fixture(void)
{
	struct reffs_v4_retained_generation record = { 0 };
	chunk_guard4 guard = { .cg_gen_id = 7, .cg_client_id = 8 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };

	for (unsigned int i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.super_id[i] = i + 17;
		record.file_id[i] = i + 33;
		record.generation_id[i] = i + 49;
		record.predecessor_id[i] = i + 65;
	}
	record.inode_no = 17;
	record.index = 3;
	record.guard_gen = guard.cg_gen_id;
	record.guard_client = guard.cg_client_id;
	record.owner_cohort = owner.co_cohort_id;
	record.owner_client = owner.co_client_id;
	record.owner_id = owner.co_id;
	record.payload_id = 12;
	record.algorithm = CHECKSUM_ALG_CRC32;
	record.payload = payload;
	record.payload_len = sizeof(payload);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 record.algorithm, &guard, &owner,
				 record.payload_id, record.payload,
				 record.payload_len, record.checksum,
				 &record.checksum_len),
			 0);
	return record;
}

static void reseal(uint8_t *bytes, size_t length)
{
	static const char domain[] = "REFFS-V4-RETAINED-GENERATION";
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int written = 0;

	ck_assert_ptr_nonnull(ctx);
	ck_assert(EVP_DigestInit_ex(ctx, EVP_sha256(), NULL));
	ck_assert(EVP_DigestUpdate(ctx, domain, sizeof(domain) - 1));
	ck_assert(EVP_DigestUpdate(ctx, bytes, length - 32));
	ck_assert(EVP_DigestFinal_ex(ctx, bytes + length - 32, &written));
	ck_assert_uint_eq(written, 32);
	EVP_MD_CTX_free(ctx);
}

static size_t encoded_fixture(uint8_t bytes[256])
{
	struct reffs_v4_retained_generation record = fixture();
	uint8_t expected[191];
	size_t length = 0;

	ck_assert_uint_eq(strlen(literal_hex), sizeof(expected) * 2);
	for (size_t i = 0; i < sizeof(expected); i++)
		expected[i] = nibble(literal_hex[2 * i]) << 4 |
			      nibble(literal_hex[2 * i + 1]);
	ck_assert_mem_eq(record.checksum, "\x7b\x76\xdf\xcc", 4);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&record, bytes,
							     256, &length),
			 0);
	ck_assert_uint_eq(length, 191);
	ck_assert_mem_eq(bytes, expected, length);
	return length;
}

START_TEST(test_roundtrip_and_canonical_checksum)
{
	uint8_t bytes[256];
	struct reffs_v4_retained_generation result = { 0 };
	size_t length = encoded_fixture(bytes);

	ck_assert_int_eq(
		reffs_v4_retained_generation_decode(bytes, length, &result), 0);
	ck_assert_uint_eq(result.inode_no, 17);
	ck_assert_uint_eq(result.index, 3);
	ck_assert_uint_eq(result.guard_gen, 7);
	ck_assert_uint_eq(result.guard_client, 8);
	ck_assert_uint_eq(result.owner_cohort, 9);
	ck_assert_uint_eq(result.owner_client, 10);
	ck_assert_uint_eq(result.owner_id, 11);
	ck_assert_uint_eq(result.payload_id, 12);
	ck_assert_uint_eq(result.checksum_len, 4);
	ck_assert_mem_eq(result.payload, payload, sizeof(payload));
	ck_assert_ptr_eq(result.payload, bytes + 156);
}
END_TEST

START_TEST(test_decode_refusal_preserves_output)
{
	uint8_t bytes[256], changed[256];
	struct reffs_v4_retained_generation result = {
		.inode_no = 99, .payload = (const uint8_t *)1
	};
	size_t length = encoded_fixture(bytes);

	memcpy(changed, bytes, length);
	changed[length - 33] ^= 1;
	ck_assert_int_ne(reffs_v4_retained_generation_decode(changed, length,
							     &result),
			 0);
	ck_assert_uint_eq(result.inode_no, 99);
	ck_assert_ptr_eq(result.payload, (const uint8_t *)1);
	memcpy(changed, bytes, length);
	memset(changed + 64, 0, 16);
	reseal(changed, length);
	ck_assert_int_ne(reffs_v4_retained_generation_decode(changed, length,
							     &result),
			 0);
	ck_assert_uint_eq(result.inode_no, 99);
	memcpy(changed, bytes, length);
	changed[156] ^= 1;
	reseal(changed, length);
	ck_assert_int_eq(reffs_v4_retained_generation_decode(changed, length,
							     &result),
			 -EBADMSG);
	ck_assert_uint_eq(result.inode_no, 99);
	ck_assert_int_ne(reffs_v4_retained_generation_decode(bytes, length - 1,
							     &result),
			 0);
	ck_assert_uint_eq(result.inode_no, 99);
}
END_TEST

START_TEST(test_encode_refusal_preserves_output)
{
	struct reffs_v4_retained_generation record = fixture();
	uint8_t bytes[256];
	size_t length = 77;

	memset(bytes, 0xa5, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&record, bytes,
							     190, &length),
			 -ENOSPC);
	ck_assert_uint_eq(length, 77);
	for (size_t i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
	record.checksum[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &record, bytes, sizeof(bytes), &length),
			 -EBADMSG);
	ck_assert_uint_eq(length, 77);
	record = fixture();
	record.payload_len = REFFS_V4_RETAINED_GENERATION_MAX_PAYLOAD + 1;
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &record, bytes, sizeof(bytes), &length),
			 -EINVAL);
	ck_assert_uint_eq(length, 77);
	record = fixture();
	memcpy(record.predecessor_id, record.generation_id, 16);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &record, bytes, sizeof(bytes), &length),
			 -EINVAL);
	ck_assert_uint_eq(length, 77);
}
END_TEST

START_TEST(test_canonical_metadata_refusals)
{
	uint8_t bytes[256], changed[256];
	struct reffs_v4_retained_generation result = { .inode_no = 99 };
	size_t length = encoded_fixture(bytes);
	const size_t covered[] = { 112, 116, 120, 128, 132, 136, 152 };

	for (size_t i = 0; i < sizeof(covered) / sizeof(covered[0]); i++) {
		memcpy(changed, bytes, length);
		changed[covered[i]] ^= 1;
		reseal(changed, length);
		ck_assert_int_eq(reffs_v4_retained_generation_decode(
					 changed, length, &result),
				 -EBADMSG);
		ck_assert_uint_eq(result.inode_no, 99);
	}
}
END_TEST

START_TEST(test_header_and_length_refusals)
{
	uint8_t bytes[256], changed[256];
	struct reffs_v4_retained_generation result = { .inode_no = 99 };
	size_t length = encoded_fixture(bytes);
	const size_t offsets[] = { 0, 11, 15, 145, 151 };

	for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
		memcpy(changed, bytes, length);
		changed[offsets[i]] ^= 1;
		reseal(changed, length);
		ck_assert_int_ne(reffs_v4_retained_generation_decode(
					 changed, length, &result),
				 0);
		ck_assert_uint_eq(result.inode_no, 99);
	}
	ck_assert_int_ne(reffs_v4_retained_generation_decode(bytes, length + 1,
							     &result),
			 0);
	ck_assert_uint_eq(result.inode_no, 99);
}
END_TEST

START_TEST(test_none_still_requires_object_seal)
{
	struct reffs_v4_retained_generation record = fixture();
	struct reffs_v4_retained_generation result = { .inode_no = 99 };
	uint8_t bytes[256];
	size_t length = 0;

	record.algorithm = CHECKSUM_ALG_NONE;
	record.checksum_len = 0;
	memset(record.checksum, 0, sizeof(record.checksum));
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &record, bytes, sizeof(bytes), &length),
			 0);
	ck_assert_uint_eq(length, 187);
	ck_assert_int_eq(
		reffs_v4_retained_generation_decode(bytes, length, &result), 0);
	ck_assert_uint_eq(result.checksum_len, 0);
	bytes[152] ^= 1;
	result.inode_no = 99;
	ck_assert_int_eq(reffs_v4_retained_generation_decode(bytes, length,
							     &result),
			 -EBADMSG);
	ck_assert_uint_eq(result.inode_no, 99);
}
END_TEST

START_TEST(test_manifest_reference_join)
{
	struct reffs_v4_retained_manifest *manifest;
	struct reffs_v4_retained_generation record = fixture();
	struct reffs_v4_retained_generation result = { .inode_no = 99 };
	uint8_t bytes[256];
	size_t length;

	manifest = calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));
	ck_assert_ptr_nonnull(manifest);
	memcpy(manifest->store_id, record.store_id, 16);
	memcpy(manifest->super_id, record.super_id, 16);
	memcpy(manifest->file_id, record.file_id, 16);
	manifest->inode_no = record.inode_no;
	manifest->nominal_stride = 3;
	manifest->checksum_algorithm = CHECKSUM_ALG_CRC32;
	manifest->high_water = 4;
	manifest->count = 1;
	manifest->rows[0].index = record.index;
	memcpy(manifest->rows[0].visible_id, record.generation_id, 16);
	length = encoded_fixture(bytes);
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_VISIBLE, bytes,
				 length, &result),
			 0);
	ck_assert_uint_eq(result.inode_no, 17);
	result.inode_no = 99;
	manifest->nominal_stride = 2;
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_VISIBLE, bytes,
				 length, &result),
			 -EBADMSG);
	ck_assert_uint_eq(result.inode_no, 99);
	manifest->nominal_stride = 3;
	manifest->checksum_algorithm = CHECKSUM_ALG_CRC32C;
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_VISIBLE, bytes,
				 length, &result),
			 -EBADMSG);
	ck_assert_uint_eq(result.inode_no, 99);
	manifest->checksum_algorithm = CHECKSUM_ALG_CRC32;
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_SUCCESSOR,
				 bytes, length, &result),
			 -ENOENT);
	ck_assert_uint_eq(result.inode_no, 99);
	manifest->rows[0].visible_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_VISIBLE, bytes,
				 length, &result),
			 -EBADMSG);
	ck_assert_uint_eq(result.inode_no, 99);
	manifest->rows[0].visible_id[0] ^= 1;
	manifest->file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_VISIBLE, bytes,
				 length, &result),
			 -EBADMSG);
	ck_assert_uint_eq(result.inode_no, 99);
	free(manifest);
}
END_TEST

START_TEST(test_manifest_successor_and_predecessor_roles)
{
	struct reffs_v4_retained_manifest *manifest;
	struct reffs_v4_retained_generation record = fixture();
	struct reffs_v4_retained_generation result = { .inode_no = 99 };
	uint8_t bytes[256];
	size_t length = 0;

	manifest = calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));
	ck_assert_ptr_nonnull(manifest);
	memcpy(manifest->store_id, record.store_id, 16);
	memcpy(manifest->super_id, record.super_id, 16);
	memcpy(manifest->file_id, record.file_id, 16);
	manifest->inode_no = record.inode_no;
	manifest->nominal_stride = 3;
	manifest->checksum_algorithm = CHECKSUM_ALG_CRC32;
	manifest->high_water = 4;
	manifest->count = 1;
	manifest->rows[0].index = record.index;
	memcpy(manifest->rows[0].successor_id, record.generation_id, 16);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &record, bytes, sizeof(bytes), &length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_SUCCESSOR,
				 bytes, length, &result),
			 0);
	ck_assert_uint_eq(result.inode_no, 17);
	result.inode_no = 99;
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 2, REFFS_V4_RETAINED_SUCCESSOR,
				 bytes, length, &result),
			 -ENOENT);
	ck_assert_uint_eq(result.inode_no, 99);
	memcpy(manifest->rows[0].predecessor_id, record.generation_id, 16);
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, REFFS_V4_RETAINED_PREDECESSOR,
				 bytes, length, &result),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_join(
				 manifest, 3, 99, bytes, length, &result),
			 -EINVAL);
	free(manifest);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 retained generation");
	TCase *cases = tcase_create("offline codec and join");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_roundtrip_and_canonical_checksum);
	tcase_add_test(cases, test_decode_refusal_preserves_output);
	tcase_add_test(cases, test_encode_refusal_preserves_output);
	tcase_add_test(cases, test_canonical_metadata_refusals);
	tcase_add_test(cases, test_header_and_length_refusals);
	tcase_add_test(cases, test_none_still_requires_object_seal);
	tcase_add_test(cases, test_manifest_reference_join);
	tcase_add_test(cases, test_manifest_successor_and_predecessor_roles);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
