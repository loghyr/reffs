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

#include "nfs4/chunk_checksum.h"
#include "chunk_v4_read.h"

static void checksum(read_chunk4 *entry)
{
	uint8_t value[64];
	uint32_t length = 0;

	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &entry->cr_guard,
				 &entry->cr_owner, entry->cr_payload_id,
				 (const uint8_t *)entry->cr_chunk.cr_chunk_val,
				 entry->cr_effective_len, value, &length),
			 0);
	ck_assert_int_eq(chunk_checksum_pack(&entry->cr_checksum,
					     CHECKSUM_ALG_CRC32, value, length),
			 0);
}

static CHUNK_READ4res response(read_chunk4 *entries, uint32_t count, bool_t eof)
{
	CHUNK_READ4res result = { .crr_status = NFS4_OK };

	result.CHUNK_READ4res_u.crr_resok4.crr_eof = eof;
	result.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len = count;
	result.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_val = entries;
	return result;
}

START_TEST(test_short_prefix_hole_and_eof)
{
	uint8_t first[3] = { 1, 2, 3 }, zeros[3] = { 0 }, final[1] = { 7 };
	read_chunk4 entries[3] = {
		{ .cr_status = NFS4_OK,
		  .cr_effective_len = 3,
		  .cr_owner = { .co_cohort_id = 17,
				.co_client_id = 9,
				.co_id = 41 },
		  .cr_guard = { .cg_gen_id = 7, .cg_client_id = 9 },
		  .cr_payload_id = 11,
		  .cr_locked = CHUNK_STATE_FLAGS_LOCKED,
		  .cr_chunk = { .cr_chunk_len = 3,
				.cr_chunk_val = (char *)first } },
		{ .cr_status = NFS4ERR_NOENT,
		  .cr_effective_len = 3,
		  .cr_chunk = { .cr_chunk_len = 3,
				.cr_chunk_val = (char *)zeros } },
		{ .cr_status = NFS4_OK,
		  .cr_effective_len = 1,
		  .cr_owner = { .co_cohort_id = 17,
				.co_client_id = 9,
				.co_id = 43 },
		  .cr_guard = { .cg_gen_id = 9, .cg_client_id = 9 },
		  .cr_chunk = { .cr_chunk_len = 1,
				.cr_chunk_val = (char *) final } },
	};
	CHUNK_READ4res wire = response(entries, 2, FALSE);
	uint32_t expected[3] = { 3, 3, 1 };
	uint8_t output[7] = { 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0xa5 };
	chunk_owner4 owners[3] = { 0 };
	chunk_guard4 guards[3] = { 0 };
	struct ps_v4_read_prefix result = { .returned = 99,
					    .payload_bytes = 99,
					    .eof = true };

	checksum(&entries[0]);
	checksum(&entries[1]);
	checksum(&entries[2]);
	ck_assert_int_eq(ps_v4_read_prefix_materialize(
				 &wire, 3, 3, expected, CHECKSUM_ALG_CRC32,
				 output, sizeof(output), owners, 3, guards, 3,
				 &result),
			 0);
	ck_assert_uint_eq(result.returned, 2);
	ck_assert_uint_eq(result.payload_bytes, 6);
	ck_assert(!result.eof);
	ck_assert_mem_eq(output, first, 3);
	ck_assert_mem_eq(output + 3, zeros, 3);
	ck_assert_uint_eq(output[6], 0xa5);
	ck_assert_uint_eq(owners[0].co_id, 41);
	ck_assert_uint_eq(owners[1].co_id, 0);
	ck_assert_uint_eq(guards[0].cg_gen_id, 7);
	ck_assert_uint_eq(guards[1].cg_gen_id, 0);

	wire.CHUNK_READ4res_u.crr_resok4.crr_eof = TRUE;
	ck_assert_int_eq(ps_v4_read_prefix_materialize(
				 &wire, 3, 3, expected, CHECKSUM_ALG_CRC32,
				 output, sizeof(output), owners, 3, guards, 3,
				 &result),
			 0);
	ck_assert(result.eof);
	wire.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len = 3;
	ck_assert_int_eq(ps_v4_read_prefix_materialize(
				 &wire, 3, 3, expected, CHECKSUM_ALG_CRC32,
				 output, sizeof(output), owners, 3, guards, 3,
				 &result),
			 0);
	ck_assert_uint_eq(result.returned, 3);
	ck_assert_uint_eq(result.payload_bytes, 7);
	ck_assert(result.eof);
	ck_assert_uint_eq(output[6], final[0]);
	wire.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len = 0;
	wire.CHUNK_READ4res_u.crr_resok4.crr_eof = FALSE;
	output[0] = 0xa5;
	ck_assert_int_eq(ps_v4_read_prefix_materialize(
				 &wire, 3, 3, expected, CHECKSUM_ALG_CRC32,
				 output, sizeof(output), owners, 3, guards, 3,
				 &result),
			 0);
	ck_assert_uint_eq(result.returned, 0);
	ck_assert_uint_eq(result.payload_bytes, 0);
	ck_assert(!result.eof);
	ck_assert_uint_eq(output[0], 0xa5);

	free(entries[0].cr_checksum.cs_value.cs_value_val);
	free(entries[1].cr_checksum.cs_value.cs_value_val);
	free(entries[2].cr_checksum.cs_value.cs_value_val);
}
END_TEST

START_TEST(test_later_refusal_preserves_all_outputs)
{
	uint8_t first[3] = { 1, 2, 3 }, second[3] = { 4, 5, 6 };
	read_chunk4 entries[2] = {
		{ .cr_status = NFS4_OK,
		  .cr_effective_len = 3,
		  .cr_owner = { .co_cohort_id = 17,
				.co_client_id = 9,
				.co_id = 41 },
		  .cr_guard = { .cg_gen_id = 7, .cg_client_id = 9 },
		  .cr_chunk = { .cr_chunk_len = 3,
				.cr_chunk_val = (char *)first } },
		{ .cr_status = NFS4_OK,
		  .cr_effective_len = 3,
		  .cr_owner = { .co_cohort_id = 17,
				.co_client_id = 9,
				.co_id = 42 },
		  .cr_guard = { .cg_gen_id = 8, .cg_client_id = 9 },
		  .cr_chunk = { .cr_chunk_len = 3,
				.cr_chunk_val = (char *)second } },
	};
	CHUNK_READ4res wire = response(entries, 2, FALSE);
	uint32_t expected[2] = { 3, 3 };
	uint8_t output[6], before[6];
	chunk_owner4 owners[2], owner_before[2];
	chunk_guard4 guards[2], guard_before[2];
	struct ps_v4_read_prefix result = { .returned = 99,
					    .payload_bytes = 99,
					    .eof = true },
				 saved = result;

	checksum(&entries[0]);
	checksum(&entries[1]);
	memset(output, 0xa5, sizeof(output));
	memset(owners, 0xa5, sizeof(owners));
	memset(guards, 0xa5, sizeof(guards));
	memcpy(before, output, sizeof(output));
	memcpy(owner_before, owners, sizeof(owners));
	memcpy(guard_before, guards, sizeof(guards));
#define REFUSE(error)                                                          \
	do {                                                                   \
		ck_assert_int_eq(ps_v4_read_prefix_materialize(                \
					 &wire, 2, 3, expected,                \
					 CHECKSUM_ALG_CRC32, output,           \
					 sizeof(output), owners, 2, guards, 2, \
					 &result),                             \
				 (error));                                     \
		ck_assert_mem_eq(output, before, sizeof(output));              \
		ck_assert_mem_eq(owners, owner_before, sizeof(owners));        \
		ck_assert_mem_eq(guards, guard_before, sizeof(guards));        \
		ck_assert_mem_eq(&result, &saved, sizeof(result));             \
	} while (0)
	second[0]++;
	REFUSE(-EBADMSG);
	second[0]--;
	entries[1].cr_status = NFS4ERR_PAYLOAD_NOT_ATOMIC;
	REFUSE(-EREMOTEIO);
	entries[1].cr_status = NFS4_OK;
	entries[1].cr_effective_len = 2;
	REFUSE(-EINVAL);
	entries[1].cr_effective_len = 3;
	wire.CHUNK_READ4res_u.crr_resok4.crr_eof = 2;
	REFUSE(-EINVAL);
	wire.CHUNK_READ4res_u.crr_resok4.crr_eof = FALSE;
	wire.crr_status = NFS4ERR_REP_TOO_BIG;
	REFUSE(-EREMOTEIO);
	wire.crr_status = NFS4_OK;
	ck_assert_int_eq(ps_v4_read_prefix_materialize(
				 &wire, 2, 3, expected, CHECKSUM_ALG_CRC32,
				 output, 5, owners, 2, guards, 2, &result),
			 -ENOSPC);
	ck_assert_mem_eq(output, before, sizeof(output));
	ck_assert_mem_eq(&result, &saved, sizeof(result));
#undef REFUSE

	free(entries[0].cr_checksum.cs_value.cs_value_val);
	free(entries[1].cr_checksum.cs_value.cs_value_val);
}
END_TEST

START_TEST(test_aggregate_payload_ceiling_preserves_outputs)
{
	const uint32_t length = CHUNK_MAX_PAYLOAD_BYTES / 2 + 1;
	uint8_t *first = calloc(length, 1);
	uint8_t *second = calloc(length, 1);
	uint8_t *output = malloc((size_t)length * 2);
	read_chunk4 entries[2] = { 0 };
	CHUNK_READ4res wire;
	uint32_t expected[2] = { length, length };
	struct ps_v4_read_prefix result = {
		.returned = 99, .payload_bytes = 99, .eof = true,
	}, before = result;

	ck_assert_ptr_nonnull(first);
	ck_assert_ptr_nonnull(second);
	ck_assert_ptr_nonnull(output);
	first[0] = 1;
	second[0] = 2;
	for (uint32_t i = 0; i < 2; i++) {
		entries[i].cr_status = NFS4_OK;
		entries[i].cr_effective_len = length;
		entries[i].cr_owner = (chunk_owner4){
			.co_cohort_id = 17,
			.co_client_id = 9,
			.co_id = 41 + i,
		};
		entries[i].cr_guard = (chunk_guard4){
			.cg_gen_id = 7 + i,
			.cg_client_id = 9,
		};
		entries[i].cr_chunk.cr_chunk_len = length;
		entries[i].cr_chunk.cr_chunk_val = (char *)(i ? second : first);
		checksum(&entries[i]);
	}
	wire = response(entries, 2, FALSE);
	memset(output, 0xa5, (size_t)length * 2);
	ck_assert_int_eq(ps_v4_read_prefix_materialize(
				 &wire, 2, length, expected, CHECKSUM_ALG_CRC32,
				 output, (size_t)length * 2, NULL, 0, NULL, 0,
				 &result),
			 -EMSGSIZE);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	ck_assert_uint_eq(output[0], 0xa5);
	ck_assert_uint_eq(output[length], 0xa5);
	ck_assert_uint_eq(output[(size_t)length * 2 - 1], 0xa5);
	for (uint32_t i = 0; i < 2; i++)
		free(entries[i].cr_checksum.cs_value.cs_value_val);
	free(output);
	free(second);
	free(first);
}
END_TEST

START_TEST(test_verified_prefix_continuation)
{
	struct ps_v4_read_prefix prefix = {
		.returned = 2,
		.payload_bytes = 6,
		.eof = false,
	};
	struct ps_v4_read_next next = { .action = PS_V4_READ_WAIT,
					.offset = 99,
					.remaining = 99 },
			       before;

	ck_assert_int_eq(ps_v4_read_next_plan(40, 3, &prefix, &next), 0);
	ck_assert_int_eq(next.action, PS_V4_READ_CONTINUE);
	ck_assert_uint_eq(next.offset, 42);
	ck_assert_uint_eq(next.remaining, 1);
	prefix.returned = 0;
	ck_assert_int_eq(ps_v4_read_next_plan(40, 3, &prefix, &next), 0);
	ck_assert_int_eq(next.action, PS_V4_READ_WAIT);
	ck_assert_uint_eq(next.offset, 40);
	ck_assert_uint_eq(next.remaining, 3);
	prefix.eof = true;
	ck_assert_int_eq(ps_v4_read_next_plan(40, 3, &prefix, &next), 0);
	ck_assert_int_eq(next.action, PS_V4_READ_DONE);
	ck_assert_uint_eq(next.remaining, 0);
	prefix.eof = false;
	prefix.returned = 3;
	ck_assert_int_eq(ps_v4_read_next_plan(40, 3, &prefix, &next), 0);
	ck_assert_int_eq(next.action, PS_V4_READ_DONE);
	prefix.returned = 0;
	ck_assert_int_eq(ps_v4_read_next_plan(UINT64_MAX, 0, &prefix, &next),
			 0);
	ck_assert_int_eq(next.action, PS_V4_READ_DONE);

	before = next;
	prefix.returned = 4;
	ck_assert_int_eq(ps_v4_read_next_plan(40, 3, &prefix, &next), -EINVAL);
	ck_assert_mem_eq(&next, &before, sizeof(next));
	prefix.returned = 1;
	ck_assert_int_eq(ps_v4_read_next_plan(UINT64_MAX - 1, 3, &prefix,
					      &next),
			 -EINVAL);
	ck_assert_mem_eq(&next, &before, sizeof(next));
	ck_assert_int_eq(ps_v4_read_next_plan(0, CHUNK_MAX_CHUNKS_PER_OP + 1,
					      &prefix, &next),
			 -EINVAL);
	ck_assert_mem_eq(&next, &before, sizeof(next));
	ck_assert_int_eq(ps_v4_read_next_plan(40, 3, NULL, &next), -EINVAL);
	ck_assert_mem_eq(&next, &before, sizeof(next));
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("PS V4 read prefix");
	TCase *tc = tcase_create("offline");
	SRunner *runner;
	int failed;

	tcase_add_test(tc, test_short_prefix_hole_and_eof);
	tcase_add_test(tc, test_later_refusal_preserves_all_outputs);
	tcase_add_test(tc, test_aggregate_payload_ceiling_preserves_outputs);
	tcase_add_test(tc, test_verified_prefix_continuation);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
