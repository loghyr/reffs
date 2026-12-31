/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <check.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "nfs4/chunk_checksum.h"
#include "chunk_v4_request.h"

static CHUNK_WRITE4args write_args(uint8_t *payload, uint32_t payload_len,
	uint32_t *ids, uint32_t count)
{
	return (CHUNK_WRITE4args) {
		.cwa_cohort_id = UINT64_C(0x0102030405060708),
		.cwa_client_id = 9,
		.cwa_co_ids = { .cwa_co_ids_len = count,
			.cwa_co_ids_val = ids },
		.cwa_payload_id = 11,
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = 3,
		.cwa_chunks = { .cwa_chunks_len = payload_len,
			.cwa_chunks_val = (char *)payload },
	};
}

START_TEST(test_multichunk_canonical_request_and_guard)
{
	uint8_t payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint32_t ids[3] = { 100, 101, 102 };
	CHUNK_WRITE4args args = write_args(payload, sizeof(payload), ids, 3);
	struct ps_v4_request_checksum entries[3] = { 0 }, unchecked[3] = { 0 };
	struct ps_v4_request_checksum guarded[3] = { 0 };
	size_t count = 99;

	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
		CHECKSUM_ALG_CRC32, entries, 3, &count), 0);
	ck_assert_uint_eq(count, 3);
	for (uint32_t i = 0; i < 3; i++) {
		chunk_owner4 owner = {
			.co_cohort_id = args.cwa_cohort_id,
			.co_client_id = args.cwa_client_id,
			.co_id = ids[i],
		};
		uint8_t canonical[128], expected[4];
		size_t canonical_len = 0;
		uint32_t len = i == 2 ? 1 : 3;
		uLong crc;

		ck_assert_int_eq(chunk_checksum_request_input(
			CHECKSUM_ALG_CRC32, &args.cwa_guard, &owner,
			args.cwa_payload_id, payload + i * 3, len,
			canonical, sizeof(canonical), &canonical_len), 0);
		crc = crc32(0L, Z_NULL, 0);
		crc = crc32(crc, canonical, canonical_len);
		expected[0] = crc >> 24;
		expected[1] = crc >> 16;
		expected[2] = crc >> 8;
		expected[3] = crc;
		ck_assert_uint_eq(entries[i].value_len, 4);
		ck_assert_mem_eq(entries[i].value, expected, sizeof(expected));
	}
	memcpy(unchecked, entries, sizeof(entries));
	args.cwa_guard.cwg_check = TRUE;
	args.cwa_guard.write_chunk_guard4_u.cwg_guard =
		(chunk_guard4) { .cg_gen_id = 27, .cg_client_id = 9 };
	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
		CHECKSUM_ALG_CRC32, entries, 3, &count), 0);
	ck_assert_int_ne(memcmp(entries[0].value, unchecked[0].value, 4), 0);
	ck_assert_int_ne(memcmp(entries[2].value, unchecked[2].value, 4), 0);
	memcpy(guarded, entries, sizeof(entries));
	ids[1] = 103;
	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
		CHECKSUM_ALG_CRC32, entries, 3, &count), 0);
	ck_assert_int_ne(memcmp(entries[1].value, guarded[1].value, 4), 0);
	ck_assert_mem_eq(&entries[0], &guarded[0], sizeof(entries[0]));
	ck_assert_mem_eq(&entries[2], &guarded[2], sizeof(entries[2]));
}
END_TEST

START_TEST(test_repair_uses_unchecked_request_form)
{
	uint8_t payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint32_t ids[3] = { 100, 101, 102 };
	CHUNK_WRITE4args write = write_args(payload, sizeof(payload), ids, 3);
	CHUNK_WRITE_REPAIR4args repair = {
		.cwra_cohort_id = write.cwa_cohort_id,
		.cwra_client_id = write.cwa_client_id,
		.cwra_co_ids = { .cwra_co_ids_len = 3, .cwra_co_ids_val = ids },
		.cwra_payload_id = write.cwa_payload_id,
		.cwra_chunk_size = write.cwa_chunk_size,
		.cwra_chunks = { .cwra_chunks_len = sizeof(payload),
			.cwra_chunks_val = (char *)payload },
	};
	struct ps_v4_request_checksum from_write[3], from_repair[3];
	size_t write_count = 99, repair_count = 99;

	ck_assert_int_eq(ps_v4_request_checksums_write(&write,
		CHECKSUM_ALG_SHA256, from_write, 3, &write_count), 0);
	ck_assert_int_eq(ps_v4_request_checksums_repair(&repair,
		CHECKSUM_ALG_SHA256, from_repair, 3, &repair_count), 0);
	ck_assert_uint_eq(write_count, 3);
	ck_assert_uint_eq(repair_count, 3);
	ck_assert_mem_eq(from_write, from_repair, sizeof(from_write));
}
END_TEST

START_TEST(test_refusal_keeps_all_outputs)
{
	uint8_t payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint32_t ids[3] = { 100, 101, 102 };
	CHUNK_WRITE4args args = write_args(payload, sizeof(payload), ids, 3);
	struct ps_v4_request_checksum entries[3], before[3];
	size_t count = 77;

	memset(entries, 0xa5, sizeof(entries));
	memcpy(before, entries, sizeof(entries));
#define REFUSE(error) do { \
	ck_assert_int_eq(ps_v4_request_checksums_write(&args, \
		CHECKSUM_ALG_CRC32, entries, 3, &count), (error)); \
	ck_assert_uint_eq(count, 77); \
	ck_assert_mem_eq(entries, before, sizeof(entries)); \
} while (0)
	args.cwa_co_ids.cwa_co_ids_len = 2;
	REFUSE(-EINVAL);
	args.cwa_co_ids.cwa_co_ids_len = 3;
	ids[1] = ids[0];
	REFUSE(-EINVAL);
	ids[1] = 101;
	args.cwa_client_id = 0;
	REFUSE(-EINVAL);
	args.cwa_client_id = 9;
	args.cwa_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	REFUSE(-EINVAL);
	args.cwa_chunk_size = 3;
	args.cwa_guard.cwg_check = 2;
	REFUSE(-EINVAL);
	args.cwa_guard.cwg_check = FALSE;
	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
		CHECKSUM_ALG_CRC32, entries, 2, &count), -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(entries, before, sizeof(entries));
#undef REFUSE

	/* Fletcher4 accepts the first four bytes but refuses a final partial
	 * word. Even that late failure must not publish the first digest. */
	args.cwa_chunk_size = 4;
	args.cwa_chunks.cwa_chunks_len = 6;
	args.cwa_co_ids.cwa_co_ids_len = 2;
	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
		CHECKSUM_ALG_FLETCHER4, entries, 3, &count), -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_int_eq(ps_v4_request_checksums_write(&args, 99,
		entries, 3, &count), -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(entries, before, sizeof(entries));
}
END_TEST

START_TEST(test_empty_request)
{
	CHUNK_WRITE4args args = write_args(NULL, 0, NULL, 0);
	struct ps_v4_request_checksum entry, before;
	size_t count = 77;

	memset(&entry, 0xa5, sizeof(entry));
	before = entry;
	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
		CHECKSUM_ALG_NONE, &entry, 1, &count), 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_mem_eq(&entry, &before, sizeof(entry));
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("PS V4 request checksums");
	TCase *tc = tcase_create("offline");
	SRunner *runner;
	int failed;

	tcase_add_test(tc, test_multichunk_canonical_request_and_guard);
	tcase_add_test(tc, test_repair_uses_unchecked_request_form);
	tcase_add_test(tc, test_refusal_keeps_all_outputs);
	tcase_add_test(tc, test_empty_request);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
