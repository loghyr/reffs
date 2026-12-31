/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <string.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_edge.h"

static struct reffs_v4_rocksdb_edge fixture(void)
{
	struct reffs_v4_rocksdb_edge edge = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		edge.store_id[i] = i + 1;
		edge.sb_uuid[i] = i + 0x21;
		edge.parent_birth_id[i] = i + 0x41;
		edge.child_birth_id[i] = i + 0x61;
	}
	edge.parent_inode_no = 7;
	edge.child_inode_no = 9;
	edge.cookie = 4;
	edge.phase = REFFS_V4_ROCKSDB_EDGE_PREPARING;
	edge.name_len = 5;
	memcpy(edge.name, "child", 5);
	return edge;
}

static void reseal(uint8_t *bytes, size_t length)
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-EDGE";
	uint8_t input[sizeof(domain) + REFFS_V4_ROCKSDB_EDGE_MAX_LEN - 32];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, length - 32);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(domain) + length - 32,
		bytes + length - 32));
}

START_TEST(test_edge_key_and_value)
{
	struct reffs_v4_rocksdb_edge edge = fixture(), decoded = { 0 };
	uint8_t key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t parent[16] = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint64_t cookie = 0;
	size_t written = 0;

	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
		edge.parent_birth_id, edge.cookie, key), 0);
	ck_assert_mem_eq(key, "v4edge:", 7);
	ck_assert_mem_eq(key + 7, edge.parent_birth_id, 16);
	ck_assert_uint_eq(key[30], 4);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_decode(key,
		sizeof(key), parent, &cookie), 0);
	ck_assert_mem_eq(parent, edge.parent_birth_id, 16);
	ck_assert(cookie == 4);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&edge, bytes,
		sizeof(bytes), &written), 0);
	ck_assert_uint_eq(written, 149);
	ck_assert_mem_eq(bytes, "R4DEDGE1", 8);
	ck_assert_uint_eq(bytes[9], 4);
	ck_assert_uint_eq(bytes[11], REFFS_V4_ROCKSDB_EDGE_PREPARING);
	ck_assert_uint_eq(bytes[15], written);
	ck_assert_mem_eq(bytes + 112, "child", 5);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_decode(bytes,
		written, &decoded), 0);
	ck_assert_mem_eq(&edge, &decoded, sizeof(edge));

	edge.name_len = REFFS_V4_ROCKSDB_EDGE_MAX_NAME;
	memset(edge.name, 'x', edge.name_len);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&edge, bytes,
		sizeof(bytes), &written), 0);
	ck_assert_uint_eq(written, REFFS_V4_ROCKSDB_EDGE_MAX_LEN);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_decode(bytes,
		written, &decoded), 0);
	ck_assert_mem_eq(&edge, &decoded, sizeof(edge));
}
END_TEST

START_TEST(test_edge_refusals_preserve_outputs)
{
	struct reffs_v4_rocksdb_edge edge = fixture(), decoded, sentinel;
	uint8_t key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN], old_key[sizeof(key)];
	uint8_t bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN], old_bytes[sizeof(bytes)];
	uint8_t parent[16], old_parent[16];
	uint64_t cookie = 77;
	size_t written = 77, length;

	memset(key, 0xa5, sizeof(key));
	memcpy(old_key, key, sizeof(key));
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
		edge.parent_birth_id, 3, key), -EINVAL);
	ck_assert_mem_eq(key, old_key, sizeof(key));
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
		edge.parent_birth_id, 4, key), 0);
	memset(parent, 0xa5, sizeof(parent));
	memcpy(old_parent, parent, sizeof(parent));
	key[0] = 'X';
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_decode(key,
		sizeof(key), parent, &cookie), -EBADMSG);
	ck_assert_mem_eq(parent, old_parent, sizeof(parent));
	ck_assert(cookie == 77);

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(old_bytes, bytes, sizeof(bytes));
	edge.name[0] = '/';
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&edge, bytes,
		sizeof(bytes), &written), -EINVAL);
	ck_assert_mem_eq(bytes, old_bytes, sizeof(bytes));
	ck_assert_uint_eq(written, 77);
	edge = fixture();
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&edge, bytes,
		REFFS_V4_ROCKSDB_EDGE_MIN_LEN, &written), -ENOSPC);
	ck_assert_uint_eq(written, 77);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&edge, bytes,
		sizeof(bytes), &written), 0);
	length = written;
	memset(&decoded, 0xa5, sizeof(decoded));
	sentinel = decoded;
	bytes[length - 1] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_decode(bytes,
		length, &decoded), -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[length - 1] ^= 1;
	bytes[106] = 1;
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_decode(bytes,
		length, &decoded), -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[106] = 0;
	bytes[112] = '/';
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_decode(bytes,
		length, &decoded), -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[112] = 'c';
	bytes[11] = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	reseal(bytes, length);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_decode(bytes,
		length, &decoded), 0);
	ck_assert_uint_eq(decoded.phase, REFFS_V4_ROCKSDB_EDGE_ENABLED);
}
END_TEST

START_TEST(test_edge_independent_identity_join)
{
	struct reffs_v4_rocksdb_edge edge = fixture();
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth_index child = { 0 };
	uint8_t key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];

	memcpy(ns.store_id, edge.store_id, 16);
	memcpy(ns.root_sb_id, edge.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++) {
		ns.state_id[i] = i + 0x81;
		sb.selected_root_id[i] = i + 0xa1;
	}
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(sb.store_id, ns.store_id, 16);
	memcpy(sb.state_id, ns.state_id, 16);
	memcpy(sb.sb_uuid, edge.sb_uuid, 16);
	sb.sb_id = sb.revision = 1;
	memcpy(child.store_id, edge.store_id, 16);
	memcpy(child.sb_uuid, edge.sb_uuid, 16);
	memcpy(child.birth_id, edge.child_birth_id, 16);
	child.sb_id = 1;
	child.inode_no = edge.child_inode_no;
	child.allocation_serial = 1;
	child.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
		edge.parent_birth_id, edge.cookie, key), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_identity_join(&ns, &sb,
		1, edge.sb_uuid, edge.parent_inode_no,
		edge.parent_birth_id, &child, key, sizeof(key), &edge), 0);
	edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_identity_join(&ns, &sb,
		1, edge.sb_uuid, edge.parent_inode_no,
		edge.parent_birth_id, &child, key, sizeof(key), &edge), 0);
	child.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_identity_join(&ns, &sb,
		1, edge.sb_uuid, edge.parent_inode_no,
		edge.parent_birth_id, &child, key, sizeof(key), &edge), 0);
	edge.phase = REFFS_V4_ROCKSDB_EDGE_PREPARING;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_identity_join(&ns, &sb,
		1, edge.sb_uuid, edge.parent_inode_no,
		edge.parent_birth_id, &child, key, sizeof(key), &edge), -EBADMSG);
	child.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	edge.child_inode_no++;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_identity_join(&ns, &sb,
		1, edge.sb_uuid, edge.parent_inode_no,
		edge.parent_birth_id, &child, key, sizeof(key), &edge), -EBADMSG);
	edge.child_inode_no--;
	key[30]++;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_identity_join(&ns, &sb,
		1, edge.sb_uuid, edge.parent_inode_no,
		edge.parent_birth_id, &child, key, sizeof(key), &edge), -EBADMSG);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_rocksdb_edge");
	TCase *tc = tcase_create("edge");
	SRunner *runner = srunner_create(suite);
	int failures;

	tcase_add_test(tc, test_edge_key_and_value);
	tcase_add_test(tc, test_edge_refusals_preserve_outputs);
	tcase_add_test(tc, test_edge_independent_identity_join);
	suite_add_tcase(suite, tc);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
