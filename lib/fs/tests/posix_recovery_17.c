/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <check.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "posix_recovery.h"
#include "reffs/backend.h"
#include "reffs/fs.h"
#include "reffs/test.h"

static void write_layout(struct test_context *ctx, uint64_t ino,
			 uint32_t version, uint32_t count, bool trailing,
			 bool short_record)
{
	char path[PATH_MAX];
	int n = snprintf(path, sizeof(path), "%s/sb_1/ino_%" PRIu64 ".layouts",
			 ctx->backend_path, ino);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ck_assert_int_ge(fd, 0);
	struct reffs_disk_header hdr = {
		.rdh_magic = REFFS_DISK_MAGIC_LAY,
		.rdh_version = version,
	};
	ck_assert_int_eq(write(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_int_eq(write(fd, &count, sizeof(count)), sizeof(count));
	if (!short_record) {
		uint64_t gen = 7;
		ck_assert_int_eq(write(fd, &gen, sizeof(gen)), sizeof(gen));
	}
	if (trailing) {
		uint8_t extra = 0x5a;
		ck_assert_int_eq(write(fd, &extra, sizeof(extra)),
				 sizeof(extra));
	}
	ck_assert_int_eq(close(fd), 0);
}

static void write_root_meta(struct test_context *ctx)
{
	struct inode_disk root = { 0 };
	root.id_mode = S_IFDIR | 0755;
	root.id_nlink = 2;
	ck_assert_int_eq(test_write_meta(ctx, 1, &root), 0);
}

START_TEST(test_missing_layout_is_valid)
{
	struct test_context ctx;
	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	ck_assert_int_eq(reffs_fs_recover(ctx.sb), 0);
	ck_assert_ptr_null(ctx.sb->sb_dirent->rd_inode->i_layout_segments);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_present_layout_errors_reach_recovery)
{
	struct test_context ctx;
	ck_assert_int_eq(test_setup(&ctx), 0);
	struct inode_disk root = { 0 };
	root.id_mode = S_IFDIR | 0755;
	root.id_nlink = 0; /* failed decoding must not turn into unlink */
	ck_assert_int_eq(test_write_meta(&ctx, 1, &root), 0);
	write_layout(&ctx, 1, REFFS_DISK_VERSION_1, 0, false, true);
	ck_assert_int_lt(reffs_fs_recover(ctx.sb), 0);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_root_create_error_clears_dirent)
{
	struct test_context ctx;
	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	write_layout(&ctx, 1, REFFS_DISK_VERSION_1, 0, false, true);
	struct super_block *fresh = super_block_alloc(SUPER_BLOCK_ROOT_ID, "/",
						      REFFS_STORAGE_POSIX,
						      ctx.backend_path);
	ck_assert_ptr_nonnull(fresh);
	ck_assert_int_lt(super_block_dirent_create(fresh, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_ptr_null(fresh->sb_dirent);
	super_block_put(fresh);
	rcu_barrier();
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/sb_1/ino_1.layouts", ctx.backend_path);
	ck_assert_int_eq(access(path, F_OK), 0);
	snprintf(path, sizeof(path), "%s/sb_1/ino_1.meta", ctx.backend_path);
	ck_assert_int_eq(access(path, F_OK), 0);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_unsupported_layout_version_reaches_recovery)
{
	struct test_context ctx;
	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	/* V2 is now supported; use a value outside both known formats. */
	write_layout(&ctx, 1, UINT32_MAX, 0, false, false);
	ck_assert_int_eq(reffs_fs_recover(ctx.sb), -EOPNOTSUPP);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_inode_v1_trailing_byte_reaches_recovery)
{
	struct test_context ctx;
	char path[PATH_MAX];
	struct stat before, after;
	uint8_t extra = 0x5a;
	int n, fd;

	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	n = snprintf(path, sizeof(path), "%s/sb_1/ino_1.meta",
		     ctx.backend_path);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	fd = open(path, O_WRONLY | O_APPEND);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, &extra, sizeof(extra)), sizeof(extra));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_fs_recover(ctx.sb), -EINVAL);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_int_eq(after.st_size, before.st_size + 1);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_inode_v1_short_record_keeps_io_refusal)
{
	struct test_context ctx;
	char path[PATH_MAX];
	struct stat before, after;
	int n, fd;

	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	n = snprintf(path, sizeof(path), "%s/sb_1/ino_1.meta",
		     ctx.backend_path);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	fd = open(path, O_WRONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(ftruncate(fd, before.st_size - 1), 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_fs_recover(ctx.sb), -EIO);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_int_eq(after.st_size, before.st_size - 1);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_inode_new_version_reaches_recovery)
{
	struct test_context ctx;
	char path[PATH_MAX];
	struct reffs_disk_header hdr = {
		.rdh_magic = REFFS_DISK_MAGIC_META,
		.rdh_version = REFFS_DISK_VERSION_2,
	};
	int n, fd;

	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	n = snprintf(path, sizeof(path), "%s/sb_1/ino_1.meta",
		     ctx.backend_path);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	fd = open(path, O_WRONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &hdr, sizeof(hdr), 0), sizeof(hdr));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_fs_recover(ctx.sb), -EOPNOTSUPP);
	ck_assert_int_eq(access(path, F_OK), 0);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_layout_trailing_bytes_are_rejected)
{
	struct test_context ctx;
	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	write_layout(&ctx, 1, REFFS_DISK_VERSION_1, 0, true, false);
	ck_assert_int_eq(reffs_fs_recover(ctx.sb), -EINVAL);
	test_teardown(&ctx);
}
END_TEST

START_TEST(test_descendant_layout_error_reaches_recovery)
{
	struct test_context ctx;
	ck_assert_int_eq(test_setup(&ctx), 0);
	write_root_meta(&ctx);
	struct inode_disk file = { 0 };
	file.id_mode = S_IFREG | 0644;
	file.id_nlink = 1;
	ck_assert_int_eq(test_write_meta(&ctx, 2, &file), 0);
	int fd;
	ck_assert_int_eq(test_write_dir_header(&ctx, 1, 3, &fd), 0);
	ck_assert_int_eq(test_write_dir_entry(fd, 2, 2, "child"), 0);
	ck_assert_int_eq(close(fd), 0);
	write_layout(&ctx, 2, REFFS_DISK_VERSION_1, UINT32_MAX, false, false);
	ck_assert_int_lt(reffs_fs_recover(ctx.sb), 0);
	test_teardown(&ctx);
}
END_TEST

Suite *recovery_suite(void)
{
	Suite *s = suite_create("POSIX Recovery 17: retained layout errors");
	TCase *tc = tcase_create("layout");
	tcase_add_test(tc, test_missing_layout_is_valid);
	tcase_add_test(tc, test_present_layout_errors_reach_recovery);
	tcase_add_test(tc, test_root_create_error_clears_dirent);
	tcase_add_test(tc, test_unsupported_layout_version_reaches_recovery);
	tcase_add_test(tc, test_inode_v1_trailing_byte_reaches_recovery);
	tcase_add_test(tc, test_inode_v1_short_record_keeps_io_refusal);
	tcase_add_test(tc, test_inode_new_version_reaches_recovery);
	tcase_add_test(tc, test_layout_trailing_bytes_are_rejected);
	tcase_add_test(tc, test_descendant_layout_error_reaches_recovery);
	suite_add_tcase(s, tc);
	return s;
}

int main(void)
{
	return fs_test_run(recovery_suite());
}
