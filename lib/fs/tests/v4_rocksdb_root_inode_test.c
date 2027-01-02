/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_root_inode.h"

static struct reffs_v4_rocksdb_root_inode fixture(void)
{
	struct reffs_v4_rocksdb_root_inode root = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		root.store_id[i] = i + 1;
		root.sb_uuid[i] = i + 0x21;
		root.birth_id[i] = i + 0x41;
	}
	root.inode_no = 7;
	root.revision = 2;
	root.mode = S_IFDIR | 0750;
	root.nlink = 2;
	root.phase = REFFS_V4_ROCKSDB_ROOT_ENABLED;
	return root;
}

static void reseal(uint8_t bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN])
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-ROOT-INODE";
	uint8_t input[sizeof(domain) + 112];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 112);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 112));
}

START_TEST(test_root_roundtrip_and_bytes)
{
	struct reffs_v4_rocksdb_root_inode root = fixture(), read = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN];
	static const uint8_t digest[32] = {
		0x1e, 0xb8, 0x32, 0xde, 0xb8, 0x72, 0x2d, 0x64,
		0x08, 0xf7, 0x46, 0xa5, 0x22, 0x2f, 0x55, 0xb5,
		0x58, 0xfe, 0x9c, 0x0f, 0xd9, 0xe7, 0x21, 0xb7,
		0xa7, 0x91, 0xeb, 0x02, 0xaf, 0xba, 0xb5, 0x0c,
	};

	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_encode(&root, bytes), 0);
	ck_assert_mem_eq(bytes, "R4ROOTI1", 8);
	ck_assert_uint_eq(bytes[9], 4);
	ck_assert_uint_eq(bytes[11], REFFS_V4_ROCKSDB_ROOT_ENABLED);
	ck_assert_uint_eq(bytes[15], sizeof(bytes));
	ck_assert_uint_eq(bytes[71], 7);
	ck_assert_uint_eq(bytes[79], 7);
	ck_assert_uint_eq(bytes[87], 2);
	ck_assert_mem_eq(bytes + 112, digest, sizeof(digest));
	ck_assert_int_eq(
		reffs_v4_rocksdb_root_inode_decode(bytes, sizeof(bytes), &read),
		0);
	ck_assert_mem_eq(&read, &root, sizeof(root));
}
END_TEST

START_TEST(test_root_refusals_preserve_output)
{
	struct reffs_v4_rocksdb_root_inode root = fixture();
	struct reffs_v4_rocksdb_root_inode read, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN];
	uint8_t old_bytes[sizeof(bytes)];

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(old_bytes, bytes, sizeof(bytes));
	root.nlink = 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_encode(&root, bytes),
			 -EINVAL);
	ck_assert_mem_eq(bytes, old_bytes, sizeof(bytes));
	root = fixture();
	root.mode = S_IFREG | 0600;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_encode(&root, bytes),
			 -EINVAL);
	root = fixture();
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_encode(&root, bytes), 0);
	memset(&read, 0xa5, sizeof(read));
	sentinel = read;
	bytes[143] ^= 1;
	ck_assert_int_eq(
		reffs_v4_rocksdb_root_inode_decode(bytes, sizeof(bytes), &read),
		-EBADMSG);
	ck_assert_mem_eq(&read, &sentinel, sizeof(read));
	bytes[143] ^= 1;
	bytes[79] = 8;
	reseal(bytes);
	ck_assert_int_eq(
		reffs_v4_rocksdb_root_inode_decode(bytes, sizeof(bytes), &read),
		-EBADMSG);
	ck_assert_mem_eq(&read, &sentinel, sizeof(read));
	bytes[79] = 7;
	bytes[96] = 1;
	reseal(bytes);
	ck_assert_int_eq(
		reffs_v4_rocksdb_root_inode_decode(bytes, sizeof(bytes), &read),
		-EBADMSG);
	ck_assert_mem_eq(&read, &sentinel, sizeof(read));
}
END_TEST

START_TEST(test_root_identity_join)
{
	struct reffs_v4_rocksdb_root_inode root = fixture();
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth_index parent = { 0 };

	memcpy(ns.store_id, root.store_id, 16);
	memcpy(ns.root_sb_id, root.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		ns.state_id[i] = i + 0x61;
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(sb.store_id, ns.store_id, 16);
	memcpy(sb.state_id, ns.state_id, 16);
	memcpy(sb.sb_uuid, root.sb_uuid, 16);
	memcpy(sb.selected_root_id, root.birth_id, 16);
	sb.sb_id = sb.revision = 1;
	memcpy(parent.store_id, root.store_id, 16);
	memcpy(parent.sb_uuid, root.sb_uuid, 16);
	memcpy(parent.birth_id, root.birth_id, 16);
	parent.sb_id = 1;
	parent.inode_no = root.inode_no;
	parent.allocation_serial = 1;
	parent.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(
		reffs_v4_rocksdb_root_inode_join(&ns, &sb, &parent, &root), 0);
	root.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_join(&ns, &sb, &parent,
							  &root),
			 -EBADMSG);
	root.birth_id[0] ^= 1;
	parent.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_join(&ns, &sb, &parent,
							  &root),
			 -EBADMSG);
	parent.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	parent.store_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_join(&ns, &sb, &parent,
							  &root),
			 -EBADMSG);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_rocksdb_root_inode");
	TCase *tc = tcase_create("root");
	SRunner *runner = srunner_create(suite);
	int failures;

	tcase_add_test(tc, test_root_roundtrip_and_bytes);
	tcase_add_test(tc, test_root_refusals_preserve_output);
	tcase_add_test(tc, test_root_identity_join);
	suite_add_tcase(suite, tc);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
