/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <check.h>

#include "reffs/v2_policy_io.h"

static bool fail_file_sync, fail_directory_sync;

int reffs_v2_policy_sync_file(int fd)
{
	if (fail_file_sync) {
		fail_file_sync = false;
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v2_policy_sync_directory(int dirfd)
{
	if (fail_directory_sync) {
		fail_directory_sync = false;
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

struct fixture {
	char path[64];
	char name[REFFS_V2_POLICY_NAME_LEN];
	int dirfd;
	struct reffs_v2_policy_record record;
	uint8_t digest[REFFS_V2_POLICY_SEAL_LEN];
};

static void fixture_init(struct fixture *f)
{
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	size_t written;

	memset(f, 0, sizeof(*f));
	strcpy(f->path, "/tmp/reffs-v2-policy-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->path));
	f->dirfd = open(f->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f->dirfd, 0);
	f->record.sb_id = 17;
	f->record.super_id[0] = 0x12;
	f->record.super_id[15] = 0x34;
	f->record.generation_id[0] = 0x56;
	f->record.generation_id[15] = 0x78;
	f->record.count = 1;
	strcpy(f->record.rules[0].match, "*");
	f->record.rules[0].flags = SRCR_RW;
	f->record.rules[0].nflavors = 1;
	f->record.rules[0].flavors[0] = REFFS_AUTH_SYS;
	ck_assert_int_eq(
		reffs_v2_policy_name(&f->record, f->name, sizeof(f->name)), 0);
	ck_assert_int_eq(reffs_v2_policy_encode(&f->record, bytes,
						sizeof(bytes), &written),
			 0);
	memcpy(f->digest, bytes + written - sizeof(f->digest),
	       sizeof(f->digest));
}

static void fixture_done(struct fixture *f)
{
	const char *names[] = { f->name, "stage-a", "stage-b", "saved" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (unlinkat(f->dirfd, names[i], 0) < 0)
			ck_assert_int_eq(errno, ENOENT);
	}
	ck_assert_int_eq(close(f->dirfd), 0);
	ck_assert_int_eq(rmdir(f->path), 0);
}

static int read_bound(struct fixture *f, struct reffs_v2_policy_record *out)
{
	return reffs_v2_policy_read_at(f->dirfd, f->name, f->record.sb_id,
				       f->record.super_id,
				       f->record.generation_id, f->digest, out);
}

START_TEST(test_publish_read_and_identical_retry)
{
	struct fixture f;
	struct reffs_v2_policy_record readback = { 0 }, changed;
	bool linked = false;

	fixture_init(&f);
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-a",
						    &f.record, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(read_bound(&f, &readback), 0);
	ck_assert_uint_eq(readback.sb_id, f.record.sb_id);
	ck_assert_str_eq(readback.rules[0].match, "*");
	ck_assert_uint_eq(readback.rules[0].flags, SRCR_RW);
	linked = true;
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-a",
						    &f.record, &linked),
			 0);
	ck_assert(!linked);
	changed = f.record;
	changed.rules[0].flags = 0;
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-b",
						    &changed, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(read_bound(&f, &readback), 0);
	ck_assert_uint_eq(readback.rules[0].flags, SRCR_RW);
	fixture_done(&f);
}
END_TEST

START_TEST(test_read_refuses_changed_identity_and_bytes)
{
	struct fixture f;
	struct reffs_v2_policy_record output;
	uint8_t wrong_digest[32], wrong_generation[16];
	uint8_t corrupt = 1;
	bool linked;
	int fd;

	fixture_init(&f);
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-a",
						    &f.record, &linked),
			 0);
	memset(&output, 0xa5, sizeof(output));
	memcpy(wrong_digest, f.digest, sizeof(wrong_digest));
	wrong_digest[0] ^= 1;
	ck_assert_int_eq(reffs_v2_policy_read_at(
				 f.dirfd, f.name, f.record.sb_id,
				 f.record.super_id, f.record.generation_id,
				 wrong_digest, &output),
			 -EBADMSG);
	memcpy(wrong_generation, f.record.generation_id,
	       sizeof(wrong_generation));
	wrong_generation[0] ^= 1;
	ck_assert_int_eq(
		reffs_v2_policy_read_at(f.dirfd, f.name, f.record.sb_id,
					f.record.super_id, wrong_generation,
					f.digest, &output),
		-EBADMSG);
	fd = openat(f.dirfd, f.name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &corrupt, 1, 56), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(read_bound(&f, &output), -EBADMSG);
	for (size_t i = 0; i < sizeof(output); i++)
		ck_assert_uint_eq(((uint8_t *)&output)[i], 0xa5);
	ck_assert_int_eq(linkat(f.dirfd, f.name, f.dirfd, "saved", 0), 0);
	ck_assert_int_eq(unlinkat(f.dirfd, f.name, 0), 0);
	ck_assert_int_eq(symlinkat("saved", f.dirfd, f.name), 0);
	ck_assert_int_eq(read_bound(&f, &output), -ELOOP);
	fixture_done(&f);
}
END_TEST

START_TEST(test_sync_failure_preserves_uncertain_artifacts)
{
	struct fixture f;
	struct reffs_v2_policy_record readback = { 0 };
	bool linked = true;

	fixture_init(&f);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-a",
						    &f.record, &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, "stage-a", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, f.name, F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-b",
						    &f.record, &linked),
			 -EIO);
	ck_assert(linked);
	ck_assert_int_eq(read_bound(&f, &readback), 0);
	linked = true;
	ck_assert_int_eq(reffs_v2_policy_publish_at(f.dirfd, "stage-b",
						    &f.record, &linked),
			 0);
	ck_assert(!linked);
	fixture_done(&f);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v2_policy_io");
	TCase *tc = tcase_create("synthetic files");
	SRunner *runner;
	int failures;

	tcase_add_test(tc, test_publish_read_and_identical_retry);
	tcase_add_test(tc, test_read_refuses_changed_identity_and_bytes);
	tcase_add_test(tc, test_sync_failure_preserves_uncertain_artifacts);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
