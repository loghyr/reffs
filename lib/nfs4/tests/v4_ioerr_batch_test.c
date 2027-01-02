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

#include "nfs4/v4_ioerr_batch.h"

/* Packed independently with Python struct and hashlib. */
static const char literal_hex[] =
	"5246494f424d3034000000040000011811111111111111111111111111111111"
	"2222222222222222222222222222222233333333333333333333333333333333"
	"00000000000000110000000000000009000000000000007b4444444444444444"
	"5555555555555555555555555555555500000000000000060000000300000000"
	"00000000000000000000000000001000aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa00000002000000005555555555555555"
	"5555555555555555555555555555555555555555555555556666666666666666"
	"66666666666666666666666666666666666666666666666629c6b50a09cb72ac"
	"d31fdb148a02d70499cbd4e3a62a1cea3c50b480db0b11eb";
static const char expected_name[] =
	"batch-120a3666dcc2b9562591f4dac2c5afb8b6900489d87df56f2109837cef0bfd82.rec";

static uint8_t nibble(char c)
{
	return c <= '9' ? (uint8_t)(c - '0') : (uint8_t)(c - 'a' + 10);
}

static void literal(uint8_t bytes[280])
{
	ck_assert_uint_eq(strlen(literal_hex), 560);
	for (size_t i = 0; i < 280; i++)
		bytes[i] = (nibble(literal_hex[i * 2]) << 4) |
			   nibble(literal_hex[i * 2 + 1]);
}

static void reseal(uint8_t bytes[280])
{
	static const char domain[] = "REFFS-V4-IOERR-BATCH";
	uint8_t input[sizeof(domain) + 248];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 248);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 248));
}

START_TEST(test_independent_literal_and_key_roundtrip)
{
	uint8_t bytes[280], seals[64] = { 0 }, encoded[280];
	struct reffs_v4_ioerr_batch batch = { 0 };
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	size_t written = 0;

	literal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, sizeof(bytes),
						     &batch, seals, 2),
			 0);
	ck_assert_uint_eq(batch.inode_no, 17);
	ck_assert_uint_eq(batch.grant_serial, 9);
	ck_assert_uint_eq(batch.clientid, 123);
	ck_assert_uint_eq(batch.reclaim, 0);
	ck_assert_uint_eq(batch.layout_type, 6);
	ck_assert_uint_eq(batch.iomode, 3);
	ck_assert_uint_eq(batch.length, 4096);
	ck_assert_uint_eq(batch.receipt_count, 2);
	ck_assert_ptr_eq(batch.receipt_seals, seals);
	ck_assert_mem_eq(seals, bytes + 184, sizeof(seals));
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	ck_assert_str_eq(name, expected_name);
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&batch, encoded,
						     sizeof(encoded), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_mem_eq(encoded, bytes, sizeof(bytes));
}
END_TEST

START_TEST(test_decode_refusal_keeps_all_outputs)
{
	uint8_t bytes[281], seals[64];
	struct reffs_v4_ioerr_batch batch = { .inode_no = 99 };

	literal(bytes);
	memset(seals, 0xa5, sizeof(seals));
	ck_assert_int_ne(
		reffs_v4_ioerr_batch_decode(bytes, 279, &batch, seals, 2), 0);
	ck_assert_int_ne(
		reffs_v4_ioerr_batch_decode(bytes, 281, &batch, seals, 2), 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, 280, &batch, seals,
						     1),
			 -ENOSPC);
	ck_assert_uint_eq(batch.inode_no, 99);
	ck_assert_uint_eq(seals[0], 0xa5);
	bytes[144] ^= 1;
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, 280, &batch, seals,
						     2),
			 -EBADMSG);
	literal(bytes);
	bytes[184] ^= 1;
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, 280, &batch, seals,
						     2),
			 -EBADMSG);
	literal(bytes);
	bytes[180] = 1;
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, 280, &batch, seals,
						     2),
			 -EINVAL);
	literal(bytes);
	memset(bytes + 48, 0, 16);
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, 280, &batch, seals,
						     2),
			 -EBADMSG);
	ck_assert_uint_eq(batch.inode_no, 99);
	ck_assert_uint_eq(seals[0], 0xa5);
}
END_TEST

START_TEST(test_encode_bounds_and_name_excludes_report_bytes)
{
	uint8_t bytes[280], seals[64], out[280];
	struct reffs_v4_ioerr_batch batch = { 0 };
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN], changed_name[sizeof(name)];
	size_t written = 77;

	literal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, sizeof(bytes),
						     &batch, seals, 2),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&batch, out, 279,
						     &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 77);
	ck_assert_uint_eq(out[0], 0xa5);
	batch.raw_body_digest[0] ^= 1;
	seals[0] ^= 1;
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, changed_name,
						   sizeof(changed_name)),
			 0);
	ck_assert_str_eq(changed_name, name);
	batch.receipt_count = 1;
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, changed_name,
						   sizeof(changed_name)),
			 0);
	ck_assert_str_eq(changed_name, name);
	batch.receipt_count = 0;
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&batch, out, sizeof(out),
						     &written),
			 -EINVAL);
	batch.receipt_count = 2;
	batch.offset = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&batch, out, sizeof(out),
						     &written),
			 -EINVAL);
	ck_assert_uint_eq(written, 77);
	ck_assert_uint_eq(out[0], 0xa5);
}
END_TEST

START_TEST(test_identity_fields_and_count_validation)
{
	uint8_t bytes[280], seals[64], encoded[280];
	struct reffs_v4_ioerr_batch batch = { 0 };
	char original[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char changed[REFFS_V4_IOERR_BATCH_NAME_LEN];
	size_t written = 0;

	literal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, sizeof(bytes),
						     &batch, seals, 2),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, original,
						   sizeof(original)),
			 0);
	batch.grant_serial++;
	ck_assert_int_eq(
		reffs_v4_ioerr_batch_name(&batch, changed, sizeof(changed)), 0);
	ck_assert_str_ne(original, changed);
	batch.grant_serial--;
	batch.reclaim = 1;
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&batch, encoded,
						     sizeof(encoded), &written),
			 0);
	ck_assert_int_eq(
		reffs_v4_ioerr_batch_name(&batch, changed, sizeof(changed)), 0);
	ck_assert_str_ne(original, changed);
	batch.reclaim = 2;
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&batch, encoded,
						     sizeof(encoded), &written),
			 -EINVAL);
	literal(bytes);
	bytes[179] = 3; /* length remains for two receipts */
	reseal(bytes);
	batch.inode_no = 99;
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, sizeof(bytes),
						     &batch, seals, 2),
			 -EINVAL);
	ck_assert_uint_eq(batch.inode_no, 99);
	literal(bytes);
	bytes[119] = 7; /* another layout type with a valid seal */
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(bytes, sizeof(bytes),
						     &batch, seals, 2),
			 -EBADMSG);
	ck_assert_uint_eq(batch.inode_no, 99);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 return-batch syntax");
	TCase *cases = tcase_create("offline codec");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_independent_literal_and_key_roundtrip);
	tcase_add_test(cases, test_decode_refusal_keeps_all_outputs);
	tcase_add_test(cases,
		       test_encode_bounds_and_name_excludes_report_bytes);
	tcase_add_test(cases, test_identity_fields_and_count_validation);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
