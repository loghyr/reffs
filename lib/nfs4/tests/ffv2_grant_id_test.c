/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <check.h>

#include "nfs4/ffv2_grant_id.h"

static stateid4 layout(void)
{
	stateid4 id = { .seqid = 1 };
	memset(id.other, 0x47, sizeof(id.other));
	return id;
}

static uint64_t serial(const stateid4 *id)
{
	uint64_t value = 0;
	for (unsigned i = 4; i < sizeof(id->other); i++)
		value = (value << 8) | (uint8_t)id->other[i];
	return value;
}

START_TEST(test_distinct_monotonic_and_nonspecial)
{
	stateid4 control = layout();
	stateid4 current = { 0 }, prior = { 0 };
	for (unsigned i = 0; i < 4096; i++) {
		ck_assert_int_eq(ffv2_grant_stateid_next(&control, &current),
				 0);
		ck_assert_uint_eq(current.seqid, 0);
		ck_assert_int_ne(memcmp(current.other, control.other,
					sizeof(current.other)),
				 0);
		if (i) {
			ck_assert_int_eq(memcmp(current.other, prior.other, 4),
					 0);
			ck_assert_uint_eq(serial(&current), serial(&prior) + 1);
		}
		prior = current;
	}
}
END_TEST

START_TEST(test_control_collision_is_skipped)
{
	stateid4 control = layout(), first = { 0 }, next = { 0 };
	ck_assert_int_eq(ffv2_grant_stateid_next(&control, &first), 0);
	memcpy(control.other, first.other, 4);
	uint64_t skip = serial(&first) + 1;
	for (unsigned i = 0; i < 8; i++)
		control.other[4 + i] = (char)(skip >> (56 - 8 * i));
	ck_assert_int_eq(ffv2_grant_stateid_next(&control, &next), 0);
	ck_assert_uint_eq(serial(&next), skip + 1);
	ck_assert_int_ne(memcmp(next.other, control.other, sizeof(next.other)),
			 0);
}
END_TEST

START_TEST(test_invalid_control_leaves_output_untouched)
{
	stateid4 control = { 0 }, out;
	memset(&out, 0xa5, sizeof(out));
	stateid4 unchanged = out;
	ck_assert_int_eq(ffv2_grant_stateid_next(&control, &out), -EINVAL);
	ck_assert_int_eq(memcmp(&out, &unchanged, sizeof(out)), 0);
	memset(control.other, 0xff, sizeof(control.other));
	ck_assert_int_eq(ffv2_grant_stateid_next(&control, &out), -EINVAL);
	ck_assert_int_eq(memcmp(&out, &unchanged, sizeof(out)), 0);
	ck_assert_int_eq(ffv2_grant_stateid_next(NULL, &out), -EINVAL);
	ck_assert_int_eq(memcmp(&out, &unchanged, sizeof(out)), 0);
	ck_assert_int_eq(ffv2_grant_stateid_next(&control, NULL), -EINVAL);
}
END_TEST

enum { THREADS = 8, PER_THREAD = 256 };
struct thread_result {
	stateid4 ids[PER_THREAD];
	int error;
};

static void *allocate_thread(void *arg)
{
	struct thread_result *r = arg;
	stateid4 control = layout();
	for (unsigned i = 0; i < PER_THREAD; i++) {
		r->error = ffv2_grant_stateid_next(&control, &r->ids[i]);
		if (r->error)
			break;
	}
	return NULL;
}

static int compare_ids(const void *a, const void *b)
{
	return memcmp(((const stateid4 *)a)->other,
		      ((const stateid4 *)b)->other, NFS4_OTHER_SIZE);
}

START_TEST(test_parallel_allocations_are_distinct)
{
	pthread_t threads[THREADS];
	struct thread_result *results = calloc(THREADS, sizeof(*results));
	stateid4 *ids = calloc(THREADS * PER_THREAD, sizeof(*ids));
	ck_assert_ptr_nonnull(results);
	ck_assert_ptr_nonnull(ids);
	for (unsigned i = 0; i < THREADS; i++)
		ck_assert_int_eq(pthread_create(&threads[i], NULL,
						allocate_thread, &results[i]),
				 0);
	for (unsigned i = 0; i < THREADS; i++) {
		ck_assert_int_eq(pthread_join(threads[i], NULL), 0);
		ck_assert_int_eq(results[i].error, 0);
		memcpy(ids + i * PER_THREAD, results[i].ids,
		       sizeof(results[i].ids));
	}
	qsort(ids, THREADS * PER_THREAD, sizeof(*ids), compare_ids);
	for (unsigned i = 1; i < THREADS * PER_THREAD; i++)
		ck_assert_int_ne(compare_ids(&ids[i - 1], &ids[i]), 0);
	free(ids);
	free(results);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("ffv2_grant_id");
	TCase *tc = tcase_create("process lifetime");
	tcase_add_test(tc, test_distinct_monotonic_and_nonspecial);
	tcase_add_test(tc, test_control_collision_is_skipped);
	tcase_add_test(tc, test_invalid_control_leaves_output_untouched);
	tcase_add_test(tc, test_parallel_allocations_are_distinct);
	suite_add_tcase(suite, tc);
	SRunner *runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	int failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
