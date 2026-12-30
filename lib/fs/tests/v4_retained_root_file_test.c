/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v4_inode_codec.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_retained_root_file.h"

struct fixture {
	char path[64];
	int dirfd;
	struct reffs_v4_inode_record inode;
	uint8_t manifest[228];
	size_t manifest_length;
	uint8_t current[128];
};

static const char selected_name[] = "manifest-3132333435363738393a3b3c3d3e3f40";
static bool fail_file_sync, fail_directory_sync;
static struct fixture *mutate_inode_on_sync;

static void put_file(int dirfd, const char *name, const uint8_t *bytes,
		     size_t length)
{
	int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
			0600);
	size_t done = 0;

	ck_assert_int_ge(fd, 0);
	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);

		ck_assert_int_gt(n, 0);
		done += (size_t)n;
	}
	ck_assert_int_eq(close(fd), 0);
}

static void put_inode(struct fixture *f)
{
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t length = 0;

	ck_assert_int_eq(reffs_v4_inode_encode(&f->inode, bytes, sizeof(bytes),
					       &length),
			 0);
	put_file(f->dirfd, "inode", bytes, length);
}

int reffs_v4_inode_sync_file(int fd)
{
	if (mutate_inode_on_sync) {
		mutate_inode_on_sync->inode.revision++;
		put_inode(mutate_inode_on_sync);
		mutate_inode_on_sync = NULL;
	}
	if (fail_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_inode_sync_directory(int dirfd)
{
	if (fail_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static void fixture_init(struct fixture *f, uint16_t phase)
{
	struct reffs_v4_retained_manifest *manifest;
	struct reffs_v4_retained_current current = { 0 };
	size_t length = 0;

	memset(f, 0, sizeof(*f));
	fail_file_sync = false;
	fail_directory_sync = false;
	mutate_inode_on_sync = NULL;
	strcpy(f->path, "/tmp/reffs-v4-retained-root-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->path));
	f->dirfd = open(f->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f->dirfd, 0);
	for (size_t i = 0; i < 16; i++) {
		f->inode.store_id[i] = i + 1;
		f->inode.super_id[i] = i + 17;
		f->inode.file_id[i] = i + 33;
		current.manifest_id[i] = i + 49;
	}
	f->inode.inode_no = 17;
	f->inode.revision = 1;
	f->inode.phase = phase;
	f->inode.metadata.nlink = 1;
	f->inode.metadata.mode = S_IFREG | 0600;
	manifest = calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));
	ck_assert_ptr_nonnull(manifest);
	memcpy(manifest->store_id, f->inode.store_id, 16);
	memcpy(manifest->super_id, f->inode.super_id, 16);
	memcpy(manifest->file_id, f->inode.file_id, 16);
	memcpy(manifest->manifest_id, current.manifest_id, 16);
	manifest->inode_no = f->inode.inode_no;
	manifest->sequence = 2;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	manifest->high_water = 1;
	manifest->count = 1;
	manifest->rows[0].visible_id[0] = 1;
	manifest->rows[0].visible_phase = 3;
	ck_assert_int_eq(
		reffs_v4_retained_manifest_encode(manifest, f->manifest,
						  sizeof(f->manifest), &length),
		0);
	ck_assert_uint_eq(length, sizeof(f->manifest));
	f->manifest_length = length;
	memcpy(current.store_id, f->inode.store_id, 16);
	memcpy(current.file_id, f->inode.file_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(f->manifest, sizeof(f->manifest),
				     current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f->current),
			 0);
	free(manifest);
	put_inode(f);
	put_file(f->dirfd, "CURRENT", f->current, sizeof(f->current));
	put_file(f->dirfd, "manifest-1", f->manifest, f->manifest_length);
}

static void fixture_empty(struct fixture *f)
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest));
	struct reffs_v4_retained_current current;

	ck_assert_ptr_nonnull(manifest);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 f->current, sizeof(f->current), &current),
			 0);
	memcpy(manifest->store_id, f->inode.store_id, 16);
	memcpy(manifest->super_id, f->inode.super_id, 16);
	memcpy(manifest->file_id, f->inode.file_id, 16);
	memcpy(manifest->manifest_id, current.manifest_id, 16);
	manifest->inode_no = f->inode.inode_no;
	manifest->sequence = current.sequence;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, f->manifest, sizeof(f->manifest),
				 &f->manifest_length),
			 0);
	ck_assert_uint_eq(f->manifest_length, 156);
	ck_assert_ptr_nonnull(SHA256(f->manifest, f->manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f->current),
			 0);
	put_file(f->dirfd, "CURRENT", f->current, sizeof(f->current));
	put_file(f->dirfd, selected_name, f->manifest, f->manifest_length);
	free(manifest);
}

static void fixture_done(struct fixture *f)
{
	(void)unlinkat(f->dirfd, "inode", 0);
	(void)unlinkat(f->dirfd, "CURRENT", 0);
	(void)unlinkat(f->dirfd, "manifest-1", 0);
	(void)unlinkat(f->dirfd, selected_name, 0);
	ck_assert_int_eq(close(f->dirfd), 0);
	ck_assert_int_eq(rmdir(f->path), 0);
}

static int read_root(struct fixture *f, struct reffs_v4_inode_record *inode,
		     struct reffs_v4_retained_manifest **manifest)
{
	return reffs_v4_retained_root_read_at(
		f->dirfd, "inode", "CURRENT", "manifest-1", f->inode.store_id,
		f->inode.super_id, f->inode.inode_no, 1, inode, manifest);
}

START_TEST(test_preparing_and_enabled_readback)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(manifest->count, 1);
	reffs_v4_retained_manifest_free(manifest);
	manifest = NULL;
	f.inode.phase = REFFS_V4_INODE_ENABLED;
	put_inode(&f);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	reffs_v4_retained_manifest_free(manifest);
	fixture_done(&f);
}
END_TEST

START_TEST(test_empty_root_enable_and_cold_retry)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = false;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 0);
	ck_assert(renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0, &inode,
				 &manifest),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(inode.revision, 2);
	ck_assert_uint_eq(manifest->count, 0);
	reffs_v4_retained_manifest_free(manifest);
	renamed = true;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -EALREADY);
	ck_assert(!renamed);
	fixture_done(&f);
}
END_TEST

START_TEST(test_nonempty_root_refuses_enable)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = true;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1,
				 &renamed),
			 -ENOENT);
	ck_assert(!renamed);
	renamed = true;
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1,
				 &renamed),
			 -EINVAL);
	ck_assert(!renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	fixture_done(&f);
}
END_TEST

START_TEST(test_enable_file_sync_stop_retains_preparing)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = true;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -EIO);
	ck_assert(!renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), 0);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(unlinkat(f.dirfd, "staging", 0), 0);
	fail_file_sync = false;
	fixture_done(&f);
}
END_TEST

START_TEST(test_enable_directory_sync_stop_reports_visible_record)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = false;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -EIO);
	ck_assert(renamed);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	/* Visibility after the injected cut is not a durable success claim. */
	fail_directory_sync = false;
	fixture_done(&f);
}
END_TEST

START_TEST(test_enable_refuses_stale_inode_after_temp_sync)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = true;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	mutate_inode_on_sync = &f;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -ESTALE);
	ck_assert(!renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), 0);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(inode.revision, 2);
	ck_assert_int_eq(unlinkat(f.dirfd, "staging", 0), 0);
	fixture_done(&f);
}
END_TEST

START_TEST(test_current_directed_selection)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	/* An unrelated valid file cannot substitute for CURRENT's target. */
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	put_file(f.dirfd, selected_name, f.manifest, sizeof(f.manifest));
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &manifest),
			 0);
	ck_assert_uint_eq(manifest->sequence, 2);
	reffs_v4_retained_manifest_free(manifest);
	manifest = (void *)0x1;
	inode = before;
	ck_assert_int_eq(unlinkat(f.dirfd, selected_name, 0), 0);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_missing_and_invalid_names_preserve_outputs)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	ck_assert_int_eq(reffs_v4_retained_root_read_at(
				 f.dirfd, "inode", "CURRENT", "../bad",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no, 1, &inode, &manifest),
			 -EINVAL);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -ENOENT);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(unlinkat(f.dirfd, "manifest-1", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -ENOENT);
	put_file(f.dirfd, "manifest-1", f.manifest, sizeof(f.manifest));
	f.inode.phase = REFFS_V4_INODE_ENABLED;
	put_inode(&f);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	ck_assert_int_eq(unlinkat(f.dirfd, "inode", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -ENOENT);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_nonregular_and_damaged_files_refuse)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;
	uint8_t trailing[129];

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(symlinkat("/dev/null", f.dirfd, "CURRENT"), 0);
	ck_assert_int_ne(read_root(&f, &inode, &manifest), 0);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(mkfifoat(f.dirfd, "CURRENT", 0600), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	memcpy(trailing, f.current, sizeof(f.current));
	trailing[128] = 0;
	put_file(f.dirfd, "CURRENT", trailing, sizeof(trailing));
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	f.manifest[227] ^= 1;
	put_file(f.dirfd, "manifest-1", f.manifest, sizeof(f.manifest));
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_identity_and_row_bound_refuse)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	ck_assert_int_eq(reffs_v4_retained_root_read_at(
				 f.dirfd, "inode", "CURRENT", "manifest-1",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no + 1, 1, &inode, &manifest),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_retained_root_read_at(
				 f.dirfd, "inode", "CURRENT", "manifest-1",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no, 0, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4-retained-root-file");
	TCase *cases = tcase_create("readback");
	SRunner *runner;
	int failures;

	tcase_add_test(cases, test_preparing_and_enabled_readback);
	tcase_add_test(cases, test_current_directed_selection);
	tcase_add_test(cases, test_missing_and_invalid_names_preserve_outputs);
	tcase_add_test(cases, test_nonregular_and_damaged_files_refuse);
	tcase_add_test(cases, test_identity_and_row_bound_refuse);
	tcase_add_test(cases, test_empty_root_enable_and_cold_retry);
	tcase_add_test(cases, test_nonempty_root_refuses_enable);
	tcase_add_test(cases, test_enable_file_sync_stop_retains_preparing);
	tcase_add_test(cases,
		       test_enable_directory_sync_stop_reports_visible_record);
	tcase_add_test(cases, test_enable_refuses_stale_inode_after_temp_sync);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
