/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <check.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "chunk_result.h"

static CHUNK_WRITE4resok make_reply(nfsstat4 status[3], bool_t active[3],
				    chunk_owner4 owners[3])
{
	CHUNK_WRITE4resok ok = { 0 };
	for (uint32_t i = 0; i < 3; i++) {
		owners[i].co_cohort_id = 21;
		owners[i].co_client_id = 17;
		owners[i].co_id = 100 + i;
	}
	ok.cwr_block_status.cwr_block_status_len = 3;
	ok.cwr_block_status.cwr_block_status_val = status;
	ok.cwr_block_activated.cwr_block_activated_len = 3;
	ok.cwr_block_activated.cwr_block_activated_val = active;
	ok.cwr_owners.cwr_owners_len = 3;
	ok.cwr_owners.cwr_owners_val = owners;
	return ok;
}

static int plan(const CHUNK_WRITE4resok *ok, bool allow_activation,
		uint32_t *indices, uint32_t capacity, uint32_t *count)
{
	return ps_chunk_write_result_plan(ok, 3, 21, 17, 100, allow_activation,
					  indices, capacity, count);
}

static void check_refusal(const CHUNK_WRITE4resok *ok, bool allow_activation,
			  uint32_t capacity, int expected_error)
{
	uint32_t indices[3] = { 99, 99, 99 };
	uint32_t count = 88;
	ck_assert_int_eq(plan(ok, allow_activation, indices, capacity, &count),
			 expected_error);
	ck_assert_uint_eq(count, 88);
	for (uint32_t i = 0; i < 3; i++)
		ck_assert_uint_eq(indices[i], 99);
}

START_TEST(test_full_mixed_and_zero_success)
{
	nfsstat4 status[3] = { NFS4_OK, NFS4_OK, NFS4_OK };
	bool_t active[3] = { FALSE, FALSE, FALSE };
	chunk_owner4 owners[3] = { 0 };
	CHUNK_WRITE4resok ok = make_reply(status, active, owners);
	uint32_t indices[3] = { 99, 99, 99 };
	uint32_t count = 88;

	ok.cwr_count = 3;
	ck_assert_int_eq(plan(&ok, false, indices, 3, &count), 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_uint_eq(indices[0], 0);
	ck_assert_uint_eq(indices[1], 1);
	ck_assert_uint_eq(indices[2], 2);

	status[1] = NFS4ERR_CHUNK_GUARDED;
	ok.cwr_count = 2;
	count = 88;
	memset(indices, 0x63, sizeof(indices));
	ck_assert_int_eq(plan(&ok, false, indices, 3, &count), 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(indices[0], 0);
	ck_assert_uint_eq(indices[1], 2);
	ck_assert_uint_eq(indices[2], 0x63636363);

	status[0] = NFS4ERR_IO;
	status[2] = NFS4ERR_CHUNK_LOCKED;
	ok.cwr_count = 0;
	count = 88;
	indices[0] = 99;
	ck_assert_int_eq(plan(&ok, false, indices, 0, &count), 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(indices[0], 99);
}
END_TEST

START_TEST(test_malformed_reply_does_not_publish)
{
	nfsstat4 status[3] = { NFS4_OK, NFS4ERR_IO, NFS4_OK };
	bool_t active[3] = { FALSE, FALSE, FALSE };
	chunk_owner4 owners[3] = { 0 };
	CHUNK_WRITE4resok ok = make_reply(status, active, owners);
	ok.cwr_count = 2;

	ok.cwr_owners.cwr_owners_len = 2;
	check_refusal(&ok, false, 3, -EINVAL);
	ok.cwr_owners.cwr_owners_len = 3;
	ok.cwr_block_status.cwr_block_status_len = 2;
	check_refusal(&ok, false, 3, -EINVAL);
	ok.cwr_block_status.cwr_block_status_len = 3;
	ok.cwr_block_activated.cwr_block_activated_len = 2;
	check_refusal(&ok, false, 3, -EINVAL);
	ok.cwr_block_activated.cwr_block_activated_len = 3;
	ok.cwr_block_activated.cwr_block_activated_val = NULL;
	check_refusal(&ok, false, 3, -EINVAL);
	ok.cwr_block_activated.cwr_block_activated_val = active;
	ok.cwr_count = 3;
	check_refusal(&ok, false, 3, -EINVAL);
	ok.cwr_count = 2;
	owners[2].co_id = 400;
	check_refusal(&ok, false, 3, -EINVAL);
	owners[2].co_id = 102;
	owners[2].co_client_id = 400;
	check_refusal(&ok, false, 3, -EINVAL);
	owners[2].co_client_id = 17;
	owners[2].co_cohort_id = 400;
	check_refusal(&ok, false, 3, -EINVAL);
	owners[2].co_cohort_id = 21;
	active[1] = TRUE;
	check_refusal(&ok, true, 3, -EINVAL);
	active[1] = FALSE;
	active[2] = TRUE;
	check_refusal(&ok, false, 3, -EINVAL);
	active[2] = 2;
	check_refusal(&ok, true, 3, -EINVAL);
	active[2] = FALSE;
	check_refusal(&ok, false, 1, -ENOSPC);
	uint32_t count = 88;
	ck_assert_int_eq(ps_chunk_write_result_plan(&ok, 3, 21, 17,
						    UINT32_MAX - 1, false, NULL,
						    0, &count),
			 -EINVAL);
	ck_assert_uint_eq(count, 88);
}
END_TEST

START_TEST(test_activated_success_and_empty_result)
{
	nfsstat4 status[3] = { NFS4_OK, NFS4ERR_IO, NFS4_OK };
	bool_t active[3] = { FALSE, FALSE, TRUE };
	chunk_owner4 owners[3] = { 0 };
	CHUNK_WRITE4resok ok = make_reply(status, active, owners);
	uint32_t indices[3] = { 99, 99, 99 };
	uint32_t count = 88;
	ok.cwr_count = 2;
	ck_assert_int_eq(plan(&ok, true, indices, 3, &count), 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(indices[0], 0);
	ck_assert_uint_eq(indices[1], 2);

	CHUNK_WRITE4resok empty = { 0 };
	count = 88;
	ck_assert_int_eq(ps_chunk_write_result_plan(&empty, 0, 21, 17,
						    UINT32_MAX, false, NULL, 0,
						    &count),
			 0);
	ck_assert_uint_eq(count, 0);
}
END_TEST

static Suite *result_suite(void)
{
	Suite *s = suite_create("CHUNK_WRITE result plan");
	TCase *tc = tcase_create("contract");
	tcase_add_test(tc, test_full_mixed_and_zero_success);
	tcase_add_test(tc, test_malformed_reply_does_not_publish);
	tcase_add_test(tc, test_activated_success_and_empty_result);
	suite_add_tcase(s, tc);
	return s;
}

int main(void)
{
	Suite *s = result_suite();
	SRunner *sr = srunner_create(s);
	srunner_run_all(sr, CK_NORMAL);
	int failed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return failed ? 1 : 0;
}
