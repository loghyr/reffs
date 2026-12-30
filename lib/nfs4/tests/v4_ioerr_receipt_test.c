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

#include "nfs4/v4_ioerr_receipt.h"

/* Independently packed and sealed with Python's struct and hashlib. */
static const char literal_hex[] =
	"5246494f5243303400000004000000a00102030405060708090a0b0c0d0e0f10"
	"2122232425262728292a2b2c2d2e2f304142434445464748494a4b4c4d4e4f50"
	"01020304050607086162636465666768696a6b6c6d6e6f708182838485868788"
	"898a8b8c8d8e8f90112233445566778800000000000010000000000500000026"
	"bd4d1d4595e8317bb4353546ddbd4f433595d39712097fc52e40db8cc4bcf53b";

static uint8_t nibble(char c)
{
	return c <= '9' ? (uint8_t)(c - '0') : (uint8_t)(c - 'a' + 10);
}

static void literal(uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN])
{
	ck_assert_uint_eq(strlen(literal_hex), REFFS_V4_IOERR_RECEIPT_LEN * 2);
	for (size_t i = 0; i < REFFS_V4_IOERR_RECEIPT_LEN; i++)
		bytes[i] = (nibble(literal_hex[i * 2]) << 4) |
			   nibble(literal_hex[i * 2 + 1]);
}

static void reseal(uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN])
{
	static const char domain[] = "REFFS-V4-IOERR-RECEIPT";
	uint8_t input[sizeof(domain) + 128];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 128);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 128));
}

START_TEST(test_independent_literal_roundtrip)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN], encoded[sizeof(bytes)];
	struct reffs_v4_ioerr_receipt receipt = { 0 };

	literal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, sizeof(bytes),
						       &receipt),
			 0);
	ck_assert_uint_eq(receipt.inode_no, UINT64_C(0x0102030405060708));
	ck_assert_uint_eq(receipt.offset, UINT64_C(0x1122334455667788));
	ck_assert_uint_eq(receipt.length, 4096);
	ck_assert_uint_eq(receipt.status, 5);
	ck_assert_uint_eq(receipt.opnum, 38);
	ck_assert_uint_eq(receipt.store_id[0], 1);
	ck_assert_uint_eq(receipt.super_id[0], 0x21);
	ck_assert_uint_eq(receipt.file_id[0], 0x41);
	ck_assert_uint_eq(receipt.stateid[0], 0x61);
	ck_assert_uint_eq(receipt.deviceid[0], 0x81);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(&receipt, encoded,
						       sizeof(encoded)),
			 0);
	ck_assert_mem_eq(encoded, bytes, sizeof(bytes));
}
END_TEST

START_TEST(test_decode_refusal_leaves_result_unchanged)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN + 1];
	struct reffs_v4_ioerr_receipt receipt = { .inode_no = 99 };

	literal(bytes);
	ck_assert_int_ne(reffs_v4_ioerr_receipt_decode(bytes, 159, &receipt),
			 0);
	ck_assert_int_ne(reffs_v4_ioerr_receipt_decode(bytes, 161, &receipt),
			 0);
	bytes[104] ^= 1; /* payload modification without a matching seal */
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, 160, &receipt),
			 -EBADMSG);
	ck_assert_uint_eq(receipt.inode_no, 99);
	literal(bytes);
	bytes[48] = 0;
	memset(bytes + 49, 0, 15); /* zero file-birth ID, correctly sealed */
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, 160, &receipt),
			 -EBADMSG);
	ck_assert_uint_eq(receipt.inode_no, 99);
	literal(bytes);
	bytes[11] = 5; /* unknown version, even with a matching seal */
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, 160, &receipt),
			 -EBADMSG);
	ck_assert_uint_eq(receipt.inode_no, 99);
	literal(bytes);
	memset(bytes + 120, 0, 4); /* NFS4_OK is not an error receipt */
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, 160, &receipt),
			 -EBADMSG);
	ck_assert_uint_eq(receipt.inode_no, 99);
	literal(bytes);
	memset(bytes + 112, 0xff, 8); /* range wraps */
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, 160, &receipt),
			 -EBADMSG);
	ck_assert_uint_eq(receipt.inode_no, 99);
}
END_TEST

START_TEST(test_encode_refusal_leaves_bytes_unchanged)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN], out[sizeof(bytes)];
	struct reffs_v4_ioerr_receipt receipt = { 0 };

	literal(bytes);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(bytes, sizeof(bytes),
						       &receipt),
			 0);
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(&receipt, out, 159),
			 -ENOSPC);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	receipt.length = 0;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(&receipt, out,
						       sizeof(out)),
			 -EINVAL);
	ck_assert_uint_eq(out[0], 0xa5);
	receipt.length = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(&receipt, out,
						       sizeof(out)),
			 -EINVAL);
	ck_assert_uint_eq(out[0], 0xa5);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 ioerr receipt syntax");
	TCase *cases = tcase_create("offline codec");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_independent_literal_roundtrip);
	tcase_add_test(cases, test_decode_refusal_leaves_result_unchanged);
	tcase_add_test(cases, test_encode_refusal_leaves_bytes_unchanged);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
