/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <check.h>

#include "reffs/dstore.h"
#include "reffs/filehandle.h"
#include "reffs/v4_filehandle_codec.h"
#include "reffs/v4_rocksdb_binding.h"
#include "reffs/v4_rocksdb_birth.h"

static_assert(REFFS_V4_FILEHANDLE_LEN <= DSTORE_MAX_FH,
	      "candidate handle exceeds local DS buffer");

static struct reffs_v4_filehandle fixture(void)
{
	struct reffs_v4_filehandle record = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		record.filesystem_id[i] = i + 0x21;
		record.file_id[i] = i + 0x41;
	}
	record.sb_id = 3;
	record.inode_no = UINT64_C(0x0102030405060708);
	return record;
}

START_TEST(test_opaque_filehandle_attribute_equality)
{
	struct network_file_handle legacy = {
		.nfh_vers = FILEHANDLE_VERSION_1,
		.nfh_sb = 3,
		.nfh_ino = 41,
	};
	struct network_file_handle changed = legacy;
	struct reffs_v4_filehandle birth = fixture();
	uint8_t first[REFFS_V4_FILEHANDLE_LEN];
	uint8_t second[REFFS_V4_FILEHANDLE_LEN];

	ck_assert(reffs_filehandle_bytes_equal(&legacy, sizeof(legacy),
					       &changed, sizeof(changed)));
	ck_assert(network_file_handles_equal(&legacy, &changed));
	changed.nfh_vers++;
	ck_assert(!reffs_filehandle_bytes_equal(&legacy, sizeof(legacy),
						&changed, sizeof(changed)));
	ck_assert(!network_file_handles_equal(&legacy, &changed));
	changed = legacy;
	changed.nfh_reserved_1 = 1;
	ck_assert(!reffs_filehandle_bytes_equal(&legacy, sizeof(legacy),
						&changed, sizeof(changed)));
	ck_assert_int_eq(reffs_v4_filehandle_encode(&birth, first), 0);
	ck_assert(reffs_filehandle_bytes_equal(first, sizeof(first), first,
					       sizeof(first)));
	birth.file_id[0]++;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&birth, second), 0);
	ck_assert(!reffs_filehandle_bytes_equal(first, sizeof(first), second,
						sizeof(second)));
	ck_assert(!reffs_filehandle_bytes_equal(first, sizeof(first), second,
						sizeof(second) - 1));
	ck_assert(!reffs_filehandle_bytes_equal(NULL, sizeof(first), second,
						sizeof(second)));
}
END_TEST

START_TEST(test_v4_filehandle_fixed_bytes_and_roundtrip)
{
	struct reffs_v4_filehandle original = fixture(), decoded = { 0 };
	uint8_t bytes[REFFS_V4_FILEHANDLE_LEN];
	static const uint8_t prefix[8] = {
		'R', '4', 'F', 'H', 0, 2, 0, 64,
	};
	static const uint8_t ino[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

	ck_assert_int_eq(reffs_v4_filehandle_encode(&original, bytes), 0);
	ck_assert_mem_eq(bytes, prefix, sizeof(prefix));
	ck_assert_mem_eq(bytes + 8, original.filesystem_id, 16);
	ck_assert_mem_eq(bytes + 24, original.file_id, 16);
	for (unsigned int i = 40; i < 47; i++)
		ck_assert_uint_eq(bytes[i], 0);
	ck_assert_uint_eq(bytes[47], 3);
	ck_assert_mem_eq(bytes + 48, ino, sizeof(ino));
	for (unsigned int i = 56; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0);
	ck_assert_int_eq(
		reffs_v4_filehandle_decode(bytes, sizeof(bytes), &decoded), 0);
	ck_assert_mem_eq(&decoded, &original, sizeof(original));
}
END_TEST

START_TEST(test_v4_filehandle_refusal_keeps_outputs)
{
	struct reffs_v4_filehandle record = fixture(), result, sentinel;
	uint8_t bytes[REFFS_V4_FILEHANDLE_LEN], damaged[sizeof(bytes)];

	memset(bytes, 0xa5, sizeof(bytes));
	record.sb_id = 0;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&record, bytes), -EINVAL);
	record = fixture();
	memset(record.file_id, 0, 16);
	ck_assert_int_eq(reffs_v4_filehandle_encode(&record, bytes), -EINVAL);
	for (unsigned int i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
	record = fixture();
	ck_assert_int_eq(reffs_v4_filehandle_encode(&record, bytes), 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_filehandle_decode(bytes, sizeof(bytes) - 1,
						    &result),
			 -EINVAL);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[5] = 3;
	ck_assert_int_eq(reffs_v4_filehandle_decode(damaged, sizeof(damaged),
						    &result),
			 -EBADMSG);
	memcpy(damaged, bytes, sizeof(bytes));
	damaged[56] = 1;
	ck_assert_int_eq(reffs_v4_filehandle_decode(damaged, sizeof(damaged),
						    &result),
			 -EBADMSG);
	memcpy(damaged, bytes, sizeof(bytes));
	memset(damaged + 8, 0, 16);
	ck_assert_int_eq(reffs_v4_filehandle_decode(damaged, sizeof(damaged),
						    &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
}
END_TEST

START_TEST(test_v4_filehandle_birth_joins_offline_inode)
{
	struct reffs_v4_filehandle original = fixture(), decoded = { 0 };
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth birth = { 0 }, read_birth = { 0 };
	struct reffs_v4_inode_record inode = { 0 };
	uint8_t bytes[REFFS_V4_FILEHANDLE_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];

	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = sb.store_id[i] = inode.store_id[i] = i + 1;
		ns.state_id[i] = sb.state_id[i] = i + 0x61;
		ns.root_sb_id[i] = i + 0x81;
		sb.selected_root_id[i] = i + 0xa1;
	}
	ns.revision = sb.revision = 1;
	ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	sb.sb_id = original.sb_id;
	memcpy(sb.sb_uuid, original.filesystem_id, 16);
	memcpy(inode.super_id, sb.sb_uuid, 16);
	memcpy(inode.file_id, original.file_id, 16);
	inode.inode_no = original.inode_no;
	inode.revision = 1;
	inode.phase = REFFS_V4_INODE_PREPARING;
	memcpy(birth.store_id, ns.store_id, 16);
	memcpy(birth.sb_uuid, sb.sb_uuid, 16);
	memcpy(birth.birth_id, original.file_id, 16);
	birth.sb_id = original.sb_id;
	birth.inode_no = original.inode_no;
	birth.revision = 1;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&original, bytes), 0);
	ck_assert_int_eq(
		reffs_v4_filehandle_decode(bytes, sizeof(bytes), &decoded), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, birth_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_decode(
				 birth_bytes, sizeof(birth_bytes), &read_birth),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_inode_identity_check(
				 &ns, &sb, decoded.sb_id, decoded.filesystem_id,
				 decoded.inode_no, decoded.file_id, &inode),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, decoded.sb_id, decoded.filesystem_id,
				 decoded.inode_no, decoded.file_id, &read_birth,
				 &inode),
			 0);
	decoded.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, decoded.sb_id, decoded.filesystem_id,
				 decoded.inode_no, decoded.file_id, &read_birth,
				 &inode),
			 -EBADMSG);
	decoded.file_id[0] ^= 1;
	decoded.inode_no++;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_regular_file_join(
				 &ns, &sb, decoded.sb_id, decoded.filesystem_id,
				 decoded.inode_no, decoded.file_id, &read_birth,
				 &inode),
			 -EBADMSG);
}
END_TEST

START_TEST(test_v4_directory_handle_joins_birth_sidecar)
{
	struct reffs_v4_filehandle handle = fixture(), decoded = { 0 };
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth birth = { 0 };
	uint8_t bytes[REFFS_V4_FILEHANDLE_LEN];

	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = sb.store_id[i] = birth.store_id[i] = i + 1;
		ns.state_id[i] = sb.state_id[i] = i + 0x61;
		ns.root_sb_id[i] = i + 0x81;
		sb.selected_root_id[i] = i + 0xa1;
	}
	ns.revision = sb.revision = 1;
	ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	sb.sb_id = handle.sb_id;
	memcpy(sb.sb_uuid, handle.filesystem_id, 16);
	memcpy(birth.sb_uuid, handle.filesystem_id, 16);
	memcpy(birth.birth_id, handle.file_id, 16);
	birth.sb_id = handle.sb_id;
	birth.inode_no = handle.inode_no;
	birth.revision = 1;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&handle, bytes), 0);
	ck_assert_int_eq(
		reffs_v4_filehandle_decode(bytes, sizeof(bytes), &decoded), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(
				 &ns, &sb, decoded.sb_id, decoded.filesystem_id,
				 decoded.inode_no, decoded.file_id, &birth),
			 0);
	birth.sb_uuid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_join(
				 &ns, &sb, decoded.sb_id, decoded.filesystem_id,
				 decoded.inode_no, decoded.file_id, &birth),
			 -EBADMSG);
}
END_TEST

static Suite *filehandle_suite(void)
{
	Suite *suite = suite_create("offline V4 filehandle codec");
	TCase *core = tcase_create("candidate 64-byte record");

	tcase_add_test(core, test_opaque_filehandle_attribute_equality);
	tcase_add_test(core, test_v4_filehandle_fixed_bytes_and_roundtrip);
	tcase_add_test(core, test_v4_filehandle_refusal_keeps_outputs);
	tcase_add_test(core, test_v4_filehandle_birth_joins_offline_inode);
	tcase_add_test(core, test_v4_directory_handle_joins_birth_sidecar);
	suite_add_tcase(suite, core);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(filehandle_suite());
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
