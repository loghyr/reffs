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
#include "reffs/v4_rocksdb_root_inode_v2.h"

static struct reffs_v4_rocksdb_root_inode_v2 fixture(void)
{
	struct reffs_v4_rocksdb_root_inode_v2 root = { 0 };
	struct reffs_v4_rocksdb_directory_inode *i = &root.inode;

	for (unsigned int n = 0; n < 16; n++) {
		i->store_id[n] = n + 1;
		i->sb_uuid[n] = n + 0x21;
		i->birth_id[n] = n + 0x41;
	}
	memcpy(i->parent_birth_id, i->birth_id, 16);
	i->inode_no = 7;
	i->revision = 2;
	i->phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	i->metadata.uid = 100;
	i->metadata.gid = 200;
	i->metadata.nlink = 3;
	i->metadata.mode = S_IFDIR | 0750;
	i->metadata.size = 4096;
	for (unsigned int n = 0; n < 4; n++)
		i->metadata.times[n].seconds = n + 1;
	i->metadata.changeid = 5;
	i->metadata.parent_ino = 7;
	return root;
}

static void reseal(uint8_t *bytes, size_t length)
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-ROOT-INODE-V2";
	uint8_t input[sizeof(domain) + REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN -
		      SHA256_DIGEST_LENGTH];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, length - SHA256_DIGEST_LENGTH);
	ck_assert_ptr_nonnull(
		SHA256(input, sizeof(domain) + length - SHA256_DIGEST_LENGTH,
		       bytes + length - SHA256_DIGEST_LENGTH));
}

START_TEST(test_root_v2_vector_and_roundtrip)
{
	/* Independently packed literal fields and Python hashlib domain+prefix. */
	static const uint8_t digest[32] = {
		0x71, 0xee, 0xcf, 0x08, 0x5c, 0xa7, 0x9d, 0x74,
		0x79, 0x67, 0x41, 0xe2, 0x92, 0xa8, 0x48, 0xe3,
		0x85, 0x81, 0xa5, 0x98, 0x24, 0xc8, 0x48, 0x48,
		0x05, 0xe5, 0x88, 0x5e, 0x0a, 0x54, 0x61, 0x38,
	};
	struct reffs_v4_rocksdb_root_inode_v2 root = fixture(), read = { 0 };
	struct reffs_v4_rocksdb_directory_inode directory = { 0 };
	struct reffs_v4_rocksdb_root_inode old = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t old_bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN];
	size_t written = 0;

	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN);
	ck_assert_mem_eq(bytes, "R4ROOTI2", 8);
	ck_assert_mem_eq(bytes + 48, bytes + 64, 16);
	ck_assert_mem_eq(bytes + 224, digest, sizeof(digest));
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(bytes, written,
							       &read),
			 0);
	ck_assert_mem_eq(&read, &root, sizeof(root));
	ck_assert_int_ne(reffs_v4_rocksdb_directory_inode_decode(bytes, written,
								 &directory),
			 0);
	ck_assert_int_ne(
		reffs_v4_rocksdb_root_inode_decode(bytes, written, &old), 0);
	memcpy(old.store_id, root.inode.store_id, 16);
	memcpy(old.sb_uuid, root.inode.sb_uuid, 16);
	memcpy(old.birth_id, root.inode.birth_id, 16);
	old.inode_no = root.inode.inode_no;
	old.revision = root.inode.revision;
	old.mode = root.inode.metadata.mode;
	old.nlink = root.inode.metadata.nlink;
	old.phase = REFFS_V4_ROCKSDB_ROOT_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_encode(&old, old_bytes),
			 0);
	ck_assert_int_ne(reffs_v4_rocksdb_root_inode_v2_decode(
				 old_bytes, sizeof(old_bytes), &read),
			 0);
	root.inode.metadata.sec_label_len = REFFS_V4_INODE_MAX_LABEL;
	memset(root.inode.metadata.sec_label, 'x', REFFS_V4_INODE_MAX_LABEL);
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN);
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(bytes, written,
							       &read),
			 0);
	ck_assert_mem_eq(&read, &root, sizeof(root));
}
END_TEST

START_TEST(test_root_v2_refusals_preserve_outputs)
{
	struct reffs_v4_rocksdb_root_inode_v2 root = fixture();
	struct reffs_v4_rocksdb_root_inode_v2 read, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t old_bytes[sizeof(bytes)];
	size_t written = 77, length;

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(old_bytes, bytes, sizeof(bytes));
	root.inode.metadata.parent_ino = 9;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes, sizeof(bytes), &written),
			 -EINVAL);
	ck_assert_mem_eq(bytes, old_bytes, sizeof(bytes));
	ck_assert_uint_eq(written, 77);
	root = fixture();
	root.inode.parent_birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes, sizeof(bytes), &written),
			 -EINVAL);
	root = fixture();
	root.inode.metadata.mode = S_IFREG | 0600;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes, sizeof(bytes), &written),
			 -EINVAL);
	root = fixture();
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes,
				 REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN - 1,
				 &written),
			 -ENOSPC);
	ck_assert_mem_eq(bytes, old_bytes, sizeof(bytes));
	ck_assert_uint_eq(written, 77);
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, bytes, sizeof(bytes), &written),
			 0);
	length = written;
	memset(&read, 0xa5, sizeof(read));
	sentinel = read;
	bytes[length - 1] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(bytes, length,
							       &read),
			 -EBADMSG);
	ck_assert_mem_eq(&read, &sentinel, sizeof(read));
	bytes[length - 1] ^= 1;
	bytes[218] = 1;
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(bytes, length,
							       &read),
			 -EBADMSG);
	ck_assert_mem_eq(&read, &sentinel, sizeof(read));
	bytes[218] = 0;
	bytes[199] = 9; /* Parent inode differs from root. */
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(bytes, length,
							       &read),
			 -EBADMSG);
	ck_assert_mem_eq(&read, &sentinel, sizeof(read));
}
END_TEST

START_TEST(test_root_v2_selected_identity_join)
{
	struct reffs_v4_rocksdb_root_inode_v2 root = fixture();
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth_index index = { 0 };

	memcpy(ns.store_id, root.inode.store_id, 16);
	memcpy(ns.root_sb_id, root.inode.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		ns.state_id[i] = i + 0x81;
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(sb.store_id, ns.store_id, 16);
	memcpy(sb.state_id, ns.state_id, 16);
	memcpy(sb.sb_uuid, root.inode.sb_uuid, 16);
	memcpy(sb.selected_root_id, root.inode.birth_id, 16);
	sb.sb_id = sb.revision = 1;
	memcpy(index.store_id, ns.store_id, 16);
	memcpy(index.sb_uuid, sb.sb_uuid, 16);
	memcpy(index.birth_id, root.inode.birth_id, 16);
	index.sb_id = 1;
	index.inode_no = 7;
	index.allocation_serial = 1;
	index.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_join(&ns, &sb, &index,
							     &root),
			 0);
	root.inode.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_join(&ns, &sb, &index,
							     &root),
			 -EBADMSG);
	root.inode.birth_id[0] ^= 1;
	index.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_join(&ns, &sb, &index,
							     &root),
			 -EBADMSG);
	index.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	sb.selected_root_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_join(&ns, &sb, &index,
							     &root),
			 -EBADMSG);
}
END_TEST

START_TEST(test_root_v2_directory_parent_transition)
{
	struct reffs_v4_rocksdb_root_inode_v2 before = fixture();
	struct reffs_v4_rocksdb_root_inode_v2 after = before;

	after.inode.revision++;
	after.inode.metadata.nlink++;
	after.inode.metadata.changeid++;
	after.inode.metadata.times[2].seconds++;
	after.inode.metadata.times[3].nanoseconds++;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_directory_transition(
				 &before, &after),
			 0);
	/* Equal wall times are legitimate when the clock has not ticked. */
	after.inode.metadata.times[2] = before.inode.metadata.times[2];
	after.inode.metadata.times[3] = before.inode.metadata.times[3];
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_directory_transition(
				 &before, &after),
			 0);
}
END_TEST

START_TEST(test_root_v2_directory_parent_transition_refusals)
{
	for (unsigned int mode = 0; mode < 13; mode++) {
		struct reffs_v4_rocksdb_root_inode_v2 before = fixture();
		struct reffs_v4_rocksdb_root_inode_v2 after = before;

		after.inode.revision++;
		after.inode.metadata.nlink++;
		after.inode.metadata.changeid++;
		switch (mode) {
		case 0:
			after.inode.store_id[0] ^= 1;
			break;
		case 1:
			after.inode.revision++;
			break;
		case 2:
			after.inode.metadata.nlink--;
			break;
		case 3:
			after.inode.metadata.changeid++;
			break;
		case 4:
			after.inode.metadata.uid++;
			break;
		case 5:
			after.inode.metadata.times[0].seconds++;
			break;
		case 6:
			after.inode.metadata.times[2].seconds--;
			break;
		case 7:
			after.inode.metadata.times[3].seconds--;
			break;
		case 8:
			before.inode.metadata.times[2].nanoseconds = 1;
			break;
		case 9:
			after.inode.phase = REFFS_V4_ROCKSDB_DIR_PREPARING;
			break;
		case 10:
			before.inode.revision = UINT64_MAX;
			break;
		case 11:
			before.inode.metadata.nlink = UINT32_MAX;
			break;
		default:
			before.inode.metadata.changeid = UINT64_MAX;
		}
		ck_assert_int_ne(
			reffs_v4_rocksdb_root_inode_v2_directory_transition(
				&before, &after),
			0);
	}
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_rocksdb_root_inode_v2");
	TCase *tc = tcase_create("root_v2");
	SRunner *runner = srunner_create(suite);
	int failures;

	tcase_add_test(tc, test_root_v2_vector_and_roundtrip);
	tcase_add_test(tc, test_root_v2_refusals_preserve_outputs);
	tcase_add_test(tc, test_root_v2_selected_identity_join);
	tcase_add_test(tc, test_root_v2_directory_parent_transition);
	tcase_add_test(tc, test_root_v2_directory_parent_transition_refusals);
	suite_add_tcase(suite, tc);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
