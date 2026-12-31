/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <string.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_birth_index.h"

static struct reffs_v4_rocksdb_birth_index index_fixture(void)
{
	struct reffs_v4_rocksdb_birth_index record = { 0 };

	for (unsigned int i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.sb_uuid[i] = i + 0x21;
		record.birth_id[i] = i + 0x41;
	}
	record.sb_id = 3;
	record.inode_no = 7;
	record.allocation_serial = 11;
	record.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	return record;
}

static void reseal(uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN])
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-BIRTH-INDEX";
	uint8_t input[sizeof(domain) + 96];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 96);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 96));
}

START_TEST(test_birth_index_key_exact_shape)
{
	struct reffs_v4_rocksdb_birth_index record = index_fixture();
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t decoded[16], zero[16] = { 0 };

	memset(key, 0xa5, sizeof(key));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(zero,
		key), -EINVAL);
	for (size_t i = 0; i < sizeof(key); i++)
		ck_assert_uint_eq(key[i], 0xa5);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(
		record.birth_id, key), 0);
	ck_assert_mem_eq(key, "v4birth-id:", 11);
	ck_assert_mem_eq(key + 11, record.birth_id, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_decode(key,
		sizeof(key), decoded), 0);
	ck_assert_mem_eq(decoded, record.birth_id, 16);
	memset(decoded, 0xa5, sizeof(decoded));
	key[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_decode(key,
		sizeof(key), decoded), -EBADMSG);
	for (size_t i = 0; i < sizeof(decoded); i++)
		ck_assert_uint_eq(decoded[i], 0xa5);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_decode(key,
		sizeof(key) - 1, decoded), -EINVAL);
}
END_TEST

START_TEST(test_birth_index_roundtrip_all_states)
{
	struct reffs_v4_rocksdb_birth_index record = index_fixture();
	struct reffs_v4_rocksdb_birth_index decoded;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];

	for (unsigned int phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	     phase <= REFFS_V4_ROCKSDB_BIRTH_TOMBSTONED; phase++) {
		record.phase = phase;
		ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&record,
			bytes), 0);
		ck_assert_mem_eq(bytes, "R4BINDX1", 8);
		ck_assert_uint_eq(bytes[9], 4);
		ck_assert_uint_eq(bytes[11], phase);
		ck_assert_uint_eq(bytes[15], sizeof(bytes));
		ck_assert_uint_eq(bytes[71], 3);
		ck_assert_uint_eq(bytes[79], 7);
		ck_assert_uint_eq(bytes[87], 11);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(bytes,
			sizeof(bytes), &decoded), 0);
		ck_assert_mem_eq(decoded.store_id, record.store_id, 16);
		ck_assert_mem_eq(decoded.sb_uuid, record.sb_uuid, 16);
		ck_assert_mem_eq(decoded.birth_id, record.birth_id, 16);
		ck_assert_uint_eq(decoded.sb_id, record.sb_id);
		ck_assert_uint_eq(decoded.inode_no, record.inode_no);
		ck_assert_uint_eq(decoded.allocation_serial,
			record.allocation_serial);
		ck_assert_uint_eq(decoded.phase, record.phase);
	}
}
END_TEST

START_TEST(test_birth_index_refusal_preserves_result)
{
	struct reffs_v4_rocksdb_birth_index record = index_fixture();
	struct reffs_v4_rocksdb_birth_index result, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t out[sizeof(bytes)];

	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&record,
		bytes), 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	bytes[48] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(bytes,
		sizeof(bytes), &result), -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	bytes[48] ^= 1;
	bytes[11] = 4;
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(bytes,
		sizeof(bytes), &result), -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	bytes[11] = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	memset(bytes + 80, 0, 8);
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(bytes,
		sizeof(bytes), &result), -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(bytes,
		sizeof(bytes) - 1, &result), -EINVAL);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	memset(out, 0xa5, sizeof(out));
	record.allocation_serial = 0;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&record,
		out), -EINVAL);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
}
END_TEST

static Suite *index_suite(void)
{
	Suite *suite = suite_create("offline V4 RocksDB birth index");
	TCase *core = tcase_create("pure codec");

	tcase_add_test(core, test_birth_index_key_exact_shape);
	tcase_add_test(core, test_birth_index_roundtrip_all_states);
	tcase_add_test(core, test_birth_index_refusal_preserves_result);
	suite_add_tcase(suite, core);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(index_suite());
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
