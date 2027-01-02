/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_birth.h"

static struct reffs_v4_rocksdb_birth birth_fixture(void)
{
	struct reffs_v4_rocksdb_birth b = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		b.store_id[i] = i + 1;
		b.sb_uuid[i] = i + 0x41;
		b.birth_id[i] = i + 0x81;
	}
	b.sb_id = 1;
	b.inode_no = 0x0102030405060708ULL;
	b.revision = 0x1112131415161718ULL;
	b.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	return b;
}

static void reseal(uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN])
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-BIRTH";
	uint8_t input[sizeof(domain) + 96];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 96);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 96));
}

static void expect_bad(const uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN])
{
	struct reffs_v4_rocksdb_birth out, sentinel;

	memset(&out, 0xa5, sizeof(out));
	sentinel = out;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_decode(
				 bytes, REFFS_V4_ROCKSDB_BIRTH_LEN, &out),
			 -EBADMSG);
	ck_assert_mem_eq(&out, &sentinel, sizeof(out));
}

START_TEST(test_birth_vector_and_phases)
{
	struct reffs_v4_rocksdb_birth b = birth_fixture(), out = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	static const uint8_t header[16] = {
		'R', '4', 'B', 'I', 'R', 'T', 'H', '1',
		0,   4,	  0,   1,   0,	 0,   0,   128,
	};
	static const uint8_t inode[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	static const uint8_t revision[8] = {
		0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
	};
	static const uint8_t digest[32] = {
		0xfb, 0x50, 0x80, 0x0b, 0x45, 0x29, 0xb2, 0x37,
		0x9f, 0xd9, 0x94, 0xe4, 0x3b, 0xb2, 0xa2, 0xf9,
		0x67, 0x1b, 0x3b, 0x51, 0x8f, 0xe4, 0x54, 0xd8,
		0xa9, 0x63, 0xff, 0xdb, 0x3b, 0xd2, 0x97, 0xe2,
	};

	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, bytes), 0);
	ck_assert_mem_eq(bytes, header, sizeof(header));
	ck_assert_mem_eq(bytes + 16, b.store_id, 16);
	ck_assert_mem_eq(bytes + 32, b.sb_uuid, 16);
	ck_assert_mem_eq(bytes + 48, b.birth_id, 16);
	ck_assert_uint_eq(bytes[71], 1);
	ck_assert_mem_eq(bytes + 72, inode, 8);
	ck_assert_mem_eq(bytes + 80, revision, 8);
	for (unsigned int i = 88; i < 96; i++)
		ck_assert_uint_eq(bytes[i], 0);
	ck_assert_mem_eq(bytes + 96, digest, sizeof(digest));
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_decode(bytes, sizeof(bytes), &out), 0);
	ck_assert_mem_eq(&out, &b, sizeof(b));
	b.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, bytes), 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_decode(bytes, sizeof(bytes), &out), 0);
	ck_assert_mem_eq(&out, &b, sizeof(b));
}
END_TEST

START_TEST(test_birth_snapshot_exact_set_and_refusals)
{
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth birth[2] = {
		birth_fixture(),
		birth_fixture(),
	};
	struct reffs_v4_rocksdb_expected_birth expected[2] = { 0 };
	struct reffs_v4_rocksdb_birth_slice slices[2] = { 0 };
	uint8_t keys[2][REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t values[2][REFFS_V4_ROCKSDB_BIRTH_LEN];
	size_t checked = 99;

	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = sb.store_id[i] = i + 1;
		ns.state_id[i] = sb.state_id[i] = i + 0x21;
		ns.root_sb_id[i] = sb.sb_uuid[i] = i + 0x41;
		sb.selected_root_id[i] = i + 0x61;
	}
	ns.revision = ns.boot_incarnation = sb.revision = sb.sb_id = 1;
	ns.phase = REFFS_V4_ROCKSDB_ENABLED;
	expected[0].inode_no = 7;
	expected[1].inode_no = 9;
	for (unsigned int i = 0; i < 16; i++) {
		expected[0].birth_id[i] = i + 0x81;
		expected[1].birth_id[i] = i + 0xa1;
	}
	for (unsigned int i = 0; i < 2; i++) {
		birth[i].inode_no = expected[i].inode_no;
		memcpy(birth[i].birth_id, expected[i].birth_id, 16);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(
					 birth[i].inode_no, keys[i]),
				 0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_birth_encode(&birth[i], values[i]), 0);
		slices[i].key = keys[i];
		slices[i].key_length = sizeof(keys[i]);
		slices[i].value = values[i];
		slices[i].value_length = sizeof(values[i]);
	}
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 2, 2, &checked),
			 0);
	ck_assert_uint_eq(checked, 2);
	checked = 99;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 1, 2, &checked),
			 -EBADMSG);
	ck_assert_uint_eq(checked, 99);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 2, 1, &checked),
			 -E2BIG);
	ck_assert_uint_eq(checked, 99);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 8, expected, 2,
				 slices, 2, 2, &checked),
			 -EINVAL);
	ck_assert_uint_eq(checked, 99);
	memcpy(expected[1].birth_id, expected[0].birth_id, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 2, 2, &checked),
			 -EINVAL);
	for (unsigned int i = 0; i < 16; i++)
		expected[1].birth_id[i] = i + 0xa1;
	expected[1].inode_no = 6;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 2, 2, &checked),
			 -EINVAL);
	expected[1].inode_no = 9;
	slices[0].key = keys[1];
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 2, 2, &checked),
			 -EBADMSG);
	slices[0].key = keys[0];
	birth[1].inode_no = 10;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth[1], values[1]),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_snapshot_check(
				 &ns, &sb, 1, ns.root_sb_id, 7, expected, 2,
				 slices, 2, 2, &checked),
			 -EBADMSG);
	ck_assert_uint_eq(checked, 99);
}
END_TEST

START_TEST(test_birth_regular_file_join)
{
	struct reffs_v4_rocksdb_birth birth = birth_fixture();
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_inode_record inode = { 0 }, decoded = { 0 };
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t written = 0;

	memcpy(ns.store_id, birth.store_id, 16);
	for (unsigned int i = 0; i < 16; i++) {
		ns.state_id[i] = i + 0x21;
		sb.selected_root_id[i] = i + 0x61;
	}
	memcpy(ns.root_sb_id, birth.sb_uuid, 16);
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(sb.store_id, ns.store_id, 16);
	memcpy(sb.state_id, ns.state_id, 16);
	memcpy(sb.sb_uuid, birth.sb_uuid, 16);
	sb.sb_id = sb.revision = 1;
	memcpy(inode.store_id, birth.store_id, 16);
	memcpy(inode.super_id, birth.sb_uuid, 16);
	memcpy(inode.file_id, birth.birth_id, 16);
	inode.inode_no = birth.inode_no;
	inode.revision = 2;
	inode.phase = REFFS_V4_INODE_PREPARING;
	inode.metadata.nlink = 1;
	inode.metadata.mode = S_IFREG | 0640;
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, bytes, sizeof(bytes),
					       &written),
			 0);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &decoded), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, 1, birth.sb_uuid, birth.inode_no,
				 birth.birth_id, &birth, &decoded),
			 0);
	decoded.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, 1, birth.sb_uuid, birth.inode_no,
				 birth.birth_id, &birth, &decoded),
			 -EBADMSG);
	decoded.file_id[0] ^= 1;
	birth.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, 1, birth.sb_uuid, birth.inode_no,
				 decoded.file_id, &birth, &decoded),
			 -EBADMSG);
	birth.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, 1, birth.sb_uuid, birth.inode_no,
				 birth.birth_id, &birth, NULL),
			 -EINVAL);
}
END_TEST

START_TEST(test_birth_key_exact_bytes_and_refusals)
{
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN], bad[sizeof(key)];
	uint64_t inode_no = 0xa5a5a5a5a5a5a5a5ULL;
	static const uint8_t expected[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN] = {
		'v', '4', 'b', 'i', 'r', 't', 'h', ':', 1, 2, 3, 4, 5, 6, 7, 8,
	};

	memset(key, 0xa5, sizeof(key));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(0, key), -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(1, NULL), -EINVAL);
	for (unsigned int i = 0; i < sizeof(key); i++)
		ck_assert_uint_eq(key[i], 0xa5);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_key_encode(0x0102030405060708ULL, key),
		0);
	ck_assert_mem_eq(key, expected, sizeof(key));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(key, sizeof(key),
							   &inode_no),
			 0);
	ck_assert(inode_no == 0x0102030405060708ULL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(key, sizeof(key) - 1,
							   &inode_no),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(key, sizeof(key) + 1,
							   &inode_no),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(NULL, sizeof(key),
							   &inode_no),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(key, sizeof(key),
							   NULL),
			 -EINVAL);
	ck_assert(inode_no == 0x0102030405060708ULL);
	memcpy(bad, key, sizeof(bad));
	bad[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(bad, sizeof(bad),
							   &inode_no),
			 -EBADMSG);
	ck_assert(inode_no == 0x0102030405060708ULL);
	memcpy(bad, key, sizeof(bad));
	memset(bad + 8, 0, 8);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_decode(bad, sizeof(bad),
							   &inode_no),
			 -EBADMSG);
	ck_assert(inode_no == 0x0102030405060708ULL);
}
END_TEST

START_TEST(test_birth_refusals)
{
	struct reffs_v4_rocksdb_birth b = birth_fixture(), out, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN], damaged[sizeof(bytes)];

	memset(bytes, 0xa5, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(NULL, bytes), -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, NULL), -EINVAL);
	b.inode_no = 0;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, bytes), -EINVAL);
	b = birth_fixture();
	memset(b.birth_id, 0, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, bytes), -EINVAL);
	b = birth_fixture();
	b.phase = 3;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, bytes), -EINVAL);
	for (unsigned int i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
	b = birth_fixture();
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&b, bytes), 0);
	memset(&out, 0xa5, sizeof(out));
	sentinel = out;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_decode(bytes, sizeof(bytes) - 1,
						       &out),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_decode(NULL, sizeof(bytes),
						       &out),
			 -EINVAL);
	ck_assert_mem_eq(&out, &sentinel, sizeof(out));
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[48] ^= 1;
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[0] ^= 1;
	reseal(damaged);
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[9] = 5;
	reseal(damaged);
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[15] = 127;
	reseal(damaged);
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[88] = 1;
	reseal(damaged);
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[11] = 3;
	reseal(damaged);
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	memset(damaged + 48, 0, 16);
	reseal(damaged);
	expect_bad(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	memset(damaged + 80, 0, 8);
	reseal(damaged);
	expect_bad(damaged);
}
END_TEST

START_TEST(test_birth_identity_join)
{
	struct reffs_v4_rocksdb_birth b = birth_fixture();
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	uint8_t expected_birth[16];

	memcpy(ns.store_id, b.store_id, 16);
	for (unsigned int i = 0; i < 16; i++)
		ns.state_id[i] = i + 0x21;
	memcpy(ns.root_sb_id, b.sb_uuid, 16);
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_ENABLED;
	memcpy(sb.store_id, b.store_id, 16);
	memcpy(sb.state_id, ns.state_id, 16);
	memcpy(sb.sb_uuid, b.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		sb.selected_root_id[i] = i + 0x61;
	sb.sb_id = sb.revision = 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(&ns, &sb, 1, b.sb_uuid,
						     b.inode_no, b.birth_id,
						     &b),
			 0);
	b.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(&ns, &sb, 1, b.sb_uuid,
						     b.inode_no, b.birth_id,
						     &b),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(&ns, &sb, 1, b.sb_uuid,
						     b.inode_no + 1, b.birth_id,
						     &b),
			 -EBADMSG);
	memcpy(expected_birth, b.birth_id, sizeof(expected_birth));
	b.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(&ns, &sb, 1, b.sb_uuid,
						     b.inode_no, expected_birth,
						     &b),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(&ns, &sb, 1, b.sb_uuid,
						     b.inode_no, NULL, &b),
			 -EINVAL);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_rocksdb_birth");
	TCase *tc = tcase_create("codec_and_identity");
	SRunner *runner;
	int failed;

	tcase_add_test(tc, test_birth_vector_and_phases);
	tcase_add_test(tc, test_birth_refusals);
	tcase_add_test(tc, test_birth_identity_join);
	tcase_add_test(tc, test_birth_key_exact_bytes_and_refusals);
	tcase_add_test(tc, test_birth_regular_file_join);
	tcase_add_test(tc, test_birth_snapshot_exact_set_and_refusals);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
