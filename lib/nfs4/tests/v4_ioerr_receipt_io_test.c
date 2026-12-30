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
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>

#include "nfs4/v4_ioerr_receipt_io.h"

static const char base[] =
	"/home/loghyr/obj/reffs-v4-ioerr-receipt-io-20261230";
static char directory[256];
static int fixture_dirfd;
static bool fail_file_sync, fail_dir_sync;

int reffs_v4_ioerr_receipt_sync_file(int fd)
{
	if (fail_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_ioerr_receipt_sync_directory(int fd)
{
	if (fail_dir_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

static struct reffs_v4_ioerr_receipt sample(void)
{
	struct reffs_v4_ioerr_receipt r = {
		.inode_no = 17,
		.offset = 128,
		.length = 4096,
		.status = 5,
		.opnum = 38,
	};

	memset(r.store_id, 0x11, sizeof(r.store_id));
	memset(r.super_id, 0x22, sizeof(r.super_id));
	memset(r.file_id, 0x33, sizeof(r.file_id));
	memset(r.stateid, 0x44, sizeof(r.stateid));
	memset(r.deviceid, 0x55, sizeof(r.deviceid));
	return r;
}

static void setup(void)
{
	int n = snprintf(directory, sizeof(directory), "%s/receipt-XXXXXX",
			 base);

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
	DIR *d = fdopendir(dup(fixture_dirfd));
	struct dirent *entry;

	ck_assert_ptr_nonnull(d);
	while ((entry = readdir(d))) {
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		ck_assert_int_eq(unlinkat(fixture_dirfd, entry->d_name, 0), 0);
	}
	ck_assert_int_eq(closedir(d), 0);
	ck_assert_int_eq(close(fixture_dirfd), 0);
	ck_assert_int_eq(rmdir(directory), 0);
}

static void read_same(const char *name,
		      const struct reffs_v4_ioerr_receipt *expected)
{
	struct reffs_v4_ioerr_receipt actual = { 0 };

	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 fixture_dirfd, name, expected->store_id,
				 expected->super_id, expected->file_id,
				 expected->inode_no, &actual),
			 0);
	ck_assert_uint_eq(actual.offset, expected->offset);
	ck_assert_uint_eq(actual.length, expected->length);
	ck_assert_uint_eq(actual.status, expected->status);
	ck_assert_uint_eq(actual.opnum, expected->opnum);
	ck_assert_mem_eq(actual.stateid, expected->stateid, 16);
	ck_assert_mem_eq(actual.deviceid, expected->deviceid, 16);
}

START_TEST(test_publish_read_and_duplicate)
{
	struct reffs_v4_ioerr_receipt r = sample(), actual = { .inode_no = 99 };
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	uint8_t other_id[16];
	bool linked = false;

	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&r, name, sizeof(name)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-a", &r, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-a", F_OK, 0), -1);
	read_same(name, &r);
	linked = true;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-b", &r, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-b", F_OK, 0), -1);
	memset(other_id, 0x66, sizeof(other_id));
	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 fixture_dirfd, name, r.store_id, r.super_id,
				 other_id, r.inode_no, &actual),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 fixture_dirfd, "../bad", r.store_id,
				 r.super_id, r.file_id, r.inode_no, &actual),
			 -EINVAL);
}
END_TEST

START_TEST(test_post_link_sync_stop_and_retry)
{
	struct reffs_v4_ioerr_receipt r = sample();
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = false;

	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&r, name, sizeof(name)),
			 0);
	fail_dir_sync = true;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-a", &r, &linked),
			 -EIO);
	ck_assert(linked);
	read_same(name, &r);
	fail_dir_sync = false;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-b", &r, &linked),
			 0);
	ck_assert(!linked);
	read_same(name, &r);
}
END_TEST

START_TEST(test_file_sync_stop_retains_temp)
{
	struct reffs_v4_ioerr_receipt r = sample();
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = true;

	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&r, name, sizeof(name)),
			 0);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-a", &r, &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-a", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(fixture_dirfd, name, F_OK, 0), -1);
}
END_TEST

START_TEST(test_existing_symlink_and_corrupt_record_refused)
{
	struct reffs_v4_ioerr_receipt r = sample(), actual = { .inode_no = 99 };
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = true;
	int fd;
	const uint8_t zero = 0;

	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&r, name, sizeof(name)),
			 0);
	ck_assert_int_eq(symlinkat("missing-target", fixture_dirfd, name), 0);
	ck_assert_int_ne(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-a", &r, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-a", F_OK, 0), -1);
	ck_assert_int_eq(unlinkat(fixture_dirfd, name, 0), 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-b", &r, &linked),
			 0);
	ck_assert(linked);
	fd = openat(fixture_dirfd, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &zero, 1, 16), 1);
	ck_assert_int_eq(fsync(fd), 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 fixture_dirfd, name, r.store_id, r.super_id,
				 r.file_id, r.inode_no, &actual),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-c", &r, &linked),
			 -EBADMSG);
}
END_TEST

START_TEST(test_short_file_and_wrong_name_refused)
{
	struct reffs_v4_ioerr_receipt r = sample(), actual = { .inode_no = 99 };
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN];
	int fd;

	fd = openat(fixture_dirfd, "short", O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "x", 1), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 fixture_dirfd, "short", r.store_id, r.super_id,
				 r.file_id, r.inode_no, &actual),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_int_eq(
		reffs_v4_ioerr_receipt_encode(&r, bytes, sizeof(bytes)), 0);
	fd = openat(fixture_dirfd, "alias", O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, bytes, sizeof(bytes)), sizeof(bytes));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 fixture_dirfd, "alias", r.store_id, r.super_id,
				 r.file_id, r.inode_no, &actual),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
}
END_TEST

START_TEST(test_cold_scan_publishes_only_complete_set)
{
	struct reffs_v4_ioerr_receipt first = sample(), second = sample();
	struct reffs_v4_ioerr_receipt out[2] = { { .inode_no = 99 },
						 { .inode_no = 99 } };
	uint8_t other_id[16];
	size_t count = 99;
	bool linked;

	ck_assert_int_eq(
		reffs_v4_ioerr_receipt_scan_at(fixture_dirfd, first.store_id,
					       first.super_id, first.file_id,
					       first.inode_no, NULL, 0, &count),
		0);
	ck_assert_uint_eq(count, 0);
	second.offset = 8192;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-a", &first, &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-b", &second, &linked),
			 0);
	count = 99;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_scan_at(
				 fixture_dirfd, first.store_id, first.super_id,
				 first.file_id, first.inode_no, out, 1, &count),
			 -ENOSPC);
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(out[0].inode_no, 99);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_scan_at(
				 fixture_dirfd, first.store_id, first.super_id,
				 first.file_id, first.inode_no, out, 2, &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(out[0].inode_no, first.inode_no);
	ck_assert_uint_eq(out[1].inode_no, first.inode_no);
	ck_assert((out[0].offset == first.offset &&
		   out[1].offset == second.offset) ||
		  (out[0].offset == second.offset &&
		   out[1].offset == first.offset));
	memset(other_id, 0x66, sizeof(other_id));
	out[0].inode_no = 99;
	count = 99;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_scan_at(
				 fixture_dirfd, first.store_id, first.super_id,
				 other_id, first.inode_no, out, 2, &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(out[0].inode_no, 99);
}
END_TEST

START_TEST(test_cold_scan_refuses_partial_temp)
{
	struct reffs_v4_ioerr_receipt r = sample();
	struct reffs_v4_ioerr_receipt out = { .inode_no = 99 };
	size_t count = 99;
	bool linked;

	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 fixture_dirfd, "stage-a", &r, &linked),
			 -EIO);
	ck_assert_int_ne(reffs_v4_ioerr_receipt_scan_at(
				 fixture_dirfd, r.store_id, r.super_id,
				 r.file_id, r.inode_no, &out, 1, &count),
			 0);
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(out.inode_no, 99);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 ioerr receipt files");
	TCase *cases = tcase_create("offline publication");
	SRunner *runner;
	int failed;

	tcase_add_checked_fixture(cases, setup, teardown);
	tcase_add_test(cases, test_publish_read_and_duplicate);
	tcase_add_test(cases, test_post_link_sync_stop_and_retry);
	tcase_add_test(cases, test_file_sync_stop_retains_temp);
	tcase_add_test(cases, test_existing_symlink_and_corrupt_record_refused);
	tcase_add_test(cases, test_short_file_and_wrong_name_refused);
	tcase_add_test(cases, test_cold_scan_publishes_only_complete_set);
	tcase_add_test(cases, test_cold_scan_refuses_partial_temp);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
