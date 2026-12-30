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

#include "nfs4/v4_ioerr_batch_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"

static const char base[] = "/home/loghyr/obj/reffs-v4-ioerr-batch-io-20261230";
static char directory[256];
static int fixture_dirfd, sync_calls, fail_file_sync_on;
static bool fail_dir_sync;

int reffs_v4_ioerr_batch_sync_file(int fd)
{
	sync_calls++;
	if (sync_calls == fail_file_sync_on) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_ioerr_batch_sync_directory(int fd)
{
	if (fail_dir_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

static struct reffs_v4_ioerr_receipt receipt_sample(uint32_t status)
{
	struct reffs_v4_ioerr_receipt receipt = {
		.inode_no = 17,
		.offset = status == 5 ? 0 : 128,
		.length = 4096,
		.status = status,
		.opnum = 38,
	};

	memset(receipt.store_id, 0x11, 16);
	memset(receipt.super_id, 0x22, 16);
	memset(receipt.file_id, 0x33, 16);
	memset(receipt.stateid, 0x44, 16);
	memset(receipt.deviceid, status, 16);
	return receipt;
}

static struct reffs_v4_ioerr_batch batch_sample(const uint8_t seals[64])
{
	struct reffs_v4_ioerr_batch batch = {
		.inode_no = 17,
		.grant_serial = 9,
		.clientid = 123,
		.reclaim = 0,
		.layout_type = 6,
		.iomode = 2,
		.offset = 0,
		.length = 4096,
		.receipt_count = 2,
		.receipt_seals = seals,
	};

	memset(batch.store_id, 0x11, 16);
	memset(batch.super_id, 0x22, 16);
	memset(batch.file_id, 0x33, 16);
	memset(batch.client_verifier, 0x44, 8);
	memset(batch.stateid, 0x55, 16);
	memset(batch.raw_body_digest, 0xaa, 32);
	return batch;
}

static void setup(void)
{
	int n = snprintf(directory, sizeof(directory), "%s/batch-XXXXXX", base);

	ck_assert_int_gt(n, 0);
	ck_assert_uint_lt(n, sizeof(directory));
	ck_assert_ptr_nonnull(mkdtemp(directory));
	fixture_dirfd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(fixture_dirfd, 0);
	sync_calls = 0;
	fail_file_sync_on = 0;
	fail_dir_sync = false;
}

static void teardown(void)
{
	DIR *stream = fdopendir(dup(fixture_dirfd));
	struct dirent *entry;

	ck_assert_ptr_nonnull(stream);
	while ((entry = readdir(stream))) {
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		ck_assert_int_eq(unlinkat(fixture_dirfd, entry->d_name, 0), 0);
	}
	ck_assert_int_eq(closedir(stream), 0);
	ck_assert_int_eq(close(fixture_dirfd), 0);
	ck_assert_int_eq(rmdir(directory), 0);
}

static void receipt_seal(const struct reffs_v4_ioerr_receipt *receipt,
			 uint8_t seal[32])
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN];

	ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(receipt, bytes,
						       sizeof(bytes)),
			 0);
	memcpy(seal, bytes + 128, 32);
}

static void publish_receipt(const char *temp,
			    const struct reffs_v4_ioerr_receipt *receipt)
{
	bool linked = false;

	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(fixture_dirfd, temp,
							   receipt, &linked),
			 0);
	ck_assert(linked);
}

static void read_same(const char *name,
		      const struct reffs_v4_ioerr_batch *expected,
		      const uint8_t seals[64])
{
	struct reffs_v4_ioerr_batch actual = { 0 };
	uint8_t copied[64];

	ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, expected->store_id,
				 expected->super_id, expected->file_id,
				 expected->inode_no, 4096, &actual, copied, 2),
			 0);
	ck_assert_uint_eq(actual.grant_serial, expected->grant_serial);
	ck_assert_uint_eq(actual.clientid, expected->clientid);
	ck_assert_uint_eq(actual.receipt_count, 2);
	ck_assert_mem_eq(actual.raw_body_digest, expected->raw_body_digest, 32);
	ck_assert_ptr_eq(actual.receipt_seals, copied);
	ck_assert_mem_eq(copied, seals, sizeof(copied));
}

START_TEST(test_missing_tuple_then_publish_and_idempotent_read)
{
	struct reffs_v4_ioerr_receipt first = receipt_sample(5);
	struct reffs_v4_ioerr_receipt second = receipt_sample(6);
	struct reffs_v4_ioerr_batch actual = { .inode_no = 99 };
	uint8_t seals[64];
	uint8_t copied[64];
	struct reffs_v4_ioerr_batch batch;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char tuple_name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = true;

	receipt_seal(&first, seals);
	receipt_seal(&second, seals + 32);
	batch = batch_sample(seals);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	publish_receipt("tuple-one", &first);
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-a", &batch,
							 4096, &linked),
			 -ENOENT);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, name, F_OK, 0), -1);
	publish_receipt("tuple-two", &second);
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-b", &batch,
							 4096, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-b", F_OK, 0), -1);
	memset(copied, 0xa5, sizeof(copied));
	ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &actual, copied, 1),
			 -ENOSPC);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(copied[0], 0xa5);
	ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 279, &actual, copied, 2),
			 -EFBIG);
	ck_assert_uint_eq(actual.inode_no, 99);
	read_same(name, &batch, seals);
	linked = true;
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-c", &batch,
							 4096, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&second, tuple_name,
						     sizeof(tuple_name)),
			 0);
	ck_assert_int_eq(unlinkat(fixture_dirfd, tuple_name, 0), 0);
	memset(copied, 0xa5, sizeof(copied));
	ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &actual, copied, 2),
			 -ENOENT);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(copied[0], 0xa5);
}
END_TEST

START_TEST(test_same_return_identity_different_report_conflicts)
{
	struct reffs_v4_ioerr_receipt first = receipt_sample(5);
	struct reffs_v4_ioerr_receipt second = receipt_sample(6);
	uint8_t seals[64];
	struct reffs_v4_ioerr_batch batch;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked = false;

	receipt_seal(&first, seals);
	receipt_seal(&second, seals + 32);
	batch = batch_sample(seals);
	publish_receipt("tuple-one", &first);
	publish_receipt("tuple-two", &second);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-a", &batch,
							 4096, &linked),
			 0);
	batch.raw_body_digest[0] ^= 1;
	linked = true;
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-b", &batch,
							 4096, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-b", F_OK, 0), -1);
}
END_TEST

START_TEST(test_post_link_sync_stop_and_verified_retry)
{
	struct reffs_v4_ioerr_receipt first = receipt_sample(5);
	struct reffs_v4_ioerr_receipt second = receipt_sample(6);
	uint8_t seals[64];
	struct reffs_v4_ioerr_batch batch;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked = false;

	receipt_seal(&first, seals);
	receipt_seal(&second, seals + 32);
	batch = batch_sample(seals);
	publish_receipt("tuple-one", &first);
	publish_receipt("tuple-two", &second);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	fail_dir_sync = true;
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-a", &batch,
							 4096, &linked),
			 -EIO);
	ck_assert(linked);
	read_same(name, &batch, seals);
	fail_dir_sync = false;
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-b", &batch,
							 4096, &linked),
			 0);
	ck_assert(!linked);
}
END_TEST

START_TEST(test_corrupt_tuple_blocks_cold_output)
{
	struct reffs_v4_ioerr_receipt first = receipt_sample(5);
	struct reffs_v4_ioerr_receipt second = receipt_sample(6);
	struct reffs_v4_ioerr_batch actual = { .inode_no = 99 };
	uint8_t seals[64], copied[64], changed = 0;
	struct reffs_v4_ioerr_batch batch;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char tuple_name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = false;
	int fd;

	receipt_seal(&first, seals);
	receipt_seal(&second, seals + 32);
	batch = batch_sample(seals);
	publish_receipt("tuple-one", &first);
	publish_receipt("tuple-two", &second);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-a", &batch,
							 4096, &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&second, tuple_name,
						     sizeof(tuple_name)),
			 0);
	fd = openat(fixture_dirfd, tuple_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &changed, 1, 16), 1);
	ck_assert_int_eq(close(fd), 0);
	memset(copied, 0xa5, sizeof(copied));
	ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &actual, copied, 2),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(copied[0], 0xa5);
	linked = true;
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-b", &batch,
							 4096, &linked),
			 -EBADMSG);
	ck_assert(!linked);
}
END_TEST

START_TEST(test_pre_link_sync_stop_and_capacity_refusal)
{
	struct reffs_v4_ioerr_receipt first = receipt_sample(5);
	struct reffs_v4_ioerr_receipt second = receipt_sample(6);
	uint8_t seals[64];
	struct reffs_v4_ioerr_batch batch;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked = true;

	receipt_seal(&first, seals);
	receipt_seal(&second, seals + 32);
	batch = batch_sample(seals);
	publish_receipt("tuple-one", &first);
	publish_receipt("tuple-two", &second);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-small", &batch,
							 279, &linked),
			 -ENOSPC);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-small", F_OK, 0), -1);
	sync_calls = 0;
	fail_file_sync_on = 3;
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-a", &batch,
							 4096, &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(fixture_dirfd, "stage-a", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(fixture_dirfd, name, F_OK, 0), -1);
}
END_TEST

START_TEST(test_manifest_symlink_and_short_file_refused)
{
	struct reffs_v4_ioerr_receipt first = receipt_sample(5);
	struct reffs_v4_ioerr_receipt second = receipt_sample(6);
	struct reffs_v4_ioerr_batch actual = { .inode_no = 99 };
	uint8_t seals[64], copied[64];
	struct reffs_v4_ioerr_batch batch;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked = true;
	int fd;

	receipt_seal(&first, seals);
	receipt_seal(&second, seals + 32);
	batch = batch_sample(seals);
	publish_receipt("tuple-one", &first);
	publish_receipt("tuple-two", &second);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name, sizeof(name)),
			 0);
	ck_assert_int_eq(symlinkat("absent", fixture_dirfd, name), 0);
	ck_assert_int_ne(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-a", &batch,
							 4096, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_ne(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &actual, copied, 2),
			 0);
	ck_assert_int_eq(unlinkat(fixture_dirfd, name, 0), 0);
	fd = openat(fixture_dirfd, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "x", 1), 1);
	ck_assert_int_eq(close(fd), 0);
	memset(copied, 0xa5, sizeof(copied));
	ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
				 fixture_dirfd, name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &actual, copied, 2),
			 -EBADMSG);
	ck_assert_uint_eq(actual.inode_no, 99);
	ck_assert_uint_eq(copied[0], 0xa5);
	ck_assert_int_eq(reffs_v4_ioerr_batch_publish_at(fixture_dirfd,
							 "stage-b", &batch,
							 4096, &linked),
			 -EBADMSG);
	ck_assert(!linked);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 return-batch files");
	TCase *cases = tcase_create("offline file join");
	SRunner *runner;
	int failed;

	tcase_add_checked_fixture(cases, setup, teardown);
	tcase_add_test(cases,
		       test_missing_tuple_then_publish_and_idempotent_read);
	tcase_add_test(cases,
		       test_same_return_identity_different_report_conflicts);
	tcase_add_test(cases, test_post_link_sync_stop_and_verified_retry);
	tcase_add_test(cases, test_corrupt_tuple_blocks_cold_output);
	tcase_add_test(cases, test_pre_link_sync_stop_and_capacity_refusal);
	tcase_add_test(cases, test_manifest_symlink_and_short_file_refused);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
