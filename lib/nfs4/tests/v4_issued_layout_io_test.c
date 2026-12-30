/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <check.h>

#include "nfs4/v4_issued_layout_io.h"

static const char base[] =
	"/home/loghyr/obj/reffs-v4-issued-layout-io-20261230";
static const uint8_t grant_body[] = { 0xde, 0xad, 0xbe, 0xef };
static char directory[256];
static int fixture_dirfd;
static bool fail_file_sync, fail_dir_sync;

int reffs_v4_issued_layout_sync_file(int fd)
{
	if (fail_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_issued_layout_sync_directory(int fd)
{
	if (fail_dir_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

static struct reffs_v4_issued_layout sample(void)
{
	struct reffs_v4_issued_layout record = {
		.inode_no = 17,
		.grant_serial = 9,
		.clientid = 123,
		.offset = 0,
		.length = 4096,
		.iomode = 2,
		.encoding = 5,
		.body = grant_body,
		.body_len = sizeof(grant_body),
	};

	memset(record.store_id, 0x11, 16);
	memset(record.super_id, 0x22, 16);
	memset(record.file_id, 0x33, 16);
	memset(record.client_verifier, 0x44, 8);
	memset(record.stateid, 0x55, 16);
	return record;
}

static void setup(void)
{
	int n = snprintf(directory, sizeof(directory), "%s/grant-XXXXXX", base);

	ck_assert_int_gt(n, 0);
	ck_assert_uint_lt(n, sizeof(directory));
	ck_assert_ptr_nonnull(mkdtemp(directory));
	fixture_dirfd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(fixture_dirfd, 0);
	fail_file_sync = false;
	fail_dir_sync = false;
}

static void teardown(void)
{
	DIR *directory_stream = fdopendir(dup(fixture_dirfd));
	struct dirent *entry;

	ck_assert_ptr_nonnull(directory_stream);
	while ((entry = readdir(directory_stream))) {
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		ck_assert_int_eq(unlinkat(fixture_dirfd, entry->d_name, 0), 0);
	}
	ck_assert_int_eq(closedir(directory_stream), 0);
	ck_assert_int_eq(close(fixture_dirfd), 0);
	ck_assert_int_eq(rmdir(directory), 0);
}

static void read_same(const char *name,
		      const struct reffs_v4_issued_layout *expected)
{
	struct reffs_v4_issued_layout actual = { 0 };
	uint8_t body[sizeof(grant_body)];

	ck_assert_int_eq(reffs_v4_issued_layout_read_at(
				 fixture_dirfd, name, expected->store_id,
				 expected->super_id, expected->file_id,
				 expected->inode_no, expected->grant_serial,
				 &actual, body, sizeof(body)),
			 0);
	ck_assert_uint_eq(actual.grant_serial, expected->grant_serial);
	ck_assert_uint_eq(actual.clientid, expected->clientid);
	ck_assert_uint_eq(actual.length, expected->length);
	ck_assert_mem_eq(actual.stateid, expected->stateid, 16);
	ck_assert_ptr_eq(actual.body, body);
	ck_assert_mem_eq(body, expected->body, expected->body_len);
}

START_TEST(test_publish_read_and_idempotent_existing)
{
	struct reffs_v4_issued_layout record = sample();
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	bool linked = false;

	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&record, name, sizeof(name)), 0);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-a", &record, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-a", F_OK, 0), -1);
	read_same(name, &record);
	linked = true;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-b", &record, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-b", F_OK, 0), -1);
}
END_TEST

START_TEST(test_same_serial_conflict_and_foreign_identity)
{
	struct reffs_v4_issued_layout record = sample(), actual = {
		.inode_no = 99,
	};
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t body[sizeof(grant_body)], foreign[16];
	bool linked = false;

	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&record, name, sizeof(name)), 0);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-a", &record, &linked),
			 0);
	memset(foreign, 0x66, sizeof(foreign));
	memset(body, 0xa5, sizeof(body));
	ck_assert_int_eq(reffs_v4_issued_layout_read_at(
				 fixture_dirfd, name, foreign, record.super_id,
				 record.file_id, record.inode_no,
				 record.grant_serial, &actual, body,
				 sizeof(body)),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(body[0], 0xa5);
	record.clientid++;
	linked = true;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-b", &record, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-b", F_OK, 0), -1);
}
END_TEST

START_TEST(test_post_link_sync_stop_and_retry)
{
	struct reffs_v4_issued_layout record = sample();
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	bool linked = false;

	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&record, name, sizeof(name)), 0);
	fail_dir_sync = true;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-a", &record, &linked),
			 -EIO);
	ck_assert(linked);
	read_same(name, &record);
	fail_dir_sync = false;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-b", &record, &linked),
			 0);
	ck_assert(!linked);
}
END_TEST

START_TEST(test_file_sync_stop_retains_temp)
{
	struct reffs_v4_issued_layout record = sample();
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	bool linked = true;

	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&record, name, sizeof(name)), 0);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-a", &record, &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-a", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(fixture_dirfd, name, F_OK, 0), -1);
}
END_TEST

START_TEST(test_malformed_symlink_alias_and_short_file)
{
	struct reffs_v4_issued_layout record = sample(), actual = {
		.inode_no = 99,
	};
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t body[sizeof(grant_body)], bytes[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	size_t written;
	bool linked = true;
	int fd;

	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&record, name, sizeof(name)), 0);
	ck_assert_int_eq(symlinkat("absent", fixture_dirfd, name), 0);
	ck_assert_int_ne(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-a", &record, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(unlinkat(fixture_dirfd, name, 0), 0);
	ck_assert_int_eq(reffs_v4_issued_layout_encode(&record, bytes,
						       sizeof(bytes), &written),
			 0);
	fd = openat(fixture_dirfd, "alias", O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, bytes, written), written);
	ck_assert_int_eq(close(fd), 0);
	memset(body, 0xa5, sizeof(body));
	ck_assert_int_eq(reffs_v4_issued_layout_read_at(
				 fixture_dirfd, "alias", record.store_id,
				 record.super_id, record.file_id,
				 record.inode_no, record.grant_serial, &actual,
				 body, sizeof(body)),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(body[0], 0xa5);
	fd = openat(fixture_dirfd, "short", O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "x", 1), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_issued_layout_read_at(
				 fixture_dirfd, "short", record.store_id,
				 record.super_id, record.file_id,
				 record.inode_no, record.grant_serial, &actual,
				 body, sizeof(body)),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_issued_layout_read_at(
				 fixture_dirfd, "../bad", record.store_id,
				 record.super_id, record.file_id,
				 record.inode_no, record.grant_serial, &actual,
				 body, sizeof(body)),
			 -EINVAL);
}
END_TEST

START_TEST(test_corrupt_final_blocks_cold_read_and_retry)
{
	struct reffs_v4_issued_layout record = sample(), actual = {
		.inode_no = 99,
	};
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t body[sizeof(grant_body)], changed = 0;
	bool linked = false;
	int fd;

	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&record, name, sizeof(name)), 0);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-a", &record, &linked),
			 0);
	ck_assert(linked);
	fd = openat(fixture_dirfd, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(
		pwrite(fd, &changed, 1, REFFS_V4_ISSUED_LAYOUT_HEADER_LEN), 1);
	ck_assert_int_eq(close(fd), 0);
	memset(body, 0xa5, sizeof(body));
	ck_assert_int_eq(reffs_v4_issued_layout_read_at(
				 fixture_dirfd, name, record.store_id,
				 record.super_id, record.file_id,
				 record.inode_no, record.grant_serial, &actual,
				 body, sizeof(body)),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(body[0], 0xa5);
	linked = true;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-b", &record, &linked),
			 -EBADMSG);
	ck_assert(!linked);
}
END_TEST

START_TEST(test_cold_scan_orders_complete_set)
{
	struct reffs_v4_issued_layout first = sample(), second = sample();
	struct reffs_v4_issued_layout other = sample();
	struct reffs_v4_issued_layout found[2] = { 0 };
	uint8_t bodies[2 * REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	size_t count = 99;
	bool linked;

	first.grant_serial = 2;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-nine", &second, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-two", &first, &linked),
			 0);
	ck_assert(linked);
	memset(other.file_id, 0x66, sizeof(other.file_id));
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-other", &other, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_issued_layout_scan_at(
				 fixture_dirfd, first.store_id, first.super_id,
				 first.file_id, first.inode_no, found, 2,
				 bodies, sizeof(bodies), &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(found[0].grant_serial, 2);
	ck_assert_uint_eq(found[1].grant_serial, 9);
	ck_assert_ptr_eq(found[0].body, bodies);
	ck_assert_ptr_eq(found[1].body,
			 bodies + REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	ck_assert_mem_eq(found[0].body, grant_body, sizeof(grant_body));
	ck_assert_mem_eq(found[1].body, grant_body, sizeof(grant_body));
}
END_TEST

START_TEST(test_cold_scan_capacity_and_damage_refuse_atomically)
{
	struct reffs_v4_issued_layout first = sample(), second = sample();
	struct reffs_v4_issued_layout found[2] = {
		{ .inode_no = 99 },
		{ .inode_no = 99 },
	};
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t bodies[2 * REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint8_t changed = 0;
	size_t count = 99;
	bool linked;
	int fd;

	first.grant_serial = 2;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-nine", &second, &linked),
			 0);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 fixture_dirfd, "stage-two", &first, &linked),
			 0);
	memset(bodies, 0xa5, sizeof(bodies));
	ck_assert_int_eq(reffs_v4_issued_layout_scan_at(
				 fixture_dirfd, first.store_id, first.super_id,
				 first.file_id, first.inode_no, found, 1,
				 bodies, REFFS_V4_ISSUED_LAYOUT_MAX_BODY,
				 &count),
			 -ENOSPC);
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(found[0].inode_no, 99);
	ck_assert_uint_eq(bodies[0], 0xa5);
	ck_assert_int_eq(
		reffs_v4_issued_layout_name(&second, name, sizeof(name)), 0);
	fd = openat(fixture_dirfd, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(
		pwrite(fd, &changed, 1, REFFS_V4_ISSUED_LAYOUT_HEADER_LEN), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_issued_layout_scan_at(
				 fixture_dirfd, first.store_id, first.super_id,
				 first.file_id, first.inode_no, found, 2,
				 bodies, sizeof(bodies), &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(found[0].inode_no, 99);
	ck_assert_uint_eq(found[1].inode_no, 99);
	ck_assert_uint_eq(bodies[0], 0xa5);
}
END_TEST

START_TEST(test_cold_scan_empty_and_malformed_matching_name)
{
	struct reffs_v4_issued_layout record = sample();
	char malformed[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	size_t count = 99;
	int fd;

	ck_assert_int_eq(reffs_v4_issued_layout_scan_at(
				 fixture_dirfd, record.store_id,
				 record.super_id, record.file_id,
				 record.inode_no, NULL, 0, NULL, 0, &count),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_int_eq(reffs_v4_issued_layout_name(&record, malformed,
						     sizeof(malformed)),
			 0);
	malformed[39] = 'x';
	fd = openat(fixture_dirfd, malformed, O_WRONLY | O_CREAT | O_EXCL,
		    0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	count = 99;
	ck_assert_int_eq(reffs_v4_issued_layout_scan_at(
				 fixture_dirfd, record.store_id,
				 record.super_id, record.file_id,
				 record.inode_no, NULL, 0, NULL, 0, &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 issued-layout files");
	TCase *cases = tcase_create("offline file seam");
	SRunner *runner;
	int failed;

	tcase_add_checked_fixture(cases, setup, teardown);
	tcase_add_test(cases, test_publish_read_and_idempotent_existing);
	tcase_add_test(cases, test_same_serial_conflict_and_foreign_identity);
	tcase_add_test(cases, test_post_link_sync_stop_and_retry);
	tcase_add_test(cases, test_file_sync_stop_retains_temp);
	tcase_add_test(cases, test_malformed_symlink_alias_and_short_file);
	tcase_add_test(cases, test_corrupt_final_blocks_cold_read_and_retry);
	tcase_add_test(cases, test_cold_scan_orders_complete_set);
	tcase_add_test(cases,
		       test_cold_scan_capacity_and_damage_refuse_atomically);
	tcase_add_test(cases, test_cold_scan_empty_and_malformed_matching_name);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
