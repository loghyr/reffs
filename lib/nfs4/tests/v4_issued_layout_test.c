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
#include <openssl/sha.h>

#include "nfs4/v4_issued_layout.h"

/* Independently packed with Python struct and hashlib. */
static const char literal_hex[] =
	"524647524e54303400000004000000b40102030405060708090a0b0c0d0e0f10"
	"2122232425262728292a2b2c2d2e2f304142434445464748494a4b4c4d4e4f50"
	"0102030405060708000000000000000900010002000000038182838485868788"
	"9192939495969798999a9b9c9d9e9fa000000000000010000000000000002000"
	"0000000200000005000000040000000075222e876485c74c0f34b9e6489163c5"
	"29a237da8e7325513c6c4ad93261a291deadbeef";

static uint8_t nibble(char c)
{
	return c <= '9' ? (uint8_t)(c - '0') : (uint8_t)(c - 'a' + 10);
}

static void literal(uint8_t bytes[180])
{
	ck_assert_uint_eq(strlen(literal_hex), 360);
	for (size_t i = 0; i < 180; i++)
		bytes[i] = (nibble(literal_hex[i * 2]) << 4) |
			   nibble(literal_hex[i * 2 + 1]);
}

static void reseal(uint8_t bytes[180])
{
	static const char domain[] = "REFFS-V4-ISSUED-LAYOUT";
	uint8_t input[sizeof(domain) + 144 + 4];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 144);
	memcpy(input + sizeof(domain) + 144, bytes + 176, 4);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 144));
}

START_TEST(test_independent_literal_roundtrip)
{
	uint8_t bytes[180], body[4] = { 0 }, encoded[sizeof(bytes)];
	struct reffs_v4_issued_layout record = { 0 };
	size_t written = 0;

	literal(bytes);
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, sizeof(bytes),
						       &record, body,
						       sizeof(body)),
			 0);
	ck_assert_uint_eq(record.inode_no, UINT64_C(0x0102030405060708));
	ck_assert_uint_eq(record.grant_serial, 9);
	ck_assert_uint_eq(record.clientid, UINT64_C(0x0001000200000003));
	ck_assert_uint_eq(record.offset, 4096);
	ck_assert_uint_eq(record.length, 8192);
	ck_assert_uint_eq(record.iomode, 2);
	ck_assert_uint_eq(record.encoding, 5);
	ck_assert_uint_eq(record.body_len, 4);
	ck_assert_ptr_eq(record.body, body);
	ck_assert_mem_eq(body, "\xde\xad\xbe\xef", sizeof(body));
	ck_assert_int_eq(reffs_v4_issued_layout_encode(
				 &record, encoded, sizeof(encoded), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_mem_eq(encoded, bytes, sizeof(bytes));
}
END_TEST

START_TEST(test_decode_refusal_preserves_outputs)
{
	uint8_t bytes[181], body[4];
	struct reffs_v4_issued_layout record = { .inode_no = 99 };

	literal(bytes);
	memset(body, 0xa5, sizeof(body));
	ck_assert_int_ne(reffs_v4_issued_layout_decode(bytes, 179, &record,
						       body, sizeof(body)),
			 0);
	ck_assert_int_ne(reffs_v4_issued_layout_decode(bytes, 181, &record,
						       body, sizeof(body)),
			 0);
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, 180, &record,
						       body, 3),
			 -ENOSPC);
	ck_assert_uint_eq(record.inode_no, 99);
	ck_assert_uint_eq(body[0], 0xa5);

	bytes[176] ^= 1;
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, 180, &record,
						       body, sizeof(body)),
			 -EBADMSG);
	literal(bytes);
	bytes[96] ^= 1;
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, 180, &record,
						       body, sizeof(body)),
			 -EBADMSG);
	literal(bytes);
	bytes[140] = 1;
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, 180, &record,
						       body, sizeof(body)),
			 -EINVAL);
	literal(bytes);
	memset(bytes + 48, 0, 16);
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, 180, &record,
						       body, sizeof(body)),
			 -EBADMSG);
	ck_assert_uint_eq(record.inode_no, 99);
	ck_assert_uint_eq(body[0], 0xa5);
}
END_TEST

START_TEST(test_encode_bounds_and_unchanged_output)
{
	uint8_t bytes[180], body[4], out[sizeof(bytes)];
	struct reffs_v4_issued_layout record = { 0 };
	size_t written = 77;

	literal(bytes);
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, sizeof(bytes),
						       &record, body,
						       sizeof(body)),
			 0);
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_issued_layout_encode(&record, out, 179,
						       &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 77);
	ck_assert_uint_eq(out[0], 0xa5);
	record.length = 0;
	ck_assert_int_eq(reffs_v4_issued_layout_encode(&record, out,
						       sizeof(out), &written),
			 -EINVAL);
	record.length = 8192;
	record.offset = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_issued_layout_encode(&record, out,
						       sizeof(out), &written),
			 -EINVAL);
	record.offset = 4096;
	record.body_len = REFFS_V4_ISSUED_LAYOUT_MAX_BODY + 1;
	ck_assert_int_eq(reffs_v4_issued_layout_encode(&record, out,
						       sizeof(out), &written),
			 -EINVAL);
	ck_assert_uint_eq(written, 77);
	ck_assert_uint_eq(out[0], 0xa5);
}
END_TEST

START_TEST(test_maximum_body_roundtrip)
{
	uint8_t bytes[180], small_body[4];
	struct reffs_v4_issued_layout record = { 0 }, decoded = { 0 };
	uint8_t *body, *out, *copy;
	size_t written = 0;

	literal(bytes);
	ck_assert_int_eq(reffs_v4_issued_layout_decode(bytes, sizeof(bytes),
						       &record, small_body,
						       sizeof(small_body)),
			 0);
	body = malloc(REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	out = malloc(REFFS_V4_ISSUED_LAYOUT_MAX_LEN);
	copy = malloc(REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	ck_assert_ptr_nonnull(body);
	ck_assert_ptr_nonnull(out);
	ck_assert_ptr_nonnull(copy);
	for (size_t i = 0; i < REFFS_V4_ISSUED_LAYOUT_MAX_BODY; i++)
		body[i] = (uint8_t)i;
	record.body = body;
	record.body_len = REFFS_V4_ISSUED_LAYOUT_MAX_BODY;
	ck_assert_int_eq(reffs_v4_issued_layout_encode(
				 &record, out, REFFS_V4_ISSUED_LAYOUT_MAX_LEN,
				 &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_ISSUED_LAYOUT_MAX_LEN);
	ck_assert_int_eq(
		reffs_v4_issued_layout_decode(out, written, &decoded, copy,
					      REFFS_V4_ISSUED_LAYOUT_MAX_BODY),
		0);
	ck_assert_mem_eq(body, copy, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	ck_assert_uint_eq(decoded.grant_serial, 9);
	free(copy);
	free(out);
	free(body);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 issued-layout syntax");
	TCase *cases = tcase_create("offline codec");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_independent_literal_roundtrip);
	tcase_add_test(cases, test_decode_refusal_preserves_outputs);
	tcase_add_test(cases, test_encode_bounds_and_unchanged_output);
	tcase_add_test(cases, test_maximum_body_roundtrip);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
