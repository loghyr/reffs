/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

/*
 * Backend composition tests.
 *
 * Verify that reffs_backend_compose() correctly assembles md + data
 * function pointers, enforces constraints, and that the composed
 * inode_free cleans up both metadata and data files.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>

#include "reffs/backend.h"
#include "reffs/data_block.h"
#include "reffs/dirent.h"
#include "reffs/fs.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/super_block.h"
#include "reffs/v4_inode_codec.h"
#include "fs_test_harness.h"
#include "nfsv42_xdr.h"

static char state_dir[] = "/tmp/reffs-compose-XXXXXX";

static void compose_setup(void)
{
	fs_test_setup();
	ck_assert_ptr_nonnull(mkdtemp(state_dir));
}

static void compose_teardown(void)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", state_dir);
	system(cmd);
	strcpy(state_dir, "/tmp/reffs-compose-XXXXXX");

	fs_test_teardown();
}

/* ------------------------------------------------------------------ */
/* Composition constraint tests                                        */
/* ------------------------------------------------------------------ */

START_TEST(test_compose_ram_ram)
{
	struct reffs_storage_ops *ops =
		reffs_backend_compose(REFFS_MD_RAM, REFFS_DATA_RAM);
	struct data_block db = { .db_ops = ops };
	struct super_block sb = { .sb_ops = ops };
	struct inode inode = { .i_sb = &sb, .i_mode = S_IFREG | 0644 };

	ck_assert_ptr_nonnull(ops);
	ck_assert(ops->sb_alloc != NULL);
	ck_assert(ops->db_alloc != NULL);
	ck_assert(ops->db_read != NULL);
	ck_assert(ops->db_write != NULL);
	ck_assert(ops->db_free != NULL);
	ck_assert(ops->db_get_fd != NULL);
	ck_assert(ops->inode_free != NULL);
	ck_assert_int_eq(ops->type, REFFS_STORAGE_RAM);
	ck_assert(ops->db_sync == NULL);
	ck_assert_int_eq(data_block_sync(&db), -EOPNOTSUPP);
	ck_assert_int_eq(data_block_sync(NULL), -EINVAL);
	ck_assert(ops->inode_sync_checked == NULL);
	ck_assert_int_eq(inode_sync_to_disk_checked(&inode, NULL), -EOPNOTSUPP);
	ck_assert_int_eq(inode_sync_to_disk_checked(NULL, NULL), -EINVAL);

	reffs_backend_free_ops(ops);
}
END_TEST

START_TEST(test_compose_posix_posix)
{
	struct reffs_storage_ops *ops =
		reffs_backend_compose(REFFS_MD_POSIX, REFFS_DATA_POSIX);

	ck_assert_ptr_nonnull(ops);
	ck_assert(ops->sb_alloc != NULL);
	ck_assert(ops->sb_free != NULL);
	ck_assert(ops->inode_alloc != NULL);
	ck_assert(ops->inode_free != NULL);
	ck_assert(ops->inode_sync != NULL);
	ck_assert(ops->inode_sync_checked != NULL);
	ck_assert(ops->dir_sync != NULL);
	ck_assert(ops->db_alloc != NULL);
	ck_assert(ops->db_read != NULL);
	ck_assert(ops->db_write != NULL);
	ck_assert(ops->db_get_fd != NULL);
	ck_assert(ops->db_sync != NULL);
	ck_assert_int_eq(ops->type, REFFS_STORAGE_POSIX);

	reffs_backend_free_ops(ops);
}
END_TEST

START_TEST(test_compose_ram_posix_rejected)
{
	/* RAM md + POSIX data violates the constraint */
	struct reffs_storage_ops *ops =
		reffs_backend_compose(REFFS_MD_RAM, REFFS_DATA_POSIX);
	ck_assert_ptr_null(ops);
}
END_TEST

START_TEST(test_compose_posix_ram_rejected)
{
	/* POSIX md + RAM data violates the constraint */
	struct reffs_storage_ops *ops =
		reffs_backend_compose(REFFS_MD_POSIX, REFFS_DATA_RAM);
	ck_assert_ptr_null(ops);
}
END_TEST

START_TEST(test_super_block_selected_data_axis)
{
	struct super_block *sb;
	const struct reffs_storage_ops *selected_ops;

	sb = super_block_alloc(240, "/compose_axis_ram", REFFS_STORAGE_RAM,
			       NULL);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(sb->sb_md_type, REFFS_MD_RAM);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_RAM);
	ck_assert_int_eq(super_block_set_data_axis(sb, REFFS_DATA_PROXY), 0);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_PROXY);
	selected_ops = sb->sb_ops;
	ck_assert_int_eq(super_block_set_data_axis(sb, REFFS_DATA_POSIX),
			 -EINVAL);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_PROXY);
	ck_assert_ptr_eq(sb->sb_ops, selected_ops);
	super_block_put(sb);

	sb = super_block_alloc(241, "/compose_axis_posix", REFFS_STORAGE_POSIX,
			       state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(sb->sb_md_type, REFFS_MD_POSIX);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_POSIX);
	selected_ops = sb->sb_ops;
	ck_assert_int_eq(super_block_set_data_axis(sb, REFFS_DATA_PROXY),
			 -EINVAL);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_POSIX);
	ck_assert_ptr_eq(sb->sb_ops, selected_ops);
	super_block_put(sb);

#ifdef HAVE_ROCKSDB
	sb = super_block_alloc(242, "/compose_axis_rocksdb",
			       REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(sb->sb_md_type, REFFS_MD_ROCKSDB);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_POSIX);
	selected_ops = sb->sb_ops;
	ck_assert_int_eq(super_block_set_data_axis(sb, REFFS_DATA_RAM),
			 -EINVAL);
	ck_assert_int_eq(sb->sb_data_type, REFFS_DATA_POSIX);
	ck_assert_ptr_eq(sb->sb_ops, selected_ops);
	super_block_put(sb);
#endif
}
END_TEST

/* ------------------------------------------------------------------ */
/* Functional round-trip tests                                         */
/* ------------------------------------------------------------------ */

START_TEST(test_compose_posix_inode_roundtrip)
{
	/*
	 * Create a POSIX-backed sb via super_block_alloc (which uses
	 * the composer), write an inode, sync, and verify the .meta
	 * file exists on disk.
	 */
	struct super_block *sb = super_block_alloc(
		200, "/compose_test", REFFS_STORAGE_POSIX, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* The root inode should have been synced to disk */
	struct inode *root = sb->sb_dirent->rd_inode;
	ck_assert_ptr_nonnull(root);

	inode_sync_to_disk(root);

	/* Verify .meta file exists */
	char path[512];
	snprintf(path, sizeof(path), "%s/sb_200/ino_%lu.meta", state_dir,
		 (unsigned long)root->i_ino);
	ck_assert_int_eq(access(path, F_OK), 0);

	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_compose_posix_chunked_flag_reload)
{
	struct super_block *sb = super_block_alloc(
		205, "/compose_chunked", REFFS_STORAGE_POSIX, state_dir);
	struct inode *inode, *loaded;
	uint64_t ino;
	bool renamed = false;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT |
			       INODE_IS_CHUNKED_DATA_FILE;
	ck_assert_int_eq(inode_chunked_state(inode), INODE_CHUNKED_YES);
	ino = inode->i_ino;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	inode_active_put(inode);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 1);
	super_block_evict_inodes(sb, 1);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 0);
	loaded = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_int_eq(inode_chunked_state(loaded), INODE_CHUNKED_YES);
	inode_active_put(loaded);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_compose_posix_v4_inode_refused_without_replacement)
{
	struct reffs_v4_inode_record record = {
		.store_id = { 1 },
		.super_id = { 2 },
		.file_id = { 3 },
		.inode_no = 17,
		.revision = 2,
		.phase = REFFS_V4_INODE_ENABLED,
		.metadata = { .nlink = 1,
			      .mode = S_IFREG | 0640,
			      .attr_flags = INODE_CHUNKED_ATTR_PRESENT |
					    INODE_IS_CHUNKED_DATA_FILE },
	};
	struct super_block *sb = super_block_alloc(
		206, "/compose_v4_refusal", REFFS_STORAGE_POSIX, state_dir);
	uint8_t encoded[REFFS_V4_INODE_MAX_LEN], readback[sizeof(encoded)];
	char path[512];
	size_t length = 0, done = 0;
	int fd, n;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(reffs_v4_inode_encode(&record, encoded,
					       sizeof(encoded), &length),
			 0);
	n = snprintf(path, sizeof(path), "%s/sb_206/ino_17.meta", state_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	while (done < length) {
		ssize_t n = write(fd, encoded + done, length - done);
		ck_assert_int_gt(n, 0);
		done += (size_t)n;
	}
	ck_assert_int_eq(close(fd), 0);
	ck_assert_ptr_null(inode_alloc(sb, record.inode_no));
	fd = open(path, O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	done = 0;
	while (done < length) {
		ssize_t got = read(fd, readback + done, length - done);
		ck_assert_int_gt(got, 0);
		done += (size_t)got;
	}
	ck_assert_mem_eq(readback, encoded, length);
	ck_assert_int_eq(read(fd, readback, 1), 0);
	ck_assert_int_eq(close(fd), 0);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_compose_posix_checked_layout_sync)
{
	struct super_block *sb = super_block_alloc(
		204, "/compose_layout", REFFS_STORAGE_POSIX, state_dir);
	struct layout_segments *lss;
	struct layout_segment seg = {
		.ls_stripe_unit = 4096,
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32,
	};
	struct inode *inode;
	struct reffs_disk_header hdr;
	struct layout_segment_disk saved;
	char path[512];
	uint32_t count;
	uint64_t gen;
	bool renamed;
	FILE *file;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	lss = layout_segments_alloc();
	ck_assert_ptr_nonnull(lss);
	seg.ls_files = calloc(1, sizeof(*seg.ls_files));
	ck_assert_ptr_nonnull(seg.ls_files);
	seg.ls_files[0].ldf_dstore_id = 7;
	seg.ls_files[0].ldf_fh_len = 4;
	memcpy(seg.ls_files[0].ldf_fh, "fh07", 4);
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode->i_layout_segments = lss;

	renamed = false;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	ck_assert(renamed);
	snprintf(path, sizeof(path), "%s/sb_204/ino_%lu.layouts", state_dir,
		 (unsigned long)inode->i_ino);
	file = fopen(path, "rb");
	ck_assert_ptr_nonnull(file);
	ck_assert_int_eq(fread(&hdr, 1, sizeof(hdr), file), sizeof(hdr));
	ck_assert_int_eq(fread(&count, 1, sizeof(count), file), sizeof(count));
	ck_assert_int_eq(fread(&gen, 1, sizeof(gen), file), sizeof(gen));
	ck_assert_int_eq(fread(&saved, 1, sizeof(saved), file), sizeof(saved));
	ck_assert_int_eq(fclose(file), 0);
	ck_assert_uint_eq(hdr.rdh_magic, REFFS_DISK_MAGIC_LAY);
	ck_assert_uint_eq(hdr.rdh_version, REFFS_DISK_VERSION_1);
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(saved.ls_stripe_unit, 4096);
	ck_assert_uint_eq(saved.ls_nfiles, 1);
	if (getenv("REFFS_V1_POSIX_CAPTURE")) {
		FILE *in = fopen(path, "rb");
		FILE *out = fopen(getenv("REFFS_V1_POSIX_CAPTURE"), "wbx");
		char bytes[4096];
		size_t n;

		ck_assert_ptr_nonnull(in);
		ck_assert_ptr_nonnull(out);
		while ((n = fread(bytes, 1, sizeof(bytes), in)) != 0)
			ck_assert_int_eq(fwrite(bytes, 1, n, out), n);
		ck_assert(feof(in));
		ck_assert_int_eq(fclose(in), 0);
		ck_assert_int_eq(fclose(out), 0);
	}

	/* A layout-open failure must be returned even after metadata saved. */
	char tmp_path[600];

	ck_assert_int_lt(snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%lu",
				  path, (unsigned long)pthread_self()),
			 sizeof(tmp_path));
	ck_assert_int_eq(mkdir(tmp_path, 0700), 0);
	renamed = false;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), -EISDIR);
	ck_assert(renamed);
	ck_assert_int_eq(rmdir(tmp_path), 0);

	seg.ls_files[0].ldf_fh_len = LAYOUT_SEG_MAX_FH + 1;
	renamed = false;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), -EINVAL);
	ck_assert(renamed); /* metadata rename preceded layout refusal */
	file = fopen(path, "rb");
	ck_assert_ptr_nonnull(file);
	ck_assert_int_eq(
		fseek(file,
		      sizeof(hdr) + sizeof(count) + sizeof(gen) + sizeof(saved),
		      SEEK_SET),
		0);
	struct layout_data_file_disk saved_file;

	ck_assert_int_eq(fread(&saved_file, 1, sizeof(saved_file), file),
			 sizeof(saved_file));
	ck_assert_int_eq(fclose(file), 0);
	ck_assert_uint_eq(saved_file.ldf_fh_len, 4);
	ck_assert_int_eq(memcmp(saved_file.ldf_fh, "fh07", 4), 0);
	seg.ls_files[0].ldf_fh_len = 4;
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_compose_posix_data_roundtrip)
{
	/*
	 * Create a POSIX-backed sb, allocate a data block, write data,
	 * read it back, and verify the fd is valid.
	 */
	struct super_block *sb = super_block_alloc(
		201, "/compose_data", REFFS_STORAGE_POSIX, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* Create a regular file inode */
	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_size = 123;
	bool renamed = false;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	ck_assert(renamed);
	char meta_path[512], meta_dir[512], moved_meta_dir[512];
	snprintf(meta_path, sizeof(meta_path), "%s/sb_201/ino_%lu.meta",
		 state_dir, (unsigned long)inode->i_ino);
	ck_assert_int_eq(access(meta_path, F_OK), 0);
	struct {
		struct reffs_disk_header hdr;
		struct inode_disk id;
	} saved;
	FILE *meta = fopen(meta_path, "rb");
	ck_assert_ptr_nonnull(meta);
	ck_assert_int_eq(fread(&saved, 1, sizeof(saved), meta), sizeof(saved));
	ck_assert_int_eq(fclose(meta), 0);
	ck_assert_uint_eq(saved.hdr.rdh_magic, REFFS_DISK_MAGIC_META);
	ck_assert_uint_eq(saved.id.id_size, 123);
	snprintf(meta_dir, sizeof(meta_dir), "%s/sb_201", state_dir);
	snprintf(moved_meta_dir, sizeof(moved_meta_dir), "%s/sb_201.hidden",
		 state_dir);
	ck_assert_int_eq(rename(meta_dir, moved_meta_dir), 0);
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), -ENOENT);
	ck_assert(!renamed);
	ck_assert_int_eq(rename(moved_meta_dir, meta_dir), 0);
	meta = fopen(meta_path, "rb");
	ck_assert_ptr_nonnull(meta);
	ck_assert_int_eq(fread(&saved, 1, sizeof(saved), meta), sizeof(saved));
	ck_assert_int_eq(fclose(meta), 0);
	ck_assert_uint_eq(saved.id.id_size, 123);

	/* Allocate a data block */
	const char *test_data = "hello composition";
	size_t data_len = strlen(test_data);
	struct data_block *db = data_block_alloc(inode, test_data, data_len, 0);
	ck_assert_ptr_nonnull(db);

	/* Verify fd is valid (POSIX data backend) */
	int fd = data_block_get_fd(db);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(data_block_sync(db), 0);
	char dirpath[512], moved[512];
	snprintf(dirpath, sizeof(dirpath), "%s/sb_201", state_dir);
	snprintf(moved, sizeof(moved), "%s/sb_201.moved", state_dir);
	ck_assert_int_eq(rename(dirpath, moved), 0);
	ck_assert_int_eq(data_block_sync(db), -ENOENT);
	ck_assert_int_eq(rename(moved, dirpath), 0);
	/* A released descriptor is reopened before a later sync. */
	sb->sb_ops->db_release_resources(db);
	ck_assert_int_eq(data_block_sync(db), 0);

	/* Read back */
	char buf[64] = { 0 };
	ssize_t nread = data_block_read(db, buf, data_len, 0);
	ck_assert_int_eq(nread, (ssize_t)data_len);
	ck_assert_str_eq(buf, test_data);

	char path[512];
	snprintf(path, sizeof(path), "%s/sb_201/ino_%lu.dat", state_dir,
		 (unsigned long)inode->i_ino);
	sb->sb_ops->db_release_resources(db);
	ck_assert_int_eq(unlink(path), 0);
	ck_assert_int_eq(data_block_sync(db), -ENOENT);

	data_block_put(db);
	inode->i_db = NULL;
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_compose_inode_free_cleans_both)
{
	/*
	 * Create a POSIX-backed sb, create an inode with both .meta
	 * and .dat files, then trigger inode_free and verify BOTH
	 * files are removed.
	 */
	struct super_block *sb = super_block_alloc(
		202, "/compose_clean", REFFS_STORAGE_POSIX, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* Create a file inode */
	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;

	uint64_t ino = inode->i_ino;

	/* Sync metadata to create .meta file */
	inode_sync_to_disk(inode);

	/* Create data file via data_block_alloc */
	const char *test_data = "cleanup test";
	struct data_block *db =
		data_block_alloc(inode, test_data, strlen(test_data), 0);
	ck_assert_ptr_nonnull(db);

	/* Verify both files exist */
	char meta_path[512], dat_path[512];
	snprintf(meta_path, sizeof(meta_path), "%s/sb_202/ino_%lu.meta",
		 state_dir, (unsigned long)ino);
	snprintf(dat_path, sizeof(dat_path), "%s/sb_202/ino_%lu.dat", state_dir,
		 (unsigned long)ino);

	ck_assert_int_eq(access(meta_path, F_OK), 0);
	ck_assert_int_eq(access(dat_path, F_OK), 0);

	/* Free the data block first (closes fd) */
	data_block_put(db);
	inode->i_db = NULL;

	/*
	 * Call inode_free directly -- the composed wrapper should
	 * clean up both .meta (md) and .dat (data).
	 */
	sb->sb_ops->inode_free(inode);

	/* Both files should be gone */
	ck_assert_int_ne(access(meta_path, F_OK), 0);
	ck_assert_int_ne(access(dat_path, F_OK), 0);

	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_posix_data_no_stale_on_reuse)
{
	/*
	 * Regression test for the O_TRUNC fix in posix_data_db_alloc.
	 *
	 * When an inode number is reused (e.g., after a crash), the .dat
	 * file from the previous inode may still exist with larger content.
	 * posix_data_db_alloc must open with O_TRUNC when size > 0 so the
	 * new inode starts with a clean file.
	 */
	struct super_block *sb = super_block_alloc(
		203, "/compose_stale", REFFS_STORAGE_POSIX, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* Alloc a file inode; record the ino for path construction */
	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;

	uint64_t ino = inode->i_ino;

	/* Create a data block so the sb_203/ directory is created */
	const char *seed = "x";
	struct data_block *db = data_block_alloc(inode, seed, 1, 0);
	ck_assert_ptr_nonnull(db);
	data_block_put(db);
	inode->i_db = NULL;

	/* Overwrite the .dat file with 8 KB of stale bytes */
	char dat_path[512];
	snprintf(dat_path, sizeof(dat_path), "%s/sb_203/ino_%lu.dat", state_dir,
		 (unsigned long)ino);

	{
		uint8_t stale[8192];
		memset(stale, 0xAB, sizeof(stale));
		FILE *f = fopen(dat_path, "wb");
		ck_assert_ptr_nonnull(f);
		ck_assert_int_eq((int)fwrite(stale, 1, sizeof(stale), f),
				 (int)sizeof(stale));
		fclose(f);
	}

	/* Re-allocate with 4 bytes -- O_TRUNC must truncate the stale file */
	db = data_block_alloc(inode, "abcd", 4, 0);
	ck_assert_ptr_nonnull(db);

	int fd = data_block_get_fd(db);
	ck_assert_int_ge(fd, 0);

	struct stat st;
	ck_assert_int_eq(fstat(fd, &st), 0);
	ck_assert_int_eq((int)st.st_size, 4);

	data_block_put(db);
	inode->i_db = NULL;
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

static Suite *compose_suite(void)
{
	Suite *s = suite_create("backend_composition");
	TCase *tc;

	tc = tcase_create("constraints");
	tcase_add_checked_fixture(tc, compose_setup, compose_teardown);
	tcase_add_test(tc, test_compose_ram_ram);
	tcase_add_test(tc, test_compose_posix_posix);
	tcase_add_test(tc, test_compose_ram_posix_rejected);
	tcase_add_test(tc, test_compose_posix_ram_rejected);
	tcase_add_test(tc, test_super_block_selected_data_axis);
	suite_add_tcase(s, tc);

	tc = tcase_create("functional");
	tcase_add_checked_fixture(tc, compose_setup, compose_teardown);
	tcase_add_test(tc, test_compose_posix_inode_roundtrip);
	tcase_add_test(tc, test_compose_posix_chunked_flag_reload);
	tcase_add_test(tc,
		       test_compose_posix_v4_inode_refused_without_replacement);
	tcase_add_test(tc, test_compose_posix_checked_layout_sync);
	tcase_add_test(tc, test_compose_posix_data_roundtrip);
	tcase_add_test(tc, test_compose_inode_free_cleans_both);
	tcase_add_test(tc, test_posix_data_no_stale_on_reuse);
	suite_add_tcase(s, tc);

	return s;
}

int main(void)
{
	int nfailed;
	Suite *s = compose_suite();
	SRunner *sr = srunner_create(s);

	srunner_run_all(sr, CK_NORMAL);
	nfailed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return nfailed ? 1 : 0;
}
