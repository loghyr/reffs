/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>

#include "reffs/filehandle_v2.h"
#include "reffs/v4_inode_io.h"

static char root[PATH_MAX];
static int rootfd;
static bool fail_file_sync;
static bool fail_directory_sync;

int reffs_v4_inode_sync_file(int fd)
{
	if (fail_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_inode_sync_directory(int fd)
{
	if (fail_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

static void setup(void)
{
	fail_file_sync = false;
	fail_directory_sync = false;
	const char *tmp = getenv("TMPDIR");
	if (!tmp)
		tmp = "/tmp";
	ck_assert_int_lt(snprintf(root, sizeof(root), "%s/reffs-v4-io-XXXXXX",
				  tmp),
			 (int)sizeof(root));
	ck_assert_ptr_nonnull(mkdtemp(root));
	rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(rootfd, 0);
}

static void teardown(void)
{
	unlinkat(rootfd, "ino_17.meta", 0);
	unlinkat(rootfd, "alias", 0);
	unlinkat(rootfd, "staging", 0);
	unlinkat(rootfd, "inode", 0);
	close(rootfd);
	rmdir(root);
}

static size_t make_handle(const struct reffs_v4_inode_record *r,
			  uint8_t bytes[REFFS_FILEHANDLE_V2_LEN])
{
	struct reffs_filehandle_v2 h = { 0 };
	memcpy(h.store_id, r->store_id, 16);
	memcpy(h.filesystem_id, r->super_id, 16);
	memcpy(h.birth_id, r->file_id, 16);
	h.superblock_no = 4;
	h.inode_no = r->inode_no;
	size_t length = 0;
	ck_assert_int_eq(reffs_filehandle_v2_encode(
				 &h, bytes, REFFS_FILEHANDLE_V2_LEN, &length),
			 0);
	return length;
}

static struct reffs_v4_inode_record fixture(void)
{
	struct reffs_v4_inode_record r = { 0 };
	r.store_id[0] = 1;
	r.super_id[0] = 2;
	r.file_id[0] = 3;
	r.inode_no = 17;
	r.revision = 1;
	r.phase = REFFS_V4_INODE_PREPARING;
	r.metadata.nlink = 1;
	r.metadata.mode = S_IFREG | 0640;
	return r;
}

static void put_bytes(const uint8_t *bytes, size_t length)
{
	int fd = openat(rootfd, "inode",
			O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
			0600);
	ck_assert_int_ge(fd, 0);
	size_t done = 0;
	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);
		ck_assert_int_gt(n, 0);
		done += (size_t)n;
	}
	ck_assert_int_eq(close(fd), 0);
}

static size_t put_record(struct reffs_v4_inode_record *r)
{
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t length = 0;
	ck_assert_int_eq(
		reffs_v4_inode_encode(r, bytes, sizeof(bytes), &length), 0);
	put_bytes(bytes, length);
	return length;
}

static void put_join_record(struct reffs_v4_inode_record *r)
{
	put_record(r);
	ck_assert_int_eq(renameat(rootfd, "inode", rootfd, "ino_17.meta"), 0);
}

static int read_record(const uint8_t store[16], const uint8_t super[16],
		       uint64_t inode_no, const char *name,
		       struct reffs_v4_inode_record *out)
{
	return reffs_v4_inode_read_at(rootfd, name, store, super, inode_no,
				      out);
}

START_TEST(test_read_both_phases_without_admission)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record loaded = { 0 };
	put_record(&r);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 0);
	ck_assert_uint_eq(loaded.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(loaded.file_id[0], 3);
	r.phase = REFFS_V4_INODE_ENABLED;
	r.revision = 2;
	put_record(&r);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 0);
	ck_assert_uint_eq(loaded.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(loaded.revision, 2);
}
END_TEST

START_TEST(test_expected_identity_and_nofollow)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record loaded = { .inode_no = 99 };
	uint8_t other[16] = { 0 };
	put_record(&r);
	other[0] = 9;
	ck_assert_int_eq(read_record(other, r.super_id, r.inode_no, "inode",
				     &loaded),
			 -EBADMSG);
	ck_assert_int_eq(read_record(r.store_id, other, r.inode_no, "inode",
				     &loaded),
			 -EBADMSG);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, 18, "inode",
				     &loaded),
			 -EBADMSG);
	ck_assert_uint_eq(loaded.inode_no, 99);
	ck_assert_int_eq(symlinkat("inode", rootfd, "alias"), 0);
	ck_assert_int_ne(read_record(r.store_id, r.super_id, r.inode_no,
				     "alias", &loaded),
			 0);
	ck_assert_uint_eq(loaded.inode_no, 99);
	ck_assert_int_eq(unlinkat(rootfd, "alias", 0), 0);
	ck_assert_int_eq(mkdirat(rootfd, "alias", 0700), 0);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "alias", &loaded),
			 -EBADMSG);
	ck_assert_int_eq(unlinkat(rootfd, "alias", AT_REMOVEDIR), 0);
	ck_assert_int_eq(mkfifoat(rootfd, "alias", 0600), 0);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "alias", &loaded),
			 -EBADMSG);
	ck_assert_uint_eq(loaded.inode_no, 99);
	ck_assert_int_eq(unlinkat(rootfd, "alias", 0), 0);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "../inode", &loaded),
			 -EINVAL);
}
END_TEST

START_TEST(test_short_trailing_and_damaged_records_refuse)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record loaded = { .inode_no = 99 };
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN + 1];
	size_t length = 0;
	ck_assert_int_eq(
		reffs_v4_inode_encode(&r, bytes, sizeof(bytes), &length), 0);
	put_bytes(bytes, length - 1);
	ck_assert_int_ne(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 0);
	bytes[length] = 0;
	put_bytes(bytes, length + 1);
	ck_assert_int_ne(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 0);
	bytes[80] ^= 1;
	put_bytes(bytes, length);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 -EBADMSG);
	ck_assert_uint_eq(loaded.inode_no, 99);
}
END_TEST

START_TEST(test_preparing_publication_and_cold_read)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record loaded = { 0 };
	bool linked = true;
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(rootfd, "staging", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 0);
	ck_assert_uint_eq(loaded.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(loaded.file_id[0], r.file_id[0]);
	linked = false;
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 -EEXIST);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(rootfd, "staging", F_OK, 0), -1);
}
END_TEST

START_TEST(test_preparing_preflight_and_temp_collision)
{
	struct reffs_v4_inode_record r = fixture();
	bool linked = true;
	r.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 -EINVAL);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), -1);
	r = fixture();
	memset(r.file_id, 0, sizeof(r.file_id));
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 -EINVAL);
	ck_assert(!linked);
	r = fixture();
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "inode", "inode", &r, &linked),
			 -EINVAL);
	int fd = openat(rootfd, "staging", O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 -EEXIST);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), -1);
}
END_TEST

START_TEST(test_preparing_file_sync_stop_retains_temp)
{
	struct reffs_v4_inode_record r = fixture();
	bool linked = true;
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(rootfd, "staging", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), -1);
}
END_TEST

START_TEST(test_preparing_directory_sync_stop_reports_visible_final)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record loaded = { 0 };
	bool linked = false;
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 rootfd, "staging", "inode", &r, &linked),
			 -EIO);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), 0);
	/* Visibility during this process is not durable-success evidence. */
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "inode", &loaded),
			 0);
	ck_assert_uint_eq(loaded.phase, REFFS_V4_INODE_PREPARING);
}
END_TEST

START_TEST(test_preparing_exact_temp_resume_and_file_sync_stop)
{
	struct reffs_v4_inode_record r = fixture();
	struct reffs_v4_inode_record loaded = { 0 };
	bool linked = true;

	put_record(&r);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_inode_resume_preparing_at(
				 rootfd, "inode", "ino_17.meta", &r, &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(rootfd, "ino_17.meta", F_OK, 0), -1);
	fail_file_sync = false;
	ck_assert_int_eq(reffs_v4_inode_resume_preparing_at(
				 rootfd, "inode", "ino_17.meta", &r, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), -1);
	ck_assert_int_eq(read_record(r.store_id, r.super_id, r.inode_no,
				     "ino_17.meta", &loaded),
			 0);
	ck_assert_mem_eq(&loaded, &r, sizeof(r));
}
END_TEST

START_TEST(test_preparing_resume_conflict_and_directory_sync_stop)
{
	struct reffs_v4_inode_record r = fixture(), wrong = fixture();
	bool linked = true;

	put_record(&r);
	wrong.metadata.size++;
	ck_assert_int_eq(reffs_v4_inode_resume_preparing_at(rootfd, "inode",
							    "ino_17.meta",
							    &wrong, &linked),
			 -ESTALE);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(rootfd, "inode", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(rootfd, "ino_17.meta", F_OK, 0), -1);
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v4_inode_resume_preparing_at(
				 rootfd, "inode", "ino_17.meta", &r, &linked),
			 -EIO);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(rootfd, "ino_17.meta", F_OK, 0), 0);
	/* A visible final name is not a durability receipt. */
}
END_TEST

START_TEST(test_v2_handle_join_returns_phase_without_admission)
{
	struct reffs_v4_inode_record r = fixture();
	uint8_t handle[REFFS_FILEHANDLE_V2_LEN];
	size_t length = make_handle(&r, handle);
	struct reffs_v4_inode_record loaded = { 0 };
	put_join_record(&r);
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 4, &loaded),
			 0);
	ck_assert_uint_eq(loaded.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(memcmp(loaded.file_id, r.file_id, 16), 0);
	r.phase = REFFS_V4_INODE_ENABLED;
	r.revision = 2;
	put_join_record(&r);
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 4, &loaded),
			 0);
	ck_assert_uint_eq(loaded.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(loaded.revision, 2);
}
END_TEST

START_TEST(test_v2_handle_join_refuses_stale_and_wrong_root)
{
	struct reffs_v4_inode_record r = fixture();
	uint8_t handle[REFFS_FILEHANDLE_V2_LEN];
	size_t length = make_handle(&r, handle);
	uint8_t other[16] = { 9 };
	struct reffs_v4_inode_record loaded = { .inode_no = 99 };
	put_join_record(&r);
	ck_assert_int_eq(
		reffs_v4_inode_resolve_handle_at(rootfd, handle, length, other,
						 r.super_id, 4, &loaded),
		-EBADMSG);
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(rootfd, handle,
							  length, r.store_id,
							  other, 4, &loaded),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 5, &loaded),
			 -EBADMSG);
	ck_assert_uint_eq(loaded.inode_no, 99);
	r.file_id[0] = 4; /* same inode number, new file incarnation */
	put_join_record(&r);
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 4, &loaded),
			 -EBADMSG);
	ck_assert_uint_eq(loaded.inode_no, 99);
}
END_TEST

START_TEST(test_v2_handle_join_refuses_damaged_and_unsafe_entry)
{
	struct reffs_v4_inode_record r = fixture();
	uint8_t handle[REFFS_FILEHANDLE_V2_LEN];
	size_t length = make_handle(&r, handle);
	struct reffs_v4_inode_record loaded = { .inode_no = 99 };
	put_join_record(&r);
	handle[40] ^= 1;
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 4, &loaded),
			 -EBADMSG);
	handle[40] ^= 1;
	ck_assert_int_eq(unlinkat(rootfd, "ino_17.meta", 0), 0);
	ck_assert_int_eq(symlinkat("inode", rootfd, "ino_17.meta"), 0);
	ck_assert_int_ne(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 4, &loaded),
			 0);
	ck_assert_uint_eq(loaded.inode_no, 99);
	ck_assert_int_eq(unlinkat(rootfd, "ino_17.meta", 0), 0);
	ck_assert_int_eq(reffs_v4_inode_resolve_handle_at(
				 rootfd, handle, length, r.store_id, r.super_id,
				 4, &loaded),
			 -ENOENT);
	ck_assert_uint_eq(loaded.inode_no, 99);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_inode_io");
	TCase *tc = tcase_create("bounded cold read");
	tcase_add_checked_fixture(tc, setup, teardown);
	tcase_add_test(tc, test_read_both_phases_without_admission);
	tcase_add_test(tc, test_expected_identity_and_nofollow);
	tcase_add_test(tc, test_short_trailing_and_damaged_records_refuse);
	tcase_add_test(tc, test_preparing_publication_and_cold_read);
	tcase_add_test(tc, test_preparing_preflight_and_temp_collision);
	tcase_add_test(tc, test_preparing_file_sync_stop_retains_temp);
	tcase_add_test(
		tc, test_preparing_directory_sync_stop_reports_visible_final);
	tcase_add_test(tc, test_preparing_exact_temp_resume_and_file_sync_stop);
	tcase_add_test(tc,
		       test_preparing_resume_conflict_and_directory_sync_stop);
	tcase_add_test(tc, test_v2_handle_join_returns_phase_without_admission);
	tcase_add_test(tc, test_v2_handle_join_refuses_stale_and_wrong_root);
	tcase_add_test(tc,
		       test_v2_handle_join_refuses_damaged_and_unsafe_entry);
	suite_add_tcase(suite, tc);
	SRunner *runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	int failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
