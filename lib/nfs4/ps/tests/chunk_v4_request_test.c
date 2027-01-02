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
#include "nfs4/v4_checksum_plan.h"
#include "chunk_v4_request.h"

static CHUNK_WRITE4args write_args(uint8_t *payload, uint32_t payload_len,
				   uint32_t *ids, uint32_t count)
{
	return (CHUNK_WRITE4args){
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

	ck_assert_int_eq(ps_v4_request_checksums_write(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 0);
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
					 CHECKSUM_ALG_CRC32, &args.cwa_guard,
					 &owner, args.cwa_payload_id,
					 payload + i * 3, len, canonical,
					 sizeof(canonical), &canonical_len),
				 0);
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
		(chunk_guard4){ .cg_gen_id = 27, .cg_client_id = 9 };
	ck_assert_int_eq(ps_v4_request_checksums_write(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 0);
	ck_assert_int_ne(memcmp(entries[0].value, unchecked[0].value, 4), 0);
	ck_assert_int_ne(memcmp(entries[2].value, unchecked[2].value, 4), 0);
	memcpy(guarded, entries, sizeof(entries));
	ids[1] = 103;
	ck_assert_int_eq(ps_v4_request_checksums_write(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 0);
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

	ck_assert_int_eq(
		ps_v4_request_checksums_write(&write, CHECKSUM_ALG_SHA256,
					      from_write, 3, &write_count),
		0);
	ck_assert_int_eq(
		ps_v4_request_checksums_repair(&repair, CHECKSUM_ALG_SHA256,
					       from_repair, 3, &repair_count),
		0);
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
#define REFUSE(error)                                                        \
	do {                                                                 \
		ck_assert_int_eq(ps_v4_request_checksums_write(              \
					 &args, CHECKSUM_ALG_CRC32, entries, \
					 3, &count),                         \
				 (error));                                   \
		ck_assert_uint_eq(count, 77);                                \
		ck_assert_mem_eq(entries, before, sizeof(entries));          \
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
	ck_assert_int_eq(ps_v4_request_checksums_write(
				 &args, CHECKSUM_ALG_CRC32, entries, 2, &count),
			 -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(entries, before, sizeof(entries));
#undef REFUSE

	/* Fletcher4 accepts the first four bytes but refuses a final partial
	 * word. Even that late failure must not publish the first digest. */
	args.cwa_chunk_size = 4;
	args.cwa_chunks.cwa_chunks_len = 6;
	args.cwa_co_ids.cwa_co_ids_len = 2;
	ck_assert_int_eq(ps_v4_request_checksums_write(&args,
						       CHECKSUM_ALG_FLETCHER4,
						       entries, 3, &count),
			 -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_int_eq(ps_v4_request_checksums_write(&args, 99, entries, 3,
						       &count),
			 -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(entries, before, sizeof(entries));
}
END_TEST

START_TEST(test_empty_request)
{
	CHUNK_WRITE4args args = write_args(NULL, 0, NULL, 0);
	struct ps_v4_request_checksum entry, before;
	struct reffs_v4_write_request_check checked, unchanged;
	size_t count = 77;

	memset(&entry, 0xa5, sizeof(entry));
	before = entry;
	ck_assert_int_eq(ps_v4_request_checksums_write(&args, CHECKSUM_ALG_NONE,
						       &entry, 1, &count),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_mem_eq(&entry, &before, sizeof(entry));
	args.cwa_offset = UINT64_MAX;
	memset(&checked, 0xa5, sizeof(checked));
	ck_assert_int_eq(reffs_v4_checksum_write_request_check(
				 &args, CHECKSUM_ALG_NONE, &checked),
			 0);
	ck_assert_uint_eq(checked.count, 0);
	ck_assert_ptr_eq(checked.args, &args);
	unchanged = checked;
	args.cwa_co_ids.cwa_co_ids_len = 1;
	ck_assert_int_eq(reffs_v4_checksum_write_request_check(
				 &args, CHECKSUM_ALG_NONE, &checked),
			 -EINVAL);
	ck_assert_mem_eq(&checked, &unchanged, sizeof(checked));
}
END_TEST

START_TEST(test_ps_request_to_retained_generation_and_read)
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
	struct ps_v4_request_checksum request[3], repaired[3];
	checksum4 wire[3] = { 0 };
	chunk_guard4 accepted[3] = {
		{ .cg_gen_id = 21, .cg_client_id = 9 },
		{ .cg_gen_id = 22, .cg_client_id = 9 },
		{ .cg_gen_id = 23, .cg_client_id = 9 },
	};
	chunk_guard4 current = { .cg_gen_id = 31, .cg_client_id = 9 };
	struct reffs_v4_checksum_entry planned[3];
	struct reffs_v4_retained_generation record = { 0 }, decoded = { 0 };
	struct reffs_v4_write_request_check checked, untouched;
	struct reffs_v4_read_entry_plan response = { 0 };
	uint8_t encoded[256];
	size_t count = 0, successes = 0, encoded_len = 0;

	ck_assert_int_eq(ps_v4_request_checksums_write(&write,
						       CHECKSUM_ALG_CRC32,
						       request, 3, &count),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_int_eq(ps_v4_request_checksums_repair(&repair,
							CHECKSUM_ALG_CRC32,
							repaired, 3, &count),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_mem_eq(request, repaired, sizeof(request));
	for (uint32_t i = 0; i < 3; i++)
		ck_assert_int_eq(chunk_checksum_pack(&wire[i],
						     CHECKSUM_ALG_CRC32,
						     request[i].value,
						     request[i].value_len),
				 0);
	write.cwa_checksums.cwa_checksums_len = 3;
	write.cwa_checksums.cwa_checksums_val = wire;
	repair.cwra_checksums.cwra_checksums_len = 3;
	repair.cwra_checksums.cwra_checksums_val = wire;

	ck_assert_int_eq(reffs_v4_checksum_plan_write(
				 &write, accepted, 3, CHECKSUM_ALG_CRC32,
				 planned, 3, &count, &successes),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_uint_eq(successes, 3);
	for (uint32_t i = 0; i < 3; i++) {
		ck_assert_int_eq(planned[i].status, NFS4_OK);
		ck_assert_uint_eq(planned[i].effective_len, i == 2 ? 1 : 3);
		ck_assert_uint_eq(planned[i].assigned_guard.cg_gen_id, 21 + i);
		ck_assert_int_ne(memcmp(planned[i].stored_checksum,
					request[i].value, 4),
				 0);
	}
	ck_assert_int_eq(reffs_v4_checksum_plan_repair(
				 &repair, accepted, 3, CHECKSUM_ALG_CRC32,
				 planned, 3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 3);

	ids[1] = 103;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(
				 &write, accepted, 3, CHECKSUM_ALG_CRC32,
				 planned, 3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 2);
	ck_assert_int_eq(planned[1].status, NFS4ERR_IO);
	ids[1] = 101;
	payload[4] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(
				 &write, accepted, 3, CHECKSUM_ALG_CRC32,
				 planned, 3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 2);
	ck_assert_int_eq(planned[1].status, NFS4ERR_IO);
	payload[4] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(
				 &write, accepted, 3, CHECKSUM_ALG_CRC32,
				 planned, 3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 3);

	for (uint32_t i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.super_id[i] = i + 17;
		record.file_id[i] = i + 33;
		record.generation_id[i] = i + 49;
	}
	record.inode_no = 17;
	record.index = 1;
	record.guard_gen = planned[1].assigned_guard.cg_gen_id;
	record.guard_client = planned[1].assigned_guard.cg_client_id;
	record.owner_cohort = planned[1].owner.co_cohort_id;
	record.owner_client = planned[1].owner.co_client_id;
	record.owner_id = planned[1].owner.co_id;
	record.payload_id = write.cwa_payload_id;
	record.algorithm = CHECKSUM_ALG_CRC32;
	record.checksum_len = planned[1].stored_checksum_len;
	memcpy(record.checksum, planned[1].stored_checksum,
	       record.checksum_len);
	record.payload = payload + 3;
	record.payload_len = planned[1].effective_len;
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&record, encoded,
							     sizeof(encoded),
							     &encoded_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_decode(
				 encoded, encoded_len, &decoded),
			 0);
	ck_assert_uint_eq(decoded.owner_id, ids[1]);
	ck_assert_mem_eq(decoded.payload, payload + 3, 3);
	memset(&checked, 0xa5, sizeof(checked));
	untouched = checked;
	ids[0] = ids[2];
	ck_assert_int_eq(reffs_v4_checksum_write_request_check(
				 &write, CHECKSUM_ALG_CRC32, &checked),
			 -EINVAL);
	ck_assert_mem_eq(&checked, &untouched, sizeof(checked));
	ids[0] = 100;
	wire[0].cs_algorithm = CHECKSUM_ALG_SHA256;
	ck_assert_int_eq(reffs_v4_checksum_write_request_check(
				 &write, CHECKSUM_ALG_CRC32, &checked),
			 -EINVAL);
	ck_assert_mem_eq(&checked, &untouched, sizeof(checked));
	wire[0].cs_algorithm = CHECKSUM_ALG_CRC32;
	ck_assert_int_eq(reffs_v4_checksum_write_request_check(
				 &write, CHECKSUM_ALG_CRC32, &checked),
			 0);
	ck_assert_uint_eq(checked.count, 3);
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match_checked(
				 &checked, 1, &accepted[1], &decoded),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match_checked(
				 &checked, 0, &accepted[1], &decoded),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 0, &accepted[1], &decoded),
			 -EBADMSG);
	wire[1].cs_value.cs_value_val[0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	wire[1].cs_value.cs_value_val[0] ^= 1;
	payload[4] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	payload[4] ^= 1;
	decoded.payload_id++;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	decoded.payload_id--;
	decoded.owner_id++;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	decoded.owner_id--;
	decoded.guard_gen++;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	decoded.guard_gen--;
	decoded.index++;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	decoded.index--;
	decoded.payload_len--;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	decoded.payload_len++;
	decoded.checksum[0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	decoded.checksum[0] ^= 1;
	write.cwa_checksums.cwa_checksums_len = 0;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 0);
	payload[4] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EBADMSG);
	payload[4] ^= 1;
	write.cwa_checksums.cwa_checksums_len = 3;
	write.cwa_chunk_size = 2;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 -EINVAL);
	write.cwa_chunk_size = 3;
	ck_assert_int_eq(reffs_v4_checksum_write_generation_match(
				 &write, 1, &accepted[1], &decoded),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_generation(
				 &decoded, &current, CHECKSUM_ALG_CRC32,
				 &response),
			 0);
	ck_assert_int_ne(memcmp(response.response_checksum, decoded.checksum,
				decoded.checksum_len),
			 0);
	read_chunk4 read = {
		.cr_status = NFS4_OK,
		.cr_owner = response.owner,
		.cr_guard = response.current_guard,
		.cr_payload_id = response.payload_id,
		.cr_effective_len = response.effective_len,
		.cr_checksum = {
			.cs_algorithm = CHECKSUM_ALG_CRC32,
			.cs_value = { .cs_value_len = response.response_checksum_len,
				.cs_value_val = (char *)response.response_checksum },
		},
		.cr_chunk = { .cr_chunk_len = response.effective_len,
			.cr_chunk_val = (char *)response.payload },
	};
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 3), 0);
	read.cr_guard.cg_gen_id++;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 3), -EBADMSG);
	read.cr_guard.cg_gen_id--;
	read.cr_owner.co_id++;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 3), -EBADMSG);
	for (uint32_t i = 0; i < 3; i++)
		free(wire[i].cs_value.cs_value_val);
}
END_TEST

START_TEST(test_owned_wire_arrays_verify_decoded_entries)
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
	checksum4 *write_checksums = NULL, *repair_checksums = NULL;
	uint32_t write_count = 0, repair_count = 0;

	write.cwa_guard.cwg_check = TRUE;
	write.cwa_guard.write_chunk_guard4_u.cwg_guard =
		(chunk_guard4){ .cg_gen_id = 27, .cg_client_id = 9 };
	ck_assert_int_eq(ps_v4_request_checksums_wire_write(
				 &write, CHECKSUM_ALG_CRC32, &write_checksums,
				 &write_count),
			 0);
	ck_assert_uint_eq(write_count, 3);
	write.cwa_checksums.cwa_checksums_val = write_checksums;
	write.cwa_checksums.cwa_checksums_len = write_count;
	for (uint32_t i = 0; i < write_count; i++) {
		ck_assert_int_eq(write_checksums[i].cs_algorithm,
				 CHECKSUM_ALG_CRC32);
		ck_assert_uint_eq(write_checksums[i].cs_value.cs_value_len, 4);
		ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, i),
				 0);
	}
	ck_assert_int_eq(ps_v4_request_checksums_wire_repair(
				 &repair, CHECKSUM_ALG_CRC32, &repair_checksums,
				 &repair_count),
			 0);
	ck_assert_uint_eq(repair_count, 3);
	repair.cwra_checksums.cwra_checksums_val = repair_checksums;
	repair.cwra_checksums.cwra_checksums_len = repair_count;
	for (uint32_t i = 0; i < repair_count; i++) {
		ck_assert_int_eq(chunk_checksum_repair_entry_verify(&repair, i),
				 0);
		ck_assert_int_ne(
			memcmp(write_checksums[i].cs_value.cs_value_val,
			       repair_checksums[i].cs_value.cs_value_val, 4),
			0);
	}
	ps_v4_request_checksums_wire_free(&write_checksums, &write_count);
	ps_v4_request_checksums_wire_free(&repair_checksums, &repair_count);
	ck_assert_ptr_null(write_checksums);
	ck_assert_ptr_null(repair_checksums);
	ck_assert_uint_eq(write_count, 0);
	ck_assert_uint_eq(repair_count, 0);
}
END_TEST

START_TEST(test_owned_wire_refusal_and_empty)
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
	checksum4 marker = { 0 }, *result = &marker;
	uint32_t count = 0;

	ck_assert_int_eq(ps_v4_request_checksums_wire_write(
				 &write, CHECKSUM_ALG_CRC32, &result, &count),
			 -EINVAL);
	ck_assert_ptr_eq(result, &marker);
	ck_assert_uint_eq(count, 0);
	result = NULL;
	count = 7;
	ck_assert_int_eq(ps_v4_request_checksums_wire_write(
				 &write, CHECKSUM_ALG_CRC32, &result, &count),
			 -EINVAL);
	ck_assert_ptr_null(result);
	ck_assert_uint_eq(count, 7);
	count = 0;
	ids[1] = ids[0];
	ck_assert_int_eq(ps_v4_request_checksums_wire_write(
				 &write, CHECKSUM_ALG_CRC32, &result, &count),
			 -EINVAL);
	ck_assert_ptr_null(result);
	ck_assert_uint_eq(count, 0);
	ids[1] = 101;
	ck_assert_int_eq(ps_v4_request_checksums_wire_repair(&repair, 99,
							     &result, &count),
			 -EINVAL);
	ck_assert_ptr_null(result);
	ck_assert_uint_eq(count, 0);
	write.cwa_chunk_size = 4;
	write.cwa_chunks.cwa_chunks_len = 6;
	write.cwa_co_ids.cwa_co_ids_len = 2;
	ck_assert_int_eq(ps_v4_request_checksums_wire_write(
				 &write, CHECKSUM_ALG_FLETCHER4, &result,
				 &count),
			 -EINVAL);
	ck_assert_ptr_null(result);
	ck_assert_uint_eq(count, 0);
	write.cwa_chunks.cwa_chunks_len = 0;
	write.cwa_co_ids.cwa_co_ids_len = 0;
	write.cwa_co_ids.cwa_co_ids_val = NULL;
	write.cwa_chunks.cwa_chunks_val = NULL;
	ck_assert_int_eq(ps_v4_request_checksums_wire_write(
				 &write, CHECKSUM_ALG_NONE, &result, &count),
			 0);
	ck_assert_ptr_null(result);
	ck_assert_uint_eq(count, 0);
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
	tcase_add_test(tc, test_ps_request_to_retained_generation_and_read);
	tcase_add_test(tc, test_owned_wire_arrays_verify_decoded_entries);
	tcase_add_test(tc, test_owned_wire_refusal_and_empty);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
