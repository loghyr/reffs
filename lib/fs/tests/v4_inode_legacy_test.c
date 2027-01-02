/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <check.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/backend.h"
#include "reffs/inode.h"
#include "reffs/root_identity.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_inode_legacy.h"

static const uint8_t store_id[16] = { 1 };
static const uint8_t super_id[16] = { 2 };
static const uint8_t file_id[16] = { 3 };

struct fixture {
	char path[64];
	int dirfd;
	struct {
		struct reffs_disk_header header;
		struct inode_disk inode;
	} legacy;
};

static void fixture_init(struct fixture *f)
{
	memset(f, 0, sizeof(*f));
	strcpy(f->path, "/tmp/reffs-v4-legacy-inode-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->path));
	f->dirfd = open(f->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f->dirfd, 0);
	f->legacy.header.rdh_magic = REFFS_DISK_MAGIC_META;
	f->legacy.header.rdh_version = REFFS_DISK_VERSION_1;
	f->legacy.inode.id_uid = 101;
	f->legacy.inode.id_gid = 102;
	f->legacy.inode.id_nlink = 1;
	f->legacy.inode.id_mode = S_IFREG | 0640;
	f->legacy.inode.id_size = 19;
	f->legacy.inode.id_atime =
		(struct timespec){ .tv_sec = 1, .tv_nsec = 2 };
	f->legacy.inode.id_btime =
		(struct timespec){ .tv_sec = 3, .tv_nsec = 4 };
	f->legacy.inode.id_ctime =
		(struct timespec){ .tv_sec = 5, .tv_nsec = 6 };
	f->legacy.inode.id_mtime =
		(struct timespec){ .tv_sec = 7, .tv_nsec = 8 };
	f->legacy.inode.id_changeid = 9;
	f->legacy.inode.id_attr_flags = INODE_IS_CHUNKED_DATA_FILE;
	f->legacy.inode.id_parent_ino = 1;
	f->legacy.inode.id_sec_label_lfs = 10;
	f->legacy.inode.id_sec_label_pi = 11;
	f->legacy.inode.id_sec_label_len = 3;
	memcpy(f->legacy.inode.id_sec_label, "abc", 3);
}

static void put_legacy(struct fixture *f, size_t length)
{
	int fd = openat(f->dirfd, "ino_17.meta",
			O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, &f->legacy, length), (ssize_t)length);
	ck_assert_int_eq(close(fd), 0);
}

static void fixture_fini(struct fixture *f)
{
	if (unlinkat(f->dirfd, "ino_17.meta", 0))
		ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(close(f->dirfd), 0);
	ck_assert_int_eq(rmdir(f->path), 0);
}

static void refuses_unchanged(struct fixture *f, int expected)
{
	struct reffs_v4_inode_record record, original;

	memset(&record, 0xa5, sizeof(record));
	original = record;
	ck_assert_int_eq(reffs_v4_inode_legacy_preview_at(f->dirfd, 17,
							  store_id, super_id,
							  file_id, &record),
			 expected);
	ck_assert_mem_eq(&record, &original, sizeof(record));
}

START_TEST(test_exact_preview_preserves_v1_file)
{
	struct reffs_v4_inode_record record, decoded;
	uint8_t before[sizeof(((struct fixture *)0)->legacy)];
	uint8_t after[sizeof(before)];
	uint8_t encoded[REFFS_V4_INODE_MAX_LEN];
	size_t written = 0;
	struct fixture f;
	int fd;

	fixture_init(&f);
	put_legacy(&f, sizeof(f.legacy));
	fd = openat(f.dirfd, "ino_17.meta", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, before, sizeof(before)), sizeof(before));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_inode_legacy_preview_at(f.dirfd, 17, store_id,
							  super_id, file_id,
							  &record),
			 0);
	ck_assert_uint_eq(record.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(record.revision, 1);
	ck_assert_uint_eq(record.inode_no, 17);
	ck_assert_mem_eq(record.file_id, file_id, 16);
	ck_assert_uint_eq(record.metadata.uid, 101);
	ck_assert_uint_eq(record.metadata.gid, 102);
	ck_assert_uint_eq(record.metadata.mode, S_IFREG | 0640);
	ck_assert_int_eq(record.metadata.size, 19);
	ck_assert_uint_eq(record.metadata.times[1].seconds, 3);
	ck_assert_uint_eq(record.metadata.times[3].nanoseconds, 8);
	ck_assert_uint_eq(record.metadata.changeid, 9);
	ck_assert_uint_eq(record.metadata.attr_flags,
			  INODE_IS_CHUNKED_DATA_FILE);
	ck_assert_mem_eq(record.metadata.sec_label, "abc", 3);
	ck_assert_int_eq(reffs_v4_inode_encode(&record, encoded,
					       sizeof(encoded), &written),
			 0);
	ck_assert_int_eq(reffs_v4_inode_decode(encoded, written, &decoded), 0);
	ck_assert_mem_eq(&decoded, &record, sizeof(record));
	fd = openat(f.dirfd, "ino_17.meta", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, after, sizeof(after)), sizeof(after));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_mem_eq(before, after, sizeof(before));
	fixture_fini(&f);
}
END_TEST

START_TEST(test_preview_stages_separate_preparing_root)
{
	struct reffs_v4_inode_record preview, cold;
	uint8_t source_before[sizeof(((struct fixture *)0)->legacy)];
	uint8_t source_after[sizeof(source_before)];
	char stage_path[64] = "/tmp/reffs-v4-stage-XXXXXX";
	struct fixture f;
	bool linked = false;
	int fd, stage_dirfd;

	fixture_init(&f);
	put_legacy(&f, sizeof(f.legacy));
	fd = openat(f.dirfd, "ino_17.meta", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, source_before, sizeof(source_before)),
			 sizeof(source_before));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_inode_legacy_preview_at(f.dirfd, 17, store_id,
							  super_id, file_id,
							  &preview),
			 0);
	ck_assert_ptr_nonnull(mkdtemp(stage_path));
	stage_dirfd = open(stage_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(stage_dirfd, 0);
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 stage_dirfd, ".inode.tmp", "ino_17.meta",
				 &preview, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(stage_dirfd, ".inode.tmp", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(close(stage_dirfd), 0);
	stage_dirfd = open(stage_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(stage_dirfd, 0);
	ck_assert_int_eq(reffs_v4_inode_read_at(stage_dirfd, "ino_17.meta",
						store_id, super_id, 17, &cold),
			 0);
	ck_assert_uint_eq(cold.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_mem_eq(cold.file_id, file_id, sizeof(file_id));
	ck_assert_mem_eq(&preview, &cold, sizeof(preview));
	fd = openat(f.dirfd, "ino_17.meta", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, source_after, sizeof(source_after)),
			 sizeof(source_after));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_mem_eq(source_before, source_after, sizeof(source_before));
	ck_assert_int_eq(unlinkat(stage_dirfd, "ino_17.meta", 0), 0);
	ck_assert_int_eq(close(stage_dirfd), 0);
	ck_assert_int_eq(rmdir(stage_path), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(test_bound_preview_requires_v2_pair_and_native_directory)
{
	struct reffs_root_identity_v2_plan plan;
	struct reffs_v4_inode_record record, original, matched, enabled;
	struct reffs_v4_inode_record generated, retried;
	struct fixture f;
	uuid_t published, backend_id, root_id;
	uint32_t version = 0;
	char backend[64] = "/tmp/reffs-v4-bound-backend-XXXXXX";
	char state[64] = "/tmp/reffs-v4-bound-state-XXXXXX";
	char stage[64] = "/tmp/reffs-v4-bound-stage-XXXXXX";
	char root_path[96];
	uint8_t before[sizeof(f.legacy)], after[sizeof(f.legacy)];
	uint8_t enabled_bytes[REFFS_V4_INODE_MAX_LEN];
	size_t enabled_len = 0;
	bool linked = false;
	int root_fd, held_fd, wrong_fd, stage_fd, fd;

	fixture_init(&f);
	ck_assert_ptr_nonnull(mkdtemp(backend));
	ck_assert_ptr_nonnull(mkdtemp(state));
	ck_assert_int_eq(reffs_root_identity_load_or_create(backend, state,
							    published),
			 0);
	ck_assert_int_lt(snprintf(root_path, sizeof(root_path), "%s/sb_1",
				  backend),
			 (int)sizeof(root_path));
	root_fd = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(root_fd, 0);
	ck_assert_int_eq(close(f.dirfd), 0);
	f.dirfd = root_fd;
	put_legacy(&f, sizeof(f.legacy));
	fd = openat(root_fd, "ino_17.meta", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, before, sizeof(before)), sizeof(before));
	ck_assert_int_eq(close(fd), 0);
	memset(&record, 0xa5, sizeof(record));
	original = record;
	ck_assert_int_eq(reffs_v4_inode_legacy_preview_bound_at(
				 backend, root_fd, 17, file_id, &record),
			 -EAGAIN);
	ck_assert_mem_eq(&record, &original, sizeof(record));
	ck_assert_int_eq(reffs_root_identity_plan_v2(backend, &plan), 0);
	ck_assert_int_eq(reffs_root_identity_publish_v2_offline(backend, &plan),
			 0);
	ck_assert_int_eq(reffs_root_identity_probe_version(backend, backend_id,
							   root_id, &version),
			 0);
	ck_assert_uint_eq(version, REFFS_DISK_VERSION_2);
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(
				 backend, backend_id, root_id, &held_fd),
			 0);
	ck_assert_int_ge(held_fd, 0);
	ck_assert_int_eq(reffs_v4_inode_legacy_preview_bound_at(
				 backend, root_fd, 17, file_id, &record),
			 0);
	ck_assert_mem_eq(record.store_id, backend_id, 16);
	ck_assert_mem_eq(record.super_id, root_id, 16);
	ck_assert_mem_eq(record.file_id, file_id, 16);
	ck_assert_uint_eq(record.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_ptr_nonnull(mkdtemp(stage));
	stage_fd = open(stage, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(stage_fd, 0);
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 stage_fd, ".inode.tmp", "ino_17.meta", &record,
				 &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_inode_legacy_match_preparing_at(
				 backend, root_fd, stage_fd, "ino_17.meta", 17,
				 &matched),
			 0);
	ck_assert_mem_eq(&record, &matched, sizeof(record));
	f.legacy.inode.id_size++;
	put_legacy(&f, sizeof(f.legacy));
	original = matched;
	ck_assert_int_eq(reffs_v4_inode_legacy_match_preparing_at(
				 backend, root_fd, stage_fd, "ino_17.meta", 17,
				 &matched),
			 -ESTALE);
	ck_assert_mem_eq(&matched, &original, sizeof(matched));
	f.legacy.inode.id_size--;
	put_legacy(&f, sizeof(f.legacy));
	enabled = record;
	enabled.phase = REFFS_V4_INODE_ENABLED;
	enabled.revision++;
	ck_assert_int_eq(reffs_v4_inode_encode(&enabled, enabled_bytes,
					       sizeof(enabled_bytes),
					       &enabled_len),
			 0);
	fd = openat(stage_fd, "ino_17.meta", O_WRONLY | O_TRUNC | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, enabled_bytes, enabled_len),
			 (ssize_t)enabled_len);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_inode_legacy_match_preparing_at(
				 backend, root_fd, stage_fd, "ino_17.meta", 17,
				 &matched),
			 -ESTALE);
	ck_assert_mem_eq(&matched, &original, sizeof(matched));
	wrong_fd = open(f.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(wrong_fd, 0);
	original = record;
	ck_assert_int_eq(reffs_v4_inode_legacy_preview_bound_at(
				 backend, wrong_fd, 17, file_id, &record),
			 -EXDEV);
	ck_assert_mem_eq(&record, &original, sizeof(record));
	ck_assert_int_eq(close(wrong_fd), 0);
	ck_assert_int_eq(unlinkat(stage_fd, "ino_17.meta", 0), 0);
	fd = openat(stage_fd, ".ino_17.tmp",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	memset(&generated, 0xa5, sizeof(generated));
	linked = true;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17,
							&generated, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	for (size_t i = 0; i < sizeof(generated); i++)
		ck_assert_uint_eq(((uint8_t *)&generated)[i], 0xa5);
	ck_assert_int_eq(unlinkat(stage_fd, ".ino_17.tmp", 0), 0);
	linked = false;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17,
							&generated, &linked),
			 0);
	ck_assert(linked);
	ck_assert_uint_eq(generated.file_id[6] & 0xf0, 0x40);
	ck_assert_uint_eq(generated.file_id[8] & 0xc0, 0x80);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 stage_fd, "ino_17.meta", generated.store_id,
				 generated.super_id, 17, &matched),
			 0);
	ck_assert_mem_eq(&generated, &matched, sizeof(generated));
	fd = openat(stage_fd, ".ino_17.tmp",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	memset(&retried, 0xa5, sizeof(retried));
	linked = true;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17, &retried,
							&linked),
			 -EEXIST);
	ck_assert(!linked);
	for (size_t i = 0; i < sizeof(retried); i++)
		ck_assert_uint_eq(((uint8_t *)&retried)[i], 0xa5);
	ck_assert_int_eq(unlinkat(stage_fd, ".ino_17.tmp", 0), 0);
	linked = true;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17, &retried,
							&linked),
			 0);
	ck_assert(!linked);
	ck_assert_mem_eq(&generated, &retried, sizeof(generated));
	ck_assert_int_eq(unlinkat(stage_fd, "ino_17.meta", 0), 0);
	enabled = generated;
	enabled.metadata.size++;
	ck_assert_int_eq(reffs_v4_inode_encode(&enabled, enabled_bytes,
					       sizeof(enabled_bytes),
					       &enabled_len),
			 0);
	fd = openat(stage_fd, ".ino_17.tmp",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, enabled_bytes, enabled_len),
			 (ssize_t)enabled_len);
	ck_assert_int_eq(close(fd), 0);
	original = retried;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17, &retried,
							&linked),
			 -ESTALE);
	ck_assert(!linked);
	ck_assert_mem_eq(&retried, &original, sizeof(retried));
	ck_assert_int_eq(unlinkat(stage_fd, ".ino_17.tmp", 0), 0);
	ck_assert_int_eq(reffs_v4_inode_encode(&generated, enabled_bytes,
					       sizeof(enabled_bytes),
					       &enabled_len),
			 0);
	fd = openat(stage_fd, ".ino_17.tmp",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, enabled_bytes, enabled_len),
			 (ssize_t)enabled_len);
	ck_assert_int_eq(close(fd), 0);
	linked = false;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17, &retried,
							&linked),
			 0);
	ck_assert(linked);
	ck_assert_mem_eq(&generated, &retried, sizeof(generated));
	ck_assert_int_eq(faccessat(stage_fd, ".ino_17.tmp", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	f.legacy.inode.id_size++;
	put_legacy(&f, sizeof(f.legacy));
	original = retried;
	ck_assert_int_eq(reffs_v4_inode_legacy_stage_at(backend, root_fd,
							stage_fd, 17, &retried,
							&linked),
			 -ESTALE);
	ck_assert(!linked);
	ck_assert_mem_eq(&retried, &original, sizeof(retried));
	f.legacy.inode.id_size--;
	put_legacy(&f, sizeof(f.legacy));
	fd = openat(root_fd, "ino_17.meta", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, after, sizeof(after)), sizeof(after));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_mem_eq(before, after, sizeof(before));
	ck_assert_int_eq(unlinkat(stage_fd, "ino_17.meta", 0), 0);
	ck_assert_int_eq(close(stage_fd), 0);
	ck_assert_int_eq(rmdir(stage), 0);
	ck_assert_int_eq(close(held_fd), 0);
	ck_assert_int_eq(unlinkat(root_fd, "ino_17.meta", 0), 0);
	ck_assert_int_eq(unlinkat(root_fd, "root-identity", 0), 0);
	ck_assert_int_eq(unlinkat(root_fd, "root-backend-id", 0), 0);
	ck_assert_int_eq(close(root_fd), 0);
	ck_assert_int_eq(rmdir(root_path), 0);
	ck_assert_int_eq(rmdir(backend), 0);
	ck_assert_int_eq(rmdir(state), 0);
	f.dirfd = open(f.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f.dirfd, 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(test_invalid_legacy_bytes_refuse_without_output)
{
	struct fixture f;
	int fd;

	fixture_init(&f);
	put_legacy(&f, sizeof(f.legacy) - 1);
	refuses_unchanged(&f, -EBADMSG);
	put_legacy(&f, sizeof(f.legacy));
	fd = openat(f.dirfd, "ino_17.meta", O_WRONLY | O_APPEND | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "x", 1), 1);
	ck_assert_int_eq(close(fd), 0);
	refuses_unchanged(&f, -EBADMSG);
	f.legacy.header.rdh_magic ^= 1;
	put_legacy(&f, sizeof(f.legacy));
	refuses_unchanged(&f, -EBADMSG);
	f.legacy.header.rdh_magic ^= 1;
	f.legacy.header.rdh_version = REFFS_DISK_VERSION_2;
	put_legacy(&f, sizeof(f.legacy));
	refuses_unchanged(&f, -EBADMSG);
	f.legacy.header.rdh_version = REFFS_DISK_VERSION_1;
	f.legacy.inode.id_mode = S_IFDIR | 0700;
	put_legacy(&f, sizeof(f.legacy));
	refuses_unchanged(&f, -EBADMSG);
	f.legacy.inode.id_mode = S_IFREG | 0640;
	f.legacy.inode.id_dacl_count = 1;
	put_legacy(&f, sizeof(f.legacy));
	refuses_unchanged(&f, -EOPNOTSUPP);
	f.legacy.inode.id_dacl_count = 0;
	f.legacy.inode.id_sec_label_len = REFFS_SEC_LABEL_MAX + 1;
	put_legacy(&f, sizeof(f.legacy));
	refuses_unchanged(&f, -EBADMSG);
	f.legacy.inode.id_sec_label_len = 3;
	f.legacy.inode.id_mtime.tv_nsec = 1000000000;
	put_legacy(&f, sizeof(f.legacy));
	refuses_unchanged(&f, -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(test_missing_and_symlink_refuse)
{
	struct fixture f;

	fixture_init(&f);
	refuses_unchanged(&f, -ENOENT);
	ck_assert_int_eq(symlinkat("absent", f.dirfd, "ino_17.meta"), 0);
	refuses_unchanged(&f, -ELOOP);
	fixture_fini(&f);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 legacy inode preview");
	TCase *core = tcase_create("offline");
	SRunner *runner;
	int failed;

	tcase_add_test(core, test_exact_preview_preserves_v1_file);
	tcase_add_test(core, test_preview_stages_separate_preparing_root);
	tcase_add_test(
		core, test_bound_preview_requires_v2_pair_and_native_directory);
	tcase_add_test(core, test_invalid_legacy_bytes_refuse_without_output);
	tcase_add_test(core, test_missing_and_symlink_refuse);
	suite_add_tcase(suite, core);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
