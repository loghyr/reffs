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

#include "reffs/v4_rocksdb_birth_counter.h"

static struct reffs_v4_rocksdb_birth_counter fixture(void)
{
	struct reffs_v4_rocksdb_birth_counter record = { 0 };

	for (unsigned int i = 0; i < 16; i++)
		record.store_id[i] = i + 1;
	return record;
}

static void reseal(uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN])
{
	static const uint8_t domain[] = "REFFS-V4-ROCKSDB-BIRTH-COUNTER";
	uint8_t input[sizeof(domain) + 64];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 64);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 64));
}

START_TEST(test_counter_roundtrip_and_exact_bytes)
{
	struct reffs_v4_rocksdb_birth_counter record = fixture();
	struct reffs_v4_rocksdb_birth_counter decoded;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	const uint64_t values[] = { 0, 1, UINT64_C(0x0102030405060708),
				    UINT64_MAX };

	ck_assert_str_eq(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			 "v4birth-highwater");
	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
		record.high_water = values[i];
		ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&record,
								       bytes),
				 0);
		ck_assert_mem_eq(bytes, "R4BCNTR1", 8);
		ck_assert_uint_eq(bytes[9], 4);
		ck_assert_uint_eq(bytes[15], sizeof(bytes));
		ck_assert_mem_eq(bytes + 16, record.store_id, 16);
		if (record.high_water == UINT64_C(0x0102030405060708)) {
			static const uint8_t expected[] = { 1, 2, 3, 4,
							    5, 6, 7, 8 };
			ck_assert_mem_eq(bytes + 32, expected,
					 sizeof(expected));
		}
		ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_decode(
					 bytes, sizeof(bytes), &decoded),
				 0);
		ck_assert_mem_eq(decoded.store_id, record.store_id, 16);
		ck_assert_uint_eq(decoded.high_water, record.high_water);
	}
}
END_TEST

START_TEST(test_counter_refusal_keeps_outputs)
{
	struct reffs_v4_rocksdb_birth_counter record = fixture();
	struct reffs_v4_rocksdb_birth_counter decoded, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t out[sizeof(bytes)];

	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&record, bytes),
			 0);
	memset(&decoded, 0xa5, sizeof(decoded));
	sentinel = decoded;
	bytes[16] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_decode(
				 bytes, sizeof(bytes), &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[16] ^= 1;
	bytes[40] = 1;
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_decode(
				 bytes, sizeof(bytes), &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[40] = 0;
	bytes[9] = 5;
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_decode(
				 bytes, sizeof(bytes), &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	bytes[9] = 4;
	memset(bytes + 16, 0, 16);
	reseal(bytes);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_decode(
				 bytes, sizeof(bytes), &decoded),
			 -EBADMSG);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_decode(
				 bytes, sizeof(bytes) - 1, &decoded),
			 -EINVAL);
	ck_assert_mem_eq(&decoded, &sentinel, sizeof(decoded));
	memset(out, 0xa5, sizeof(out));
	memset(record.store_id, 0, sizeof(record.store_id));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&record, out),
			 -EINVAL);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
}
END_TEST

static Suite *counter_suite(void)
{
	Suite *suite = suite_create("offline V4 RocksDB birth counter");
	TCase *core = tcase_create("pure codec");

	tcase_add_test(core, test_counter_roundtrip_and_exact_bytes);
	tcase_add_test(core, test_counter_refusal_keeps_outputs);
	suite_add_tcase(suite, core);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(counter_suite());
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
