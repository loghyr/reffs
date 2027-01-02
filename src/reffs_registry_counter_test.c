/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>
#include <rocksdb/c.h>

#include "reffs/sb_registry.h"
#include "reffs_registry_counter.h"

static char state_dir[] = "/tmp/reffs-counter-XXXXXX";
static const char *const family_names[] = { "default", "registry", "clients",
					    "incarnations" };

static int remove_fixture_entry(const char *path, const struct stat *st,
				int type, struct FTW *ftw)
{
	(void)st;
	(void)type;
	(void)ftw;
	return remove(path);
}

static void setup(void)
{
	ck_assert_ptr_nonnull(mkdtemp(state_dir));
}

static void teardown(void)
{
	ck_assert_int_eq(nftw(state_dir, remove_fixture_entry, 16,
			      FTW_DEPTH | FTW_PHYS),
			 0);
	strcpy(state_dir, "/tmp/reffs-counter-XXXXXX");
}

static void registry_path(char *path, size_t length)
{
	int n = snprintf(path, length, "%s/%s", state_dir, SB_REGISTRY_FILE);

	ck_assert(n > 0 && (size_t)n < length);
}

static void put_v1(uint32_t version, uint32_t next_id, bool include_entry,
		   bool trailing)
{
	char path[PATH_MAX];
	struct sb_registry_header hdr = {
		.srh_magic = SB_REGISTRY_MAGIC,
		.srh_version = version,
		.srh_count = include_entry ? 1 : 0,
		.srh_next_id = next_id,
	};
	struct sb_registry_entry entry = { .sre_id = 8 };

	registry_path(path, sizeof(path));
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	if (include_entry)
		ck_assert_int_eq(write(fd, &entry, sizeof(entry)),
				 sizeof(entry));
	if (trailing)
		ck_assert_int_eq(write(fd, "x", 1), 1);
	ck_assert_int_eq(close(fd), 0);
}

static void put_rocksdb_header(const void *bytes, size_t length)
{
	char path[PATH_MAX];
	rocksdb_options_t *options = rocksdb_options_create();
	rocksdb_writeoptions_t *write_options = rocksdb_writeoptions_create();
	rocksdb_column_family_handle_t *families[4] = { 0 };
	const rocksdb_options_t *family_options[4];
	char *error = NULL;
	int n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);

	ck_assert(n > 0 && (size_t)n < sizeof(path));
	rocksdb_options_set_create_if_missing(options, 1);
	rocksdb_options_set_create_missing_column_families(options, 1);
	rocksdb_writeoptions_set_sync(write_options, 1);
	for (size_t i = 0; i < 4; i++)
		family_options[i] = options;
	rocksdb_t *db =
		rocksdb_open_column_families(options, path, 4, family_names,
					     family_options, families, &error);
	ck_assert_ptr_null(error);
	ck_assert_ptr_nonnull(db);
	if (bytes) {
		static const char key[] = "sb_registry_header";

		rocksdb_put_cf(db, write_options, families[0], key,
			       sizeof(key) - 1, bytes, length, &error);
		ck_assert_ptr_null(error);
	}
	for (size_t i = 0; i < 4; i++)
		rocksdb_column_family_handle_destroy(families[i]);
	rocksdb_close(db);
	rocksdb_writeoptions_destroy(write_options);
	rocksdb_options_destroy(options);
}

static unsigned int count_directory_entries(const char *path)
{
	DIR *dir = opendir(path);
	struct dirent *entry;
	unsigned int count = 0;

	ck_assert_ptr_nonnull(dir);
	while ((entry = readdir(dir)) != NULL)
		if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
			count++;
	ck_assert_int_eq(closedir(dir), 0);
	return count;
}

START_TEST(test_absent_and_exact_v1)
{
	struct reffs_counter_view view;
	char path[PATH_MAX];
	struct stat before, after;

	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_ABSENT);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_ABSENT);
	put_v1(SB_REGISTRY_VERSION, 9, true, false);
	registry_path(path, sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_int_eq(before.st_size, after.st_size);
	ck_assert_int_eq(before.st_mtim.tv_nsec, after.st_mtim.tv_nsec);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_VALID);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_ABSENT);
	ck_assert_uint_eq(view.v1_count, 1);
	ck_assert_uint_eq(view.v1_next_id, 9);
	ck_assert_uint_eq(view.v1_max_recorded_id, 8);
	ck_assert(!view.v1_behind_entries);
}
END_TEST

START_TEST(test_v1_malformed_shapes_and_output_rollback)
{
	struct reffs_counter_view view;
	char path[PATH_MAX];

	registry_path(path, sizeof(path));
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "short", 5), 5);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_MALFORMED);
	put_v1(SB_REGISTRY_VERSION, 9, true, true);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_MALFORMED);
	put_v1(SB_REGISTRY_VERSION + 1, 9, true, false);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_MALFORMED);
	put_v1(SB_REGISTRY_VERSION, 2, true, false);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_MALFORMED);
	put_v1(SB_REGISTRY_VERSION, 9, true, false);
	struct sb_registry_header oversized = {
		.srh_magic = SB_REGISTRY_MAGIC,
		.srh_version = SB_REGISTRY_VERSION,
		.srh_count = 4097,
		.srh_next_id = 9,
	};
	fd = open(path, O_WRONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &oversized, sizeof(oversized), 0),
			 sizeof(oversized));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_MALFORMED);
	put_v1(SB_REGISTRY_VERSION, 8, true, false);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_VALID);
	ck_assert(view.v1_behind_entries);
	char target[PATH_MAX];
	int n = snprintf(target, sizeof(target), "%s/retained", state_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(target));
	ck_assert_int_eq(rename(path, target), 0);
	ck_assert_int_eq(symlink(target, path), 0);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.v1_state, REFFS_COUNTER_UNREADABLE);
	view.v1_next_id = 123;
	ck_assert_int_lt(reffs_registry_counter_classify("/nonexistent/reffs",
							 &view),
			 0);
	ck_assert_uint_eq(view.v1_next_id, 123);
}
END_TEST

START_TEST(test_rocksdb_missing_valid_malformed_and_stale)
{
	struct reffs_counter_view view;
	char db_path[PATH_MAX];
	struct sb_registry_header hdr = {
		.srh_magic = SB_REGISTRY_MAGIC,
		.srh_version = SB_REGISTRY_VERSION,
		.srh_next_id = 9,
	};

	put_v1(SB_REGISTRY_VERSION, 9, true, false);
	put_rocksdb_header(NULL, 0);
	int n = snprintf(db_path, sizeof(db_path), "%s/namespace.rocksdb",
			 state_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(db_path));
	unsigned int before = count_directory_entries(db_path);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_uint_eq(count_directory_entries(db_path), before);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_ABSENT);
	put_rocksdb_header(&hdr, sizeof(hdr));
	before = count_directory_entries(db_path);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_uint_eq(count_directory_entries(db_path), before);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_VALID);
	ck_assert_uint_eq(view.rocksdb_next_id, 9);
	ck_assert(!view.counters_diverge);
	put_rocksdb_header(&hdr, 4);
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_MALFORMED);
	hdr.srh_version++;
	put_rocksdb_header(&hdr, sizeof(hdr));
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_MALFORMED);
	hdr.srh_version = SB_REGISTRY_VERSION;
	hdr.srh_next_id = 8;
	put_rocksdb_header(&hdr, sizeof(hdr));
	ck_assert_int_eq(reffs_registry_counter_classify(state_dir, &view), 0);
	ck_assert_int_eq(view.rocksdb_state, REFFS_COUNTER_VALID);
	ck_assert(view.rocksdb_behind_entries);
	ck_assert(view.counters_diverge);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("registry_counter");
	TCase *tc = tcase_create("offline");

	tcase_add_checked_fixture(tc, setup, teardown);
	tcase_add_test(tc, test_absent_and_exact_v1);
	tcase_add_test(tc, test_v1_malformed_shapes_and_output_rollback);
	tcase_add_test(tc, test_rocksdb_missing_valid_malformed_and_stale);
	suite_add_tcase(suite, tc);
	SRunner *runner = srunner_create(suite);

	srunner_run_all(runner, CK_NORMAL);
	int failures = srunner_ntests_failed(runner);

	srunner_free(runner);
	return failures ? 1 : 0;
}
