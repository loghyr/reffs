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

#include "reffs/v4_native_binding.h"
#include "reffs/v4_rocksdb_binding.h"

static struct reffs_v4_rocksdb_binding fixture(void)
{
	struct reffs_v4_rocksdb_binding record = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.state_id[i] = i + 0x21;
		record.root_sb_id[i] = i + 0x41;
	}
	record.revision = UINT64_C(0x0102030405060708);
	record.boot_incarnation = UINT64_C(0x1112131415161718);
	record.phase = REFFS_V4_ROCKSDB_PREPARING;
	return record;
}

static struct reffs_v4_rocksdb_sb_binding sb_fixture(void)
{
	struct reffs_v4_rocksdb_sb_binding record = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.state_id[i] = i + 0x21;
		record.sb_uuid[i] = i + 0x41;
		record.selected_root_id[i] = i + 0x61;
	}
	record.sb_id = 1;
	record.revision = UINT64_C(0x0102030405060708);
	return record;
}

static void reseal(uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-NAMESPACE";
	uint8_t input[sizeof(domain) + 96];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 96);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 96));
}

static void expect_bad_record(const uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	struct reffs_v4_rocksdb_binding result, sentinel;

	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(
				 bytes, REFFS_V4_ROCKSDB_BINDING_LEN, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
}

START_TEST(test_rocksdb_binding_fixed_vector_and_roundtrip)
{
	struct reffs_v4_rocksdb_binding original = fixture(), decoded = { 0 };
	struct reffs_v4_native_binding native = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	static const uint8_t header[16] = {
		'R', '4', 'N', 'S', 'B', 'I', 'N', 'D',
		0,   4,	  0,   1,   0,	 0,   0,   128,
	};
	static const uint8_t revision[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	static const uint8_t boot[8] = { 0x11, 0x12, 0x13, 0x14,
					 0x15, 0x16, 0x17, 0x18 };
	static const uint8_t digest[32] = {
		0x1e, 0x8f, 0x17, 0xa9, 0xb9, 0xa9, 0x05, 0xfa,
		0x95, 0x71, 0xa3, 0x32, 0x09, 0x25, 0x46, 0x47,
		0xdb, 0x7c, 0xad, 0x2c, 0x17, 0x7c, 0x23, 0x52,
		0xca, 0xd0, 0xa5, 0xff, 0x36, 0x31, 0x17, 0xad,
	};

	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&original, bytes), 0);
	ck_assert_mem_eq(bytes, header, sizeof(header));
	ck_assert_mem_eq(bytes + 16, original.store_id, 16);
	ck_assert_mem_eq(bytes + 32, original.state_id, 16);
	ck_assert_mem_eq(bytes + 48, original.root_sb_id, 16);
	ck_assert_mem_eq(bytes + 64, revision, sizeof(revision));
	ck_assert_mem_eq(bytes + 72, boot, sizeof(boot));
	for (unsigned int i = 80; i < 96; i++)
		ck_assert_uint_eq(bytes[i], 0);
	ck_assert_mem_eq(bytes + 96, digest, sizeof(digest));
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(bytes, sizeof(bytes),
							 &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &original, sizeof(original));
	ck_assert_int_eq(reffs_v4_native_binding_decode(bytes, sizeof(bytes),
							&native),
			 -EINVAL);
}
END_TEST

START_TEST(test_rocksdb_binding_encode_refuses_invalid_fields)
{
	struct reffs_v4_rocksdb_binding record = fixture();
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN], unchanged[sizeof(bytes)];

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(unchanged, bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(NULL, bytes), -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, NULL),
			 -EINVAL);
	memset(record.store_id, 0, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, bytes),
			 -EINVAL);
	record = fixture();
	memset(record.state_id, 0, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, bytes),
			 -EINVAL);
	record = fixture();
	memset(record.root_sb_id, 0, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, bytes),
			 -EINVAL);
	record = fixture();
	record.revision = 0;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, bytes),
			 -EINVAL);
	record = fixture();
	record.boot_incarnation = 0;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, bytes),
			 -EINVAL);
	record = fixture();
	record.phase = 3;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&record, bytes),
			 -EINVAL);
	ck_assert_mem_eq(bytes, unchanged, sizeof(bytes));
}
END_TEST

START_TEST(test_rocksdb_binding_decode_refuses_damage_and_unknowns)
{
	struct reffs_v4_rocksdb_binding original = fixture(), result;
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN], damaged[sizeof(bytes)];

	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&original, bytes), 0);
	memset(&result, 0xa5, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(
				 bytes, sizeof(bytes) - 1, &result),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(
				 bytes, sizeof(bytes) + 1, &result),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(NULL, sizeof(bytes),
							 &result),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(bytes, sizeof(bytes),
							 NULL),
			 -EINVAL);

	memcpy(damaged, bytes, sizeof(bytes));
	damaged[16] ^= 1; /* checksum */
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[0] ^= 1; /* format magic */
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[9] = 5; /* unknown version */
	reseal(damaged);
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[15] = 127; /* wrong exact length */
	reseal(damaged);
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[80] = 1; /* reserved byte, even with a matching digest */
	reseal(damaged);
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[11] = 3; /* unknown phase */
	reseal(damaged);
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	memset(damaged + 32, 0, 16); /* zero state identity */
	reseal(damaged);
	expect_bad_record(damaged);
	memcpy(damaged, bytes, sizeof(bytes));
	memset(damaged + 72, 0, 8); /* zero boot incarnation */
	reseal(damaged);
	expect_bad_record(damaged);
}
END_TEST

START_TEST(test_rocksdb_binding_enabled_roundtrip)
{
	struct reffs_v4_rocksdb_binding original = fixture(), result = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN];

	original.phase = REFFS_V4_ROCKSDB_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&original, bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(bytes, sizeof(bytes),
							 &result),
			 0);
	ck_assert_mem_eq(&result, &original, sizeof(result));
}
END_TEST

START_TEST(test_rocksdb_sb_binding_fixed_vector_and_join)
{
	struct reffs_v4_rocksdb_binding ns = fixture();
	struct reffs_v4_rocksdb_sb_binding sb = sb_fixture(), decoded = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	static const uint8_t header[16] = {
		'R', '4', 'S', 'B', 'B', 'I', 'N', 'D',
		0,   4,	  0,   0,   0,	 0,   0,   160,
	};
	static const uint8_t digest[32] = {
		0x86, 0x36, 0xf2, 0xf6, 0x40, 0xb3, 0xfb, 0x8b,
		0x63, 0xcf, 0xb7, 0xd3, 0xb2, 0xf6, 0x0b, 0xe5,
		0x16, 0xb1, 0xd3, 0xd2, 0x67, 0xc2, 0x38, 0xc8,
		0x9b, 0x20, 0x17, 0x89, 0xd3, 0x89, 0x48, 0x07,
	};

	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, bytes), 0);
	ck_assert_mem_eq(bytes, header, sizeof(header));
	ck_assert_mem_eq(bytes + 16, sb.store_id, 16);
	ck_assert_mem_eq(bytes + 32, sb.state_id, 16);
	ck_assert_mem_eq(bytes + 48, sb.sb_uuid, 16);
	ck_assert_uint_eq(bytes[71], 1);
	ck_assert_mem_eq(bytes + 80, sb.selected_root_id, 16);
	for (unsigned int i = 96; i < 128; i++)
		ck_assert_uint_eq(bytes[i], 0);
	ck_assert_mem_eq(bytes + 128, digest, sizeof(digest));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(
				 bytes, sizeof(bytes), &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &sb, sizeof(sb));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &decoded, 1,
							  ns.root_sb_id),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(bytes, sizeof(bytes),
							 &ns),
			 -EINVAL);
}
END_TEST

START_TEST(test_rocksdb_sb_binding_refuses_damage_and_invalid_fields)
{
	struct reffs_v4_rocksdb_sb_binding sb = sb_fixture(), result, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN], damaged[sizeof(bytes)];
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-SUPERBLOCK";
	uint8_t input[sizeof(domain) + 128];

	memset(bytes, 0xa5, sizeof(bytes));
	sb.sb_id = 0;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, bytes),
			 -EINVAL);
	for (unsigned int i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
	sb = sb_fixture();
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, bytes), 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(
				 bytes, sizeof(bytes) - 1, &result),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(NULL, sizeof(bytes),
							    &result),
			 -EINVAL);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[80] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(
				 damaged, sizeof(damaged), &result),
			 -EBADMSG);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[9] = 5;
	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), damaged, 128);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), damaged + 128));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(
				 damaged, sizeof(damaged), &result),
			 -EBADMSG);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[96] = 1;
	memcpy(input + sizeof(domain), damaged, 128);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), damaged + 128));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(
				 damaged, sizeof(damaged), &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
}
END_TEST

START_TEST(test_rocksdb_sb_binding_join_refuses_mismatch)
{
	struct reffs_v4_rocksdb_binding ns = fixture();
	struct reffs_v4_rocksdb_sb_binding sb = sb_fixture();

	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 1,
							  ns.root_sb_id),
			 0);
	sb.store_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 1,
							  ns.root_sb_id),
			 -EBADMSG);
	sb = sb_fixture();
	sb.state_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 1,
							  ns.root_sb_id),
			 -EBADMSG);
	sb = sb_fixture();
	sb.revision++;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 1,
							  ns.root_sb_id),
			 -EBADMSG);
	sb = sb_fixture();
	sb.sb_uuid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 1,
							  sb.sb_uuid),
			 -EBADMSG);
	sb.sb_id =
		3; /* A non-root has its own UUID, not namespace root UUID. */
	ck_assert_int_eq(
		reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 3, sb.sb_uuid), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 4,
							  sb.sb_uuid),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(&ns, &sb, 3,
							  ns.root_sb_id),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_join(NULL, &sb, 3,
							  sb.sb_uuid),
			 -EINVAL);
}
END_TEST

START_TEST(test_rocksdb_sb_binding_set_requires_complete_registry)
{
	struct reffs_v4_rocksdb_binding ns = fixture();
	struct reffs_v4_rocksdb_sb_binding records[3];
	struct reffs_v4_rocksdb_expected_sb expected[3] = { 0 };

	records[2] = sb_fixture();
	expected[0].sb_id = 1;
	memcpy(expected[0].sb_uuid, records[2].sb_uuid, 16);
	for (unsigned int i = 0; i < 2; i++) {
		records[i] = sb_fixture();
		records[i].sb_id = i + 3;
		records[i].sb_uuid[0] = i + 0x81;
		records[i].selected_root_id[0] = i + 0x91;
		expected[i + 1].sb_id = records[i].sb_id;
		memcpy(expected[i + 1].sb_uuid, records[i].sb_uuid, 16);
	}
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 3,
							       expected, 3),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 2,
							       expected, 3),
			 -EBADMSG);
	records[0].sb_id = 4; /* Duplicate 4; selected 3 is absent. */
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 3,
							       expected, 3),
			 -EBADMSG);
	records[0].sb_id = 3;
	records[0].state_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 3,
							       expected, 3),
			 -EBADMSG);
	records[0].state_id[0] ^= 1;
	expected[1].sb_uuid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 3,
							       expected, 3),
			 -EBADMSG);
}
END_TEST

START_TEST(test_rocksdb_sb_binding_set_refuses_invalid_registry)
{
	struct reffs_v4_rocksdb_binding ns = fixture();
	struct reffs_v4_rocksdb_sb_binding records[2];
	struct reffs_v4_rocksdb_expected_sb expected[2] = { 0 };

	records[0] = sb_fixture();
	records[1] = sb_fixture();
	records[1].sb_id = 3;
	records[1].sb_uuid[0] = 0x81;
	expected[0].sb_id = 1;
	memcpy(expected[0].sb_uuid, records[0].sb_uuid, 16);
	expected[1].sb_id = 3;
	memcpy(expected[1].sb_uuid, records[1].sb_uuid, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 2,
							       expected, 2),
			 0);
	expected[1].sb_id = 1; /* Duplicate registry number. */
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 2,
							       expected, 2),
			 -EINVAL);
	expected[1].sb_id = 3;
	memcpy(expected[1].sb_uuid, expected[0].sb_uuid, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 2,
							       expected, 2),
			 -EINVAL);
	memcpy(expected[1].sb_uuid, records[1].sb_uuid, 16);
	records[0].sb_id = 2;
	expected[0].sb_id = 2; /* A selected set without its root. */
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 2,
							       expected, 2),
			 -EINVAL);
	records[0].sb_id = 1;
	expected[0].sb_id = 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(&ns, records, 2,
							       expected, 0),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_set_check(
				 &ns, records, 2, expected,
				 REFFS_V4_ROCKSDB_MAX_SUPERBLOCKS + 1),
			 -EINVAL);
}
END_TEST

START_TEST(test_rocksdb_snapshot_validates_raw_complete_set)
{
	struct reffs_v4_rocksdb_binding ns = fixture(), result = { 0 };
	struct reffs_v4_rocksdb_sb_binding root = sb_fixture(),
					   other = sb_fixture();
	struct reffs_v4_rocksdb_expected_sb expected[2] = { 0 };
	uint8_t ns_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t root_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t other_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	struct reffs_v4_rocksdb_record_slice slices[2] = {
		{ other_bytes, sizeof(other_bytes) },
		{ root_bytes, sizeof(root_bytes) },
	};

	other.sb_id = 3;
	other.sb_uuid[0] = 0x81;
	other.selected_root_id[0] = 0x91;
	expected[0].sb_id = 1;
	memcpy(expected[0].sb_uuid, root.sb_uuid, 16);
	expected[1].sb_id = 3;
	memcpy(expected[1].sb_uuid, other.sb_uuid, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&ns, ns_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&root, root_bytes),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_sb_binding_encode(&other, other_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 ns_bytes, sizeof(ns_bytes), slices, 2,
				 expected, 2, &result),
			 0);
	ck_assert_mem_eq(&result, &ns, sizeof(ns));
}
END_TEST

START_TEST(test_rocksdb_snapshot_refuses_damage_without_result)
{
	struct reffs_v4_rocksdb_binding ns = fixture(), result, sentinel;
	struct reffs_v4_rocksdb_sb_binding root = sb_fixture();
	struct reffs_v4_rocksdb_expected_sb expected = { .sb_id = 1 };
	uint8_t ns_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t root_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	struct reffs_v4_rocksdb_record_slice slice = {
		root_bytes,
		sizeof(root_bytes),
	};

	memcpy(expected.sb_uuid, root.sb_uuid, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&ns, ns_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&root, root_bytes),
			 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 ns_bytes, sizeof(ns_bytes), &slice, 1,
				 &expected, 1, &result),
			 0);
	memcpy(&result, &sentinel, sizeof(result));
	root_bytes[80] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 ns_bytes, sizeof(ns_bytes), &slice, 1,
				 &expected, 1, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	root_bytes[80] ^= 1;
	slice.length--;
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 ns_bytes, sizeof(ns_bytes), &slice, 1,
				 &expected, 1, &result),
			 -EINVAL);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	slice.length++;
	ns_bytes[16] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 ns_bytes, sizeof(ns_bytes), &slice, 1,
				 &expected, 1, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ns_bytes[16] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 ns_bytes, sizeof(ns_bytes), &slice, 0,
				 &expected, 1, &result),
			 -EINVAL);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
}
END_TEST

START_TEST(test_rocksdb_inode_birth_identity_join)
{
	struct reffs_v4_rocksdb_binding ns = fixture();
	struct reffs_v4_rocksdb_sb_binding sb = sb_fixture();
	struct reffs_v4_inode_record inode = { 0 }, decoded = { 0 };
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN], wrong_file[16];
	size_t written = 0;

	memcpy(inode.store_id, ns.store_id, 16);
	memcpy(inode.super_id, sb.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		inode.file_id[i] = i + 0xa1;
	inode.inode_no = 17;
	inode.revision =
		2; /* Per-inode revision is not the namespace revision. */
	inode.phase = REFFS_V4_INODE_PREPARING;
	inode.metadata.nlink = 1;
	inode.metadata.mode = S_IFREG | 0640;
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, bytes, sizeof(bytes),
					       &written),
			 0);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &decoded), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 17, inode.file_id,
				 &decoded),
			 0);
	memcpy(wrong_file, inode.file_id, 16);
	wrong_file[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 17, wrong_file,
				 &decoded),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 18, inode.file_id,
				 &decoded),
			 -EBADMSG);
	decoded.super_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 17, inode.file_id,
				 &decoded),
			 -EBADMSG);
	decoded.super_id[0] ^= 1;
	decoded.store_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 17, inode.file_id,
				 &decoded),
			 -EBADMSG);
	decoded.store_id[0] ^= 1;
	decoded.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 17, inode.file_id,
				 &decoded),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, 1, ns.root_sb_id, 17, NULL,
				 &decoded),
			 -EINVAL);
}
END_TEST

static Suite *binding_suite(void)
{
	Suite *suite = suite_create("V4 RocksDB namespace binding codec");
	TCase *core = tcase_create("fixed record");

	tcase_add_test(core, test_rocksdb_binding_fixed_vector_and_roundtrip);
	tcase_add_test(core,
		       test_rocksdb_binding_encode_refuses_invalid_fields);
	tcase_add_test(core,
		       test_rocksdb_binding_decode_refuses_damage_and_unknowns);
	tcase_add_test(core, test_rocksdb_binding_enabled_roundtrip);
	tcase_add_test(core, test_rocksdb_sb_binding_fixed_vector_and_join);
	tcase_add_test(
		core,
		test_rocksdb_sb_binding_refuses_damage_and_invalid_fields);
	tcase_add_test(core, test_rocksdb_sb_binding_join_refuses_mismatch);
	tcase_add_test(core,
		       test_rocksdb_sb_binding_set_requires_complete_registry);
	tcase_add_test(core,
		       test_rocksdb_sb_binding_set_refuses_invalid_registry);
	tcase_add_test(core, test_rocksdb_snapshot_validates_raw_complete_set);
	tcase_add_test(core,
		       test_rocksdb_snapshot_refuses_damage_without_result);
	tcase_add_test(core, test_rocksdb_inode_birth_identity_join);
	suite_add_tcase(suite, core);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(binding_suite());

	srunner_run_all(runner, CK_NORMAL);
	int failed = srunner_ntests_failed(runner);

	srunner_free(runner);
	return failed ? 1 : 0;
}
