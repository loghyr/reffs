/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <stdint.h>
#include <string.h>

#include <check.h>
#include <openssl/sha.h>

#include "nfs4/v4_generation_codec.h"

/* Independently encoded by the Python V4 model: CRC32C, payload aabbcc. */
static const char literal_hex[] =
	"4646563247454e340000000400000001000000840102030405060708090a0b0c"
	"0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c"
	"2d2e2f3000000000000000110000000000000000000000000000000799aabbcd"
	"ddeeff000102030405060708000000090000000a0000000b0000000300000002"
	"00000004fe1be980aabbcca49620171f7faacf277aa8a8ada8a63497551af63b"
	"de39cbfa22e7d367a8f164";

static uint8_t hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return (uint8_t)(c - '0');
	return (uint8_t)(c - 'a' + 10);
}

static void literal(uint8_t out[171])
{
	ck_assert_uint_eq(strlen(literal_hex), 342);
	for (size_t i = 0; i < 171; i++)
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
	struct reffs_v4_generation out = { .inode_no = 99,
					   .payload = (const uint8_t *)0x1 };

	ck_assert_int_ne(reffs_v4_generation_decode(bytes, length, &out), 0);
	ck_assert_uint_eq(out.inode_no, 99);
	ck_assert_ptr_eq(out.payload, (const uint8_t *)0x1);
}

START_TEST(test_independent_crc32c_object)
{
	uint8_t bytes[171];
	struct reffs_v4_generation out = { 0 };

	literal(bytes);
	ck_assert_int_eq(reffs_v4_generation_decode(bytes, sizeof(bytes),
						      &out), 0);
	ck_assert_uint_eq(out.store_id[0], 1);
	ck_assert_uint_eq(out.super_id[15], 32);
	ck_assert_uint_eq(out.file_id[15], 48);
	ck_assert_uint_eq(out.inode_no, 17);
	ck_assert_uint_eq(out.index, 0);
	ck_assert_uint_eq(out.generation_id, 7);
	ck_assert_uint_eq(out.guard_gen, 0x99aabbcd);
	ck_assert_uint_eq(out.guard_client, 0xddeeff00);
	ck_assert_uint_eq(out.owner_cohort, UINT64_C(0x0102030405060708));
	ck_assert_uint_eq(out.owner_id, 10);
	ck_assert_uint_eq(out.algorithm, 2);
	ck_assert_uint_eq(out.checksum_len, 4);
	ck_assert_uint_eq(out.payload_len, 3);
	ck_assert_int_eq(memcmp(out.checksum, "\xfe\x1b\xe9\x80", 4), 0);
	ck_assert_ptr_eq(out.payload, bytes + 136);
	ck_assert_int_eq(memcmp(out.payload, "\xaa\xbb\xcc", 3), 0);
}
END_TEST

START_TEST(test_length_identity_and_seal_refusals)
{
	uint8_t bytes[172];

	literal(bytes);
	refuse_unchanged(bytes, 170);
	refuse_unchanged(bytes, 172);
	bytes[8] = 1; /* unsupported version, even after resealing */
	reseal(bytes, 171);
	refuse_unchanged(bytes, 171);
	literal(bytes);
	memset(bytes + 52, 0, 16);
	reseal(bytes, 171);
	refuse_unchanged(bytes, 171);
	literal(bytes);
	bytes[136] ^= 1;
	refuse_unchanged(bytes, 171);
}
END_TEST

START_TEST(test_canonical_checksum_and_algorithm_refusals)
{
	uint8_t bytes[171];

	literal(bytes);
	bytes[132] ^= 1; /* valid object seal does not rescue wrong checksum */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
	literal(bytes);
	bytes[127] = 6; /* not implemented by this experimental model */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
	literal(bytes);
	bytes[131] = 5; /* inconsistent registered value length */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
}
END_TEST

START_TEST(test_none_retains_sealed_payload)
{
	uint8_t bytes[171];
	struct reffs_v4_generation out = { 0 };

	literal(bytes);
	/* NONE has no protocol digest; the object seal still covers payload. */
	bytes[127] = 0;
	bytes[131] = 0;
	memmove(bytes + 132, bytes + 136, 3);
	reseal(bytes, 167);
	ck_assert_int_eq(reffs_v4_generation_decode(bytes, 167, &out), 0);
	ck_assert_uint_eq(out.checksum_len, 0);
	ck_assert_uint_eq(out.payload_len, 3);
	ck_assert_ptr_eq(out.payload, bytes + 132);
	ck_assert_int_eq(memcmp(out.payload, "\xaa\xbb\xcc", 3), 0);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_generation_codec");
	TCase *tc = tcase_create("read_only");
	SRunner *runner;
	int failed;

	tcase_add_test(tc, test_independent_crc32c_object);
	tcase_add_test(tc, test_length_identity_and_seal_refusals);
	tcase_add_test(tc, test_canonical_checksum_and_algorithm_refusals);
	tcase_add_test(tc, test_none_retains_sealed_payload);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
