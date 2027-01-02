/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_inode_codec.h"

static const char literal_hex[] =
	"5246494e4f44453400040001000000f000112233445566778899aabbccddeeff"
	"102132435465768798a9babbdcddedefffeeddccbbaa99887766554433221100"
	"0000000000000011000000000000000100000000000000010000000000000002"
	"00000001000081a0000000000000000300000000000000010000000200000000"
	"0000000300000004000000000000000500000006000000000000000700000008"
	"0000000000000009000000000000000a000000000000000b0000000000000000"
	"0000000c0000000d00000000000000009fb74480f05b874f68e44b506d990d5c"
	"dd7442b0715da94d71e1e5fc77118769";

static void hex_decode(const char *hex, uint8_t *out, size_t count)
{
	ck_assert_uint_eq(strlen(hex), count * 2);
	for (size_t i = 0; i < count; i++) {
		unsigned hi = hex[i * 2] <= '9' ? hex[i * 2] - '0' :
						  hex[i * 2] - 'a' + 10;
		unsigned lo = hex[i * 2 + 1] <= '9' ? hex[i * 2 + 1] - '0' :
						      hex[i * 2 + 1] - 'a' + 10;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
}

static struct reffs_v4_inode_record fixture(void)
{
	struct reffs_v4_inode_record r = { 0 };
	const uint8_t store[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55,
				    0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb,
				    0xcc, 0xdd, 0xee, 0xff };
	const uint8_t super[16] = { 0x10, 0x21, 0x32, 0x43, 0x54, 0x65,
				    0x76, 0x87, 0x98, 0xa9, 0xba, 0xbb,
				    0xdc, 0xdd, 0xed, 0xef };
	const uint8_t file[16] = { 0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa,
				   0x99, 0x88, 0x77, 0x66, 0x55, 0x44,
				   0x33, 0x22, 0x11, 0x00 };
	memcpy(r.store_id, store, 16);
	memcpy(r.super_id, super, 16);
	memcpy(r.file_id, file, 16);
	r.inode_no = 17;
	r.revision = 1;
	r.phase = REFFS_V4_INODE_PREPARING;
	r.metadata.uid = 1;
	r.metadata.gid = 2;
	r.metadata.nlink = 1;
	r.metadata.mode = S_IFREG | 0640;
	r.metadata.size = 3;
	for (unsigned i = 0; i < 4; i++) {
		r.metadata.times[i].seconds = i * 2 + 1;
		r.metadata.times[i].nanoseconds = i * 2 + 2;
	}
	r.metadata.changeid = 9;
	r.metadata.attr_flags = 10;
	r.metadata.parent_ino = 11;
	r.metadata.sec_label_lfs = 12;
	r.metadata.sec_label_pi = 13;
	return r;
}

static void reseal(uint8_t *bytes, size_t length)
{
	static const uint8_t domain[] = "REFFS-V4-INODE";
	uint8_t input[sizeof(domain) + REFFS_V4_INODE_MAX_LEN -
		      SHA256_DIGEST_LENGTH];
	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, length - SHA256_DIGEST_LENGTH);
	ck_assert_ptr_nonnull(
		SHA256(input, sizeof(domain) + length - SHA256_DIGEST_LENGTH,
		       bytes + length - SHA256_DIGEST_LENGTH));
}

START_TEST(test_literal_vector_and_roundtrip)
{
	struct reffs_v4_inode_record original = fixture();
	struct reffs_v4_inode_record decoded = { 0 };
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t literal[REFFS_V4_INODE_MIN_LEN];
	size_t written = 0;
	hex_decode(literal_hex, literal, sizeof(literal));
	ck_assert_int_eq(reffs_v4_inode_encode(&original, bytes, sizeof(bytes),
					       &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_INODE_MIN_LEN);
	ck_assert_int_eq(memcmp(bytes, literal, written), 0);
	ck_assert_int_eq(
		reffs_v4_inode_decode(literal, sizeof(literal), &decoded), 0);
	ck_assert_int_eq(reffs_v4_inode_encode(&decoded, bytes, sizeof(bytes),
					       &written),
			 0);
	ck_assert_int_eq(memcmp(bytes, literal, written), 0);
}
END_TEST

START_TEST(test_label_phase_and_bounds)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record decoded = { 0 };
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN + 1];
	size_t written = 0;
	r.phase = REFFS_V4_INODE_ENABLED;
	r.revision = 2;
	r.metadata.sec_label_len = REFFS_V4_INODE_MAX_LABEL;
	memset(r.metadata.sec_label, 'x', r.metadata.sec_label_len);
	ck_assert_int_eq(reffs_v4_inode_encode(&r, bytes,
					       REFFS_V4_INODE_MAX_LEN - 1,
					       &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 0);
	ck_assert_int_eq(
		reffs_v4_inode_encode(&r, bytes, sizeof(bytes), &written), 0);
	ck_assert_uint_eq(written, REFFS_V4_INODE_MAX_LEN);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &decoded), 0);
	ck_assert_uint_eq(decoded.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(decoded.revision, 2);
	ck_assert_uint_eq(decoded.metadata.sec_label_len,
			  REFFS_V4_INODE_MAX_LABEL);
	ck_assert_int_eq(memcmp(decoded.metadata.sec_label,
				r.metadata.sec_label, REFFS_V4_INODE_MAX_LABEL),
			 0);
	ck_assert_int_ne(reffs_v4_inode_decode(bytes, written - 1, &decoded),
			 0);
	ck_assert_int_ne(reffs_v4_inode_decode(bytes, written + 1, &decoded),
			 0);
}
END_TEST

START_TEST(test_refusal_does_not_publish)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record unchanged = { .inode_no = 99 };
	struct reffs_v4_inode_record decoded = unchanged;
	uint8_t bytes[REFFS_V4_INODE_MIN_LEN];
	size_t written = 0;
	ck_assert_int_eq(
		reffs_v4_inode_encode(&r, bytes, sizeof(bytes), &written), 0);
	bytes[8] = 0;
	bytes[9] = 1; /* old format */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &decoded),
			 -EBADMSG);
	ck_assert_int_eq(memcmp(&decoded, &unchanged, sizeof(decoded)), 0);
	bytes[8] = 0;
	bytes[9] = 4;
	memset(bytes + 48, 0, 16); /* zero birth identity */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &decoded),
			 -EBADMSG);
	ck_assert_int_eq(memcmp(&decoded, &unchanged, sizeof(decoded)), 0);
	memcpy(bytes + 48, r.file_id, 16);
	bytes[10] = 0;
	bytes[11] = 3; /* unknown phase */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &decoded),
			 -EBADMSG);
	ck_assert_int_eq(memcmp(&decoded, &unchanged, sizeof(decoded)), 0);
	r = fixture();
	r.metadata.mode |= 1U << 16;
	ck_assert_int_eq(reffs_v4_inode_encode(&r, bytes, sizeof(bytes),
					       &written),
			 -EINVAL);
	r = fixture();
	r.metadata.times[0].nanoseconds = 1000000000U;
	uint8_t untouched[REFFS_V4_INODE_MIN_LEN];
	memset(untouched, 0xa5, sizeof(untouched));
	written = 99;
	ck_assert_int_eq(reffs_v4_inode_encode(&r, untouched, sizeof(untouched),
					       &written),
			 -EINVAL);
	ck_assert_uint_eq(written, 99);
	for (size_t i = 0; i < sizeof(untouched); i++)
		ck_assert_uint_eq(untouched[i], 0xa5);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_inode_codec");
	TCase *tc = tcase_create("pure bytes");
	tcase_add_test(tc, test_literal_vector_and_roundtrip);
	tcase_add_test(tc, test_label_phase_and_bounds);
	tcase_add_test(tc, test_refusal_does_not_publish);
	suite_add_tcase(suite, tc);
	SRunner *runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	int failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
