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

#include "reffs/v4_rocksdb_directory_inode.h"

static struct reffs_v4_rocksdb_directory_inode fixture(void)
{
	struct reffs_v4_rocksdb_directory_inode directory = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		directory.store_id[i] = i + 1;
		directory.sb_uuid[i] = i + 0x21;
		directory.parent_birth_id[i] = i + 0x41;
		directory.birth_id[i] = i + 0x61;
	}
	directory.inode_no = 9;
	directory.revision = 2;
	directory.phase = REFFS_V4_ROCKSDB_DIR_PREPARING;
	directory.metadata.uid = 100;
	directory.metadata.gid = 200;
	directory.metadata.nlink = 2;
	directory.metadata.mode = S_IFDIR | 0750;
	directory.metadata.size = 4096;
	for (unsigned int i = 0; i < 4; i++)
		directory.metadata.times[i].seconds = i + 1;
	directory.metadata.changeid = 3;
	directory.metadata.parent_ino = 7;
	return directory;
}

static void reseal(uint8_t *bytes, size_t length)
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-DIRECTORY-INODE";
	uint8_t input[sizeof(domain) + REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN -
		      SHA256_DIGEST_LENGTH];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, length - SHA256_DIGEST_LENGTH);
	ck_assert_ptr_nonnull(
		SHA256(input, sizeof(domain) + length - SHA256_DIGEST_LENGTH,
		       bytes + length - SHA256_DIGEST_LENGTH));
}

START_TEST(test_directory_inode_vector_and_roundtrip)
{
	/* Independently assembled big-endian fields, then Python hashlib SHA256
	 * over the literal 224-byte prefix and domain (including its NUL). */
	static const uint8_t digest[32] = {
		0x65, 0x7a, 0x11, 0x7e, 0x20, 0x3b, 0x36, 0x32,
		0xf0, 0x25, 0xed, 0xa9, 0x93, 0x8e, 0x9f, 0x12,
		0xfb, 0x80, 0x43, 0x1b, 0xa6, 0xff, 0xd6, 0xdd,
		0xe6, 0xef, 0x99, 0x1a, 0x02, 0xf9, 0x23, 0x8c,
	};
	struct reffs_v4_rocksdb_directory_inode directory = fixture();
	struct reffs_v4_rocksdb_directory_inode decoded = { 0 };
	struct reffs_v4_inode_record regular = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	size_t written = 0;

	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN);
	ck_assert_mem_eq(bytes, "R4DIRI1", 7);
	ck_assert_uint_eq(bytes[7], 0);
	ck_assert_uint_eq(bytes[9], 4);
	ck_assert_uint_eq(bytes[11], REFFS_V4_ROCKSDB_DIR_PREPARING);
	ck_assert_uint_eq(bytes[14], 1);
	ck_assert_uint_eq(bytes[15], 0);
	ck_assert_mem_eq(bytes + 64, directory.parent_birth_id, 16);
	ck_assert_uint_eq(bytes[87], 9);
	ck_assert_uint_eq(bytes[95], 2);
	ck_assert_uint_eq(bytes[199], 7);
	ck_assert_mem_eq(bytes + 224, digest, sizeof(digest));
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_decode(bytes, written,
								 &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &directory, sizeof(directory));
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &regular),
			 -EBADMSG);

	directory.metadata.sec_label_len = 3;
	memcpy(directory.metadata.sec_label, "abc", 3);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN + 3);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_decode(bytes, written,
								 &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &directory, sizeof(directory));
	directory.metadata.sec_label_len = REFFS_V4_INODE_MAX_LABEL;
	memset(directory.metadata.sec_label, 'x', REFFS_V4_INODE_MAX_LABEL);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_decode(bytes, written,
								 &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &directory, sizeof(directory));
}
END_TEST

START_TEST(test_directory_inode_refusals_preserve_outputs)
{
	struct reffs_v4_rocksdb_directory_inode directory = fixture();
	struct reffs_v4_rocksdb_directory_inode decoded, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t old_bytes[sizeof(bytes)];
	size_t written = 77, length;

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(old_bytes, bytes, sizeof(bytes));
	directory.metadata.mode = S_IFREG | 0600;
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes, sizeof(bytes), &written),
			 -EINVAL);
	ck_assert_mem_eq(bytes, old_bytes, sizeof(bytes));
	ck_assert_uint_eq(written, 77);
	directory = fixture();
	directory.metadata.parent_ino = directory.inode_no;
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes, sizeof(bytes), &written),
			 -EINVAL);
	directory = fixture();
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes,
				 REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN - 1,
				 &written),
			 -ENOSPC);
	ck_assert_mem_eq(bytes, old_bytes, sizeof(bytes));
	ck_assert_uint_eq(written, 77);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 &directory, bytes, sizeof(bytes), &written),
			 0);
	length = written;
	memset(&decoded, 0xa5, sizeof(decoded));
	sentinel = decoded;
	bytes[length - 1] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_decode(bytes, length,
								 &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[length - 1] ^= 1;
	bytes[218] = 1;
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_decode(bytes, length,
								 &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[218] = 0;
	bytes[199] = 9;
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_decode(bytes, length,
								 &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
}
END_TEST

START_TEST(test_directory_inode_parent_child_join)
{
	struct reffs_v4_rocksdb_directory_inode directory = fixture();
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth_index parent = { 0 }, child = { 0 };
	struct reffs_v4_rocksdb_edge edge = { 0 };
	uint8_t key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];

	memcpy(ns.store_id, directory.store_id, 16);
	memcpy(ns.root_sb_id, directory.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		ns.state_id[i] = i + 0x81;
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(sb.store_id, ns.store_id, 16);
	memcpy(sb.state_id, ns.state_id, 16);
	memcpy(sb.sb_uuid, directory.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		sb.selected_root_id[i] = i + 0xa1;
	sb.sb_id = sb.revision = 1;
	memcpy(parent.store_id, ns.store_id, 16);
	memcpy(parent.sb_uuid, sb.sb_uuid, 16);
	memcpy(parent.birth_id, directory.parent_birth_id, 16);
	parent.sb_id = 1;
	parent.inode_no = 7;
	parent.allocation_serial = 1;
	parent.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	child = parent;
	memcpy(child.birth_id, directory.birth_id, 16);
	child.inode_no = 9;
	child.allocation_serial = 2;
	child.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	memcpy(edge.store_id, ns.store_id, 16);
	memcpy(edge.sb_uuid, sb.sb_uuid, 16);
	memcpy(edge.parent_birth_id, parent.birth_id, 16);
	memcpy(edge.child_birth_id, child.birth_id, 16);
	edge.parent_inode_no = parent.inode_no;
	edge.child_inode_no = child.inode_no;
	edge.cookie = 4;
	edge.phase = REFFS_V4_ROCKSDB_EDGE_PREPARING;
	edge.name_len = 5;
	memcpy(edge.name, "child", 5);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(parent.birth_id,
							  edge.cookie, key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		0);
	directory.parent_birth_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		-EBADMSG);
	directory.parent_birth_id[0] ^= 1;
	directory.metadata.parent_ino++;
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		-EBADMSG);
	directory.metadata.parent_ino--;
	edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		-EBADMSG);
	directory.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		0);
	child.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		0);
	parent.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(
		reffs_v4_rocksdb_directory_inode_join(&ns, &sb, &parent, &child,
						      key, &edge, &directory),
		-EBADMSG);
}
END_TEST

static Suite *directory_suite(void)
{
	Suite *suite = suite_create("offline V4 RocksDB directory inode");
	TCase *core = tcase_create("codec and identity join");

	tcase_add_test(core, test_directory_inode_vector_and_roundtrip);
	tcase_add_test(core, test_directory_inode_refusals_preserve_outputs);
	tcase_add_test(core, test_directory_inode_parent_child_join);
	suite_add_tcase(suite, core);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(directory_suite());
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
