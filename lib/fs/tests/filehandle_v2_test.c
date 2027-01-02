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

#include "reffs/filehandle_v2.h"

static const char literal_hex[] =
	"524646484e444c3200020070000000000102030405060708090a0b0c0d0e0f10"
	"1112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f30"
	"00000000000000070000000000000029"
	"fede2fbba2955889b1fe24d9b0b4ffbe6fa7cc0251ebaf3f4fddf2d27c17d29e";

static uint8_t hex_nibble(char c)
{
	return (uint8_t)(c <= '9' ? c - '0' : c - 'a' + 10);
}

static void literal(uint8_t out[REFFS_FILEHANDLE_V2_LEN])
{
	ck_assert_uint_eq(strlen(literal_hex), REFFS_FILEHANDLE_V2_LEN * 2);
	for (size_t i = 0; i < REFFS_FILEHANDLE_V2_LEN; i++)
		out[i] = (hex_nibble(literal_hex[2 * i]) << 4) |
			 hex_nibble(literal_hex[2 * i + 1]);
}

static struct reffs_filehandle_v2 fixture(void)
{
	struct reffs_filehandle_v2 h = { .superblock_no = 7, .inode_no = 41 };
	for (unsigned i = 0; i < 16; i++) {
		h.store_id[i] = i + 1;
		h.filesystem_id[i] = i + 17;
		h.birth_id[i] = i + 33;
	}
	return h;
}

static void reseal(uint8_t bytes[REFFS_FILEHANDLE_V2_LEN])
{
	static const uint8_t domain[] = "REFFS-FH-V2";
	uint8_t input[sizeof(domain) - 1 + 80];
	memcpy(input, domain, sizeof(domain) - 1);
	memcpy(input + sizeof(domain) - 1, bytes, 80);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 80));
}

static void refused(const uint8_t *bytes, size_t len)
{
	struct reffs_filehandle_v2 before = fixture(), out = before;
	ck_assert_int_ne(reffs_filehandle_v2_decode(bytes, len, &out), 0);
	ck_assert_int_eq(memcmp(&out, &before, sizeof(out)), 0);
}

START_TEST(test_independent_literal)
{
	uint8_t bytes[REFFS_FILEHANDLE_V2_LEN], expected[sizeof(bytes)];
	struct reffs_filehandle_v2 decoded = { 0 }, original = fixture();
	size_t written = 0;
	literal(expected);
	ck_assert_int_eq(reffs_filehandle_v2_encode(&original, bytes,
						    sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_int_eq(memcmp(bytes, expected, sizeof(bytes)), 0);
	ck_assert_int_eq(reffs_filehandle_v2_decode(expected, sizeof(expected),
						    &decoded),
			 0);
	ck_assert_int_eq(memcmp(&original, &decoded, sizeof(original)), 0);
}
END_TEST

START_TEST(test_length_version_flags_and_identity_refusal)
{
	uint8_t bytes[REFFS_FILEHANDLE_V2_LEN + 1];
	literal(bytes);
	refused(bytes, REFFS_FILEHANDLE_V2_LEN - 1);
	refused(bytes, REFFS_FILEHANDLE_V2_LEN + 1);
	bytes[9] = 3;
	reseal(bytes);
	refused(bytes, REFFS_FILEHANDLE_V2_LEN);
	literal(bytes);
	bytes[15] = 1;
	reseal(bytes);
	refused(bytes, REFFS_FILEHANDLE_V2_LEN);
	literal(bytes);
	memset(bytes + 48, 0, 16);
	reseal(bytes);
	refused(bytes, REFFS_FILEHANDLE_V2_LEN);
	literal(bytes);
	bytes[72] = 1; /* changed inode without a matching seal */
	refused(bytes, REFFS_FILEHANDLE_V2_LEN);
}
END_TEST

START_TEST(test_encode_refusal_does_not_publish)
{
	struct reffs_filehandle_v2 h = fixture();
	uint8_t bytes[REFFS_FILEHANDLE_V2_LEN];
	memset(bytes, 0xa5, sizeof(bytes));
	size_t written = 99;
	ck_assert_int_eq(reffs_filehandle_v2_encode(&h, bytes,
						    REFFS_FILEHANDLE_V2_LEN - 1,
						    &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 99);
	memset(h.filesystem_id, 0, sizeof(h.filesystem_id));
	ck_assert_int_eq(reffs_filehandle_v2_encode(&h, bytes, sizeof(bytes),
						    &written),
			 -EINVAL);
	ck_assert_uint_eq(written, 99);
	for (unsigned i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("filehandle_v2");
	TCase *tc = tcase_create("pure bytes");
	tcase_add_test(tc, test_independent_literal);
	tcase_add_test(tc, test_length_version_flags_and_identity_refusal);
	tcase_add_test(tc, test_encode_refusal_does_not_publish);
	suite_add_tcase(suite, tc);
	SRunner *runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	int failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
