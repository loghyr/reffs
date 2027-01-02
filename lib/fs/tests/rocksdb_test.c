/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

/*
 * RocksDB backend unit tests.
 *
 * Tests the RocksDB metadata backend (per-sb database) and the
 * RocksDB namespace database (server-wide persistence).  Exercises
 * inode/dir/symlink round-trips, recovery, composed inode_free
 * cleanup, and namespace server_state + client persistence.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <rocksdb/c.h>

#include <check.h>

/*
 * RocksDB's Arena calls malloc_usable_size() on pointers from its
 * own internal allocator.  When our binary has ASAN but the system
 * librocksdb.so does not, ASAN aborts because it doesn't own the
 * pointer.
 *
 * check_malloc_usable_size=0 disables only the malloc_usable_size
 * ownership check -- all other ASAN detection remains active.
 * ci-sec builds RocksDB from source with ASAN for full coverage.
 */
#ifdef ASAN_ENABLED
const char *__asan_default_options(void)
{
	return "check_malloc_usable_size=0";
}
#endif

#include "reffs/backend.h"
#include "reffs/coding_spec.h"
#include "reffs/data_block.h"
#include "reffs/dirent.h"
#include "reffs/fs.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/persist_ops.h"
#include "reffs/server_persist.h"
#include "reffs/sb_registry.h"
#include "reffs/client_persist.h"
#include "reffs/super_block.h"
#include "reffs/v4_rocksdb_probe.h"
#include "reffs/v4_inode_codec.h"
#include "fs_test_harness.h"
#include "nfsv42_xdr.h"
#include "../../backends/rocksdb_keys.h"

static char state_dir[PATH_MAX];

static void put_layout_value(uint64_t sb_id, uint64_t ino, const void *bytes,
			     size_t len)
{
	const char *names[] = { "default",  "inodes",  "dirs",
				"symlinks", "layouts", "chunks" };
	rocksdb_column_family_handle_t *handles[6] = { 0 };
	const rocksdb_options_t *cf_opts[6];
	rocksdb_options_t *opts = rocksdb_options_create();
	for (size_t i = 0; i < 6; i++)
		cf_opts[i] = opts;
	char path[512];
	snprintf(path, sizeof(path), "%s/sb_%lu/md.rocksdb", state_dir,
		 (unsigned long)sb_id);
	char *err = NULL;
	rocksdb_t *db = rocksdb_open_column_families(opts, path, 6, names,
						     cf_opts, handles, &err);
	if (err)
		fprintf(stderr, "RocksDB fixture open failed: %s\n", err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	uint8_t key[ROCKSDB_KEY_LAY_SIZE];
	size_t klen = rocksdb_key_lay(key, ino);
	rocksdb_writeoptions_t *wopts = rocksdb_writeoptions_create();
	rocksdb_writeoptions_set_sync(wopts, 1);
	rocksdb_put_cf(db, wopts, handles[4], (const char *)key, klen, bytes,
		       len, &err);
	ck_assert_ptr_null(err);
	rocksdb_writeoptions_destroy(wopts);
	for (size_t i = 0; i < 6; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_options_destroy(opts);
}

/* Read or replace one test inode value while the backend is closed. */
static char *inode_value(uint64_t sb_id, uint64_t ino, size_t *len,
			 const void *replacement, size_t replacement_len)
{
	const char *names[] = { "default",  "inodes",  "dirs",
				"symlinks", "layouts", "chunks" };
	rocksdb_column_family_handle_t *handles[6] = { 0 };
	const rocksdb_options_t *cf_opts[6];
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();
	rocksdb_writeoptions_t *wopts = rocksdb_writeoptions_create();
	uint8_t key[ROCKSDB_KEY_INO_SIZE];
	char path[512], *err = NULL, *value;
	size_t klen = rocksdb_key_ino(key, ino);
	int n;

	for (size_t i = 0; i < 6; i++)
		cf_opts[i] = opts;
	n = snprintf(path, sizeof(path), "%s/sb_%lu/md.rocksdb", state_dir,
		     (unsigned long)sb_id);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	rocksdb_t *db = rocksdb_open_column_families(opts, path, 6, names,
						     cf_opts, handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	if (replacement) {
		rocksdb_writeoptions_set_sync(wopts, 1);
		rocksdb_put_cf(db, wopts, handles[1], (const char *)key, klen,
			       replacement, replacement_len, &err);
		ck_assert_ptr_null(err);
	}
	value = rocksdb_get_cf(db, ropts, handles[1], (const char *)key, klen,
			       len, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(value);
	rocksdb_writeoptions_destroy(wopts);
	rocksdb_readoptions_destroy(ropts);
	for (size_t i = 0; i < 6; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_options_destroy(opts);
	return value;
}

static void assert_layout_value_preserved(uint64_t sb_id, uint64_t ino,
					  const void *bytes, size_t len)
{
	const char *names[] = { "default",  "inodes",  "dirs",
				"symlinks", "layouts", "chunks" };
	rocksdb_column_family_handle_t *handles[6] = { 0 };
	const rocksdb_options_t *cf_opts[6];
	rocksdb_options_t *opts = rocksdb_options_create();
	for (size_t i = 0; i < 6; i++)
		cf_opts[i] = opts;
	char path[512];
	snprintf(path, sizeof(path), "%s/sb_%lu/md.rocksdb", state_dir,
		 (unsigned long)sb_id);
	char *err = NULL;
	rocksdb_t *db = rocksdb_open_column_families(opts, path, 6, names,
						     cf_opts, handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	uint8_t key[ROCKSDB_KEY_LAY_SIZE];
	size_t klen = rocksdb_key_lay(key, ino);
	size_t vlen = 0;
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();
	char *val = rocksdb_get_cf(db, ropts, handles[4], (const char *)key,
				   klen, &vlen, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(val);
	ck_assert_uint_eq(vlen, len);
	ck_assert_int_eq(memcmp(val, bytes, len), 0);
	rocksdb_free(val);
	rocksdb_readoptions_destroy(ropts);
	for (size_t i = 0; i < 6; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_options_destroy(opts);
}

static char *read_layout_value(uint64_t sb_id, uint64_t ino, size_t *len)
{
	const char *names[] = { "default",  "inodes",  "dirs",
				"symlinks", "layouts", "chunks" };
	rocksdb_column_family_handle_t *handles[6] = { 0 };
	const rocksdb_options_t *cf_opts[6];
	rocksdb_options_t *opts = rocksdb_options_create();
	char path[512];
	char *err = NULL, *val;

	for (size_t i = 0; i < 6; i++)
		cf_opts[i] = opts;
	snprintf(path, sizeof(path), "%s/sb_%lu/md.rocksdb", state_dir,
		 (unsigned long)sb_id);
	rocksdb_t *db = rocksdb_open_for_read_only_column_families(
		opts, path, 6, names, cf_opts, handles, 0, &err);
	if (err)
		fprintf(stderr, "RocksDB fixture read open failed: %s\n", err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	uint8_t key[ROCKSDB_KEY_LAY_SIZE];
	size_t klen = rocksdb_key_lay(key, ino);
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();

	val = rocksdb_get_cf(db, ropts, handles[4], (const char *)key, klen,
			     len, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(val);
	rocksdb_readoptions_destroy(ropts);
	for (size_t i = 0; i < 6; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_options_destroy(opts);
	return val;
}

static void assert_bad_layout_value_refused(uint64_t sb_id, uint64_t ino)
{
	struct super_block *sb = super_block_alloc(
		sb_id, "/rdb_encoding", REFFS_STORAGE_ROCKSDB, state_dir);

	ck_assert_ptr_nonnull(sb);
	ck_assert_ptr_null(inode_alloc(sb, ino));
	super_block_drain(sb);
	super_block_put(sb);
	rcu_barrier();
}

static void rdb_setup(void)
{
	fs_test_setup();
	const char *tmpdir = getenv("TMPDIR");
	if (!tmpdir || !tmpdir[0])
		tmpdir = "/tmp";
	int n = snprintf(state_dir, sizeof(state_dir),
			 "%s/reffs-rocksdb-XXXXXX", tmpdir);
	ck_assert(n > 0 && (size_t)n < sizeof(state_dir));
	ck_assert_ptr_nonnull(mkdtemp(state_dir));
}

static void rdb_teardown(void)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", state_dir);
	system(cmd);
	state_dir[0] = '\0';

	fs_test_teardown();
}

/* ------------------------------------------------------------------ */
/* Per-sb database tests                                               */
/* ------------------------------------------------------------------ */

START_TEST(test_rocksdb_sb_alloc_free)
{
	struct super_block *sb = super_block_alloc(
		300, "/rdb_test", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	/* Verify md.rocksdb directory was created */
	char path[512];
	snprintf(path, sizeof(path), "%s/sb_300/md.rocksdb", state_dir);
	struct stat st;
	ck_assert_int_eq(stat(path, &st), 0);
	ck_assert(S_ISDIR(st.st_mode));

	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_unknown_family_refuses_incumbent_open)
{
	const char *names[] = { "default",	   "inodes",  "dirs",
				"symlinks",	   "layouts", "chunks",
				"v4-format-marker" };
	rocksdb_column_family_handle_t *handles[7] = { 0 };
	const rocksdb_options_t *cf_opts[7];
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_writeoptions_t *wopts = rocksdb_writeoptions_create();
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();
	char sb_path[PATH_MAX], path[PATH_MAX], *error = NULL, *value;
	rocksdb_t *db;
	size_t value_len;
	int n;

	n = snprintf(sb_path, sizeof(sb_path), "%s/sb_411", state_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(sb_path));
	ck_assert_int_eq(mkdir(sb_path, 0700), 0);
	n = snprintf(path, sizeof(path), "%s/md.rocksdb", sb_path);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	rocksdb_options_set_create_if_missing(opts, 1);
	rocksdb_options_set_create_missing_column_families(opts, 1);
	rocksdb_writeoptions_set_sync(wopts, 1);
	for (size_t i = 0; i < 7; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_column_families(opts, path, 7, names, cf_opts,
					  handles, &error);
	ck_assert_ptr_null(error);
	ck_assert_ptr_nonnull(db);
	rocksdb_put_cf(db, wopts, handles[6], "format", 6, "V4", 2, &error);
	ck_assert_ptr_null(error);
	for (size_t i = 0; i < 7; i++) {
		rocksdb_column_family_handle_destroy(handles[i]);
		handles[i] = NULL;
	}
	rocksdb_close(db);

	/* Match the incumbent backend's exact six-family open call. */
	db = rocksdb_open_column_families(opts, path, 6, names, cf_opts,
					  handles, &error);
	ck_assert_ptr_null(db);
	ck_assert_ptr_nonnull(error);
	rocksdb_free(error);
	error = NULL;
	for (size_t i = 0; i < 6; i++) {
		if (handles[i]) {
			rocksdb_column_family_handle_destroy(handles[i]);
			handles[i] = NULL;
		}
	}
	ck_assert_ptr_null(super_block_alloc(411, "/rdb_v4_marker",
					     REFFS_STORAGE_ROCKSDB, state_dir));

	db = rocksdb_open_column_families(opts, path, 7, names, cf_opts,
					  handles, &error);
	ck_assert_ptr_null(error);
	ck_assert_ptr_nonnull(db);
	value = rocksdb_get_cf(db, ropts, handles[6], "format", 6, &value_len,
			       &error);
	ck_assert_ptr_null(error);
	ck_assert_ptr_nonnull(value);
	ck_assert_uint_eq(value_len, 2);
	ck_assert_int_eq(memcmp(value, "V4", 2), 0);
	rocksdb_free(value);
	for (size_t i = 0; i < 7; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_readoptions_destroy(ropts);
	rocksdb_writeoptions_destroy(wopts);
	rocksdb_options_destroy(opts);
}
END_TEST

START_TEST(test_rocksdb_inode_roundtrip)
{
	struct super_block *sb = super_block_alloc(
		301, "/rdb_ino", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* Create a file inode and set attributes */
	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_uid = 1000;
	inode->i_gid = 1000;
	inode->i_nlink = 1;
	inode->i_size = 42;

	uint64_t ino = inode->i_ino;

	/* Sync to RocksDB */
	inode_sync_to_disk(inode);
	inode_active_put(inode);

	/* Load it back via a fresh inode_alloc */
	struct inode *loaded = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_uint_eq(loaded->i_uid, 1000);
	ck_assert_uint_eq(loaded->i_gid, 1000);
	ck_assert_uint_eq(loaded->i_nlink, 1);
	ck_assert_int_eq(loaded->i_size, 42);
	ck_assert_uint_eq(loaded->i_mode, S_IFREG | 0644);

	inode_active_put(loaded);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_chunked_flag_reload)
{
	struct super_block *sb = super_block_alloc(
		312, "/rdb_chunked", REFFS_STORAGE_ROCKSDB, state_dir);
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

START_TEST(test_rocksdb_data_posix_roundtrip)
{
	struct super_block *sb = super_block_alloc(
		302, "/rdb_data", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;

	/* Write data through the composed data backend (POSIX) */
	const char *test_data = "rocksdb data test";
	size_t len = strlen(test_data);
	struct data_block *db = data_block_alloc(inode, test_data, len, 0);
	ck_assert_ptr_nonnull(db);

	/* fd should be valid (POSIX data backend) */
	int fd = data_block_get_fd(db);
	ck_assert_int_ge(fd, 0);

	/* Read back */
	char buf[64] = { 0 };
	ssize_t nread = data_block_read(db, buf, len, 0);
	ck_assert_int_eq(nread, (ssize_t)len);
	ck_assert_str_eq(buf, test_data);

	data_block_put(db);
	inode->i_db = NULL;
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_dir_roundtrip)
{
	struct super_block *sb = super_block_alloc(
		303, "/rdb_dir", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* Create child inodes and attach to root dir */
	struct reffs_dirent *root_de = sb->sb_dirent;
	struct inode *root_inode = root_de->rd_inode;

	struct reffs_dirent *child1 =
		dirent_alloc(root_de, "file1", reffs_life_action_birth, false);
	ck_assert_ptr_nonnull(child1);
	struct inode *ino1 = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(ino1);
	ino1->i_mode = S_IFREG | 0644;
	dirent_attach_inode(child1, ino1);
	uint64_t child1_ino = ino1->i_ino;
	inode_active_put(ino1);
	dirent_put(child1);

	struct reffs_dirent *child2 =
		dirent_alloc(root_de, "subdir", reffs_life_action_birth, false);
	ck_assert_ptr_nonnull(child2);
	struct inode *ino2 = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(ino2);
	ino2->i_mode = S_IFDIR | 0755;
	dirent_attach_inode(child2, ino2);
	inode_active_put(ino2);
	dirent_put(child2);

	/* Sync directory to RocksDB */
	if (sb->sb_ops->dir_sync)
		sb->sb_ops->dir_sync(root_inode);

	/* Find by name */
	uint64_t found_ino = 0;
	uint64_t found_cookie = 0;
	ret = sb->sb_ops->dir_find_entry_by_name(sb, root_inode->i_ino, "file1",
						 &found_ino, &found_cookie);
	ck_assert_int_eq(ret, 0);
	ck_assert_uint_eq(found_ino, child1_ino);

	/* Find by ino */
	char name_buf[256] = { 0 };
	ret = sb->sb_ops->dir_find_entry_by_ino(sb, root_inode->i_ino,
						child1_ino, name_buf,
						sizeof(name_buf),
						&found_cookie);
	ck_assert_int_eq(ret, 0);
	ck_assert_str_eq(name_buf, "file1");

	/* Not found */
	ret = sb->sb_ops->dir_find_entry_by_name(
		sb, root_inode->i_ino, "nosuch", &found_ino, &found_cookie);
	ck_assert_int_eq(ret, -ENOENT);

	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_inode_delete_cleanup)
{
	struct super_block *sb = super_block_alloc(
		304, "/rdb_del", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	uint64_t ino = inode->i_ino;

	/* Sync metadata to RocksDB */
	inode_sync_to_disk(inode);

	/* Create data file via POSIX data backend */
	struct data_block *db = data_block_alloc(inode, "delete me", 9, 0);
	ck_assert_ptr_nonnull(db);

	/* Verify .dat file exists */
	char dat_path[512];
	snprintf(dat_path, sizeof(dat_path), "%s/sb_304/ino_%lu.dat", state_dir,
		 (unsigned long)ino);
	ck_assert_int_eq(access(dat_path, F_OK), 0);

	data_block_put(db);
	inode->i_db = NULL;

	/* inode_free should clean up RocksDB keys AND .dat file */
	sb->sb_ops->inode_free(inode);

	/* .dat should be gone */
	ck_assert_int_ne(access(dat_path, F_OK), 0);

	/* Loading the inode should return empty (keys deleted) */
	struct inode *ghost = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(ghost);
	ck_assert_uint_eq(ghost->i_uid, 0); /* fresh, not loaded */
	inode_active_put(ghost);

	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_ldf_flags_roundtrip)
{
	struct super_block *sb = super_block_alloc(
		305, "/rdb_ldf", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_nlink = 1;
	uint64_t ino = inode->i_ino;

	/*
	 * Build a 1-segment / 2-mirror layout.  Mirror 0 carries the
 * FFV2_DS_FLAGS_REPAIR bit (the per-mirror flag persisted on a
 * half-repaired file); mirror 1 is clean.
	 * Both must round-trip through RocksDB byte-for-byte so an MDS
	 * restart does not lose track of a repair in progress.
	 */
	struct layout_segments *lss = layout_segments_alloc();
	ck_assert_ptr_nonnull(lss);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 0,
		.ls_k = 1,
		.ls_m = 1,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32,
		.ls_files = calloc(2, sizeof(struct layout_data_file)),
	};
	ck_assert_ptr_nonnull(seg.ls_files);
	seg.ls_files[0].ldf_dstore_id = 7;
	seg.ls_files[0].ldf_fh_len = 4;
	memcpy(seg.ls_files[0].ldf_fh, "fh07", 4);
	seg.ls_files[0].ldf_flags = FFV2_DS_FLAGS_REPAIR;
	seg.ls_files[1].ldf_dstore_id = 8;
	seg.ls_files[1].ldf_fh_len = 4;
	memcpy(seg.ls_files[1].ldf_fh, "fh08", 4);
	seg.ls_files[1].ldf_flags = 0;

	ret = layout_segments_add(lss, &seg);
	ck_assert_int_eq(ret, 0);

	inode->i_layout_segments = lss;

	bool renamed = true;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	ck_assert(!renamed);
	seg.ls_files[0].ldf_fh_len = LAYOUT_SEG_MAX_FH + 1;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), -EINVAL);
	ck_assert(!renamed);
	seg.ls_files[0].ldf_fh_len = 4;
	inode_active_put(inode);
	if (getenv("REFFS_V1_ROCKSDB_CAPTURE")) {
		size_t len;
		char *val = read_layout_value(305, ino, &len);
		FILE *out = fopen(getenv("REFFS_V1_ROCKSDB_CAPTURE"), "wbx");

		ck_assert_ptr_nonnull(out);
		ck_assert_int_eq(fwrite(val, 1, len, out), len);
		ck_assert_int_eq(fclose(out), 0);
		rocksdb_free(val);
	}

	struct inode *loaded = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_ptr_nonnull(loaded->i_layout_segments);
	ck_assert_uint_eq(loaded->i_layout_segments->lss_count, 1);

	const struct layout_segment *lseg =
		&loaded->i_layout_segments->lss_segs[0];
	ck_assert_uint_eq(lseg->ls_nfiles, 2);
	ck_assert_uint_eq(lseg->ls_files[0].ldf_dstore_id, 7);
	ck_assert_uint_eq(lseg->ls_files[0].ldf_flags, FFV2_DS_FLAGS_REPAIR);
	ck_assert_uint_eq(lseg->ls_files[1].ldf_dstore_id, 8);
	ck_assert_uint_eq(lseg->ls_files[1].ldf_flags, 0);

	inode_active_put(loaded);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_versioned_encoding_roundtrip)
{
	const uint64_t sb_id = 309;
	struct super_block *sb = super_block_alloc(
		sb_id, "/rdb_encoding", REFFS_STORAGE_ROCKSDB, state_dir);
	struct inode *inode;
	struct layout_segments *lss;
	struct layout_data_file *files;
	uint64_t ino;
	bool renamed = true;
	size_t len;
	char *val;
	uint32_t word;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_nlink = 1;
	ino = inode->i_ino;
	struct reffs_dirent *rd = dirent_alloc(sb->sb_dirent, "encoded",
					       reffs_life_action_birth, false);
	ck_assert_ptr_nonnull(rd);
	dirent_attach_inode(rd, inode);
	dirent_put(rd);
	lss = layout_segments_alloc();
	files = calloc(2, sizeof(*files));
	ck_assert_ptr_nonnull(lss);
	ck_assert_ptr_nonnull(files);
	files[0].ldf_dstore_id = 21;
	files[0].ldf_fh_len = 4;
	memcpy(files[0].ldf_fh, "fh21", 4);
	files[1].ldf_dstore_id = 22;
	files[1].ldf_fh_len = 4;
	memcpy(files[1].ldf_fh, "fh22", 4);
	struct layout_segment seg = {
		.ls_stripe_unit = 4096,
		.ls_k = 2,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32,
		.ls_encoding_type = REFFS_ENCODING_REPLICATED,
		.ls_files = files,
	};
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode->i_layout_segments = lss;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	ck_assert(!renamed);
	ck_assert_uint_eq(lss->lss_disk_version, REFFS_DISK_VERSION_2);
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	val = read_layout_value(sb_id, ino, &len);
	ck_assert_uint_eq(len,
			  LAYOUT_ROCKSDB_V2_PREFIX_SIZE +
				  sizeof(struct layout_segment_disk) +
				  LAYOUT_SEG_V2_TAG_SIZE +
				  2 * sizeof(struct layout_data_file_disk));
	memcpy(&word, val, sizeof(word));
	ck_assert_uint_eq(word, 0); /* old reader's count */
	ck_assert_int_eq(memcmp(val + 4, LAYOUT_ROCKSDB_V2_MARKER,
				LAYOUT_ROCKSDB_V2_MARKER_SIZE),
			 0);
	memcpy(&word, val + 12, sizeof(word));
	ck_assert_uint_eq(word, REFFS_DISK_VERSION_2);
	memcpy(&word, val + 16, sizeof(word));
	ck_assert_uint_eq(word, 1);
	memcpy(&word,
	       val + LAYOUT_ROCKSDB_V2_PREFIX_SIZE +
		       sizeof(struct layout_segment_disk),
	       sizeof(word));
	ck_assert_uint_eq(word, REFFS_ENCODING_REPLICATED);
	if (getenv("REFFS_V2_ROCKSDB_CAPTURE")) {
		FILE *out = fopen(getenv("REFFS_V2_ROCKSDB_CAPTURE"), "wbx");

		ck_assert_ptr_nonnull(out);
		ck_assert_int_eq(fwrite(val, 1, len, out), len);
		ck_assert_int_eq(fclose(out), 0);
	}
	rocksdb_free(val);

	sb = super_block_alloc(sb_id, "/rdb_encoding", REFFS_STORAGE_ROCKSDB,
			       state_dir);
	ck_assert_ptr_nonnull(sb);
	inode = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(inode);
	ck_assert_ptr_nonnull(inode->i_layout_segments);
	lss = inode->i_layout_segments;
	ck_assert_uint_eq(lss->lss_disk_version, REFFS_DISK_VERSION_2);
	ck_assert_uint_eq(lss->lss_segs[0].ls_encoding_type,
			  REFFS_ENCODING_REPLICATED);
	lss->lss_segs[0].ls_encoding_type = LAYOUT_ENCODING_UNKNOWN;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), -EINVAL);
	lss->lss_segs[0].ls_encoding_type = REFFS_ENCODING_REPLICATED;
	inode_active_put(inode);
	super_block_drain(sb);
	super_block_put(sb);
	rcu_barrier();

	val = read_layout_value(sb_id, ino, &len);
	char *bad = malloc(len);
	ck_assert_ptr_nonnull(bad);
	memcpy(bad, val, len);
	word = 0; /* a V2 segment cannot have an unknown tag */
	memcpy(bad + LAYOUT_ROCKSDB_V2_PREFIX_SIZE +
		       sizeof(struct layout_segment_disk),
	       &word, sizeof(word));
	put_layout_value(sb_id, ino, bad, len);
	assert_bad_layout_value_refused(sb_id, ino);
	memcpy(bad, val, len);
	word = 0xdeadbeef; /* unrecognized nonzero encoding */
	memcpy(bad + LAYOUT_ROCKSDB_V2_PREFIX_SIZE +
		       sizeof(struct layout_segment_disk),
	       &word, sizeof(word));
	put_layout_value(sb_id, ino, bad, len);
	assert_bad_layout_value_refused(sb_id, ino);
	memcpy(bad, val, len);
	word = 3; /* unknown format version */
	memcpy(bad + 12, &word, sizeof(word));
	put_layout_value(sb_id, ino, bad, len);
	assert_bad_layout_value_refused(sb_id, ino);
	put_layout_value(sb_id, ino, val, LAYOUT_ROCKSDB_V2_PREFIX_SIZE - 1);
	assert_bad_layout_value_refused(sb_id, ino);
	put_layout_value(sb_id, ino, val, len);
	free(bad);
	rocksdb_free(val);
}
END_TEST

START_TEST(test_rocksdb_maximum_valid_layout_roundtrip)
{
	struct super_block *sb = super_block_alloc(
		306, "/rdb_layout_max", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);

	struct inode *inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_nlink = 1;
	uint64_t ino = inode->i_ino;
	struct layout_segments *lss = layout_segments_alloc();
	ck_assert_ptr_nonnull(lss);
	struct layout_data_file *files =
		calloc(LAYOUT_SEG_MAX_FILES, sizeof(*files));
	ck_assert_ptr_nonnull(files);
	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		files[i].ldf_dstore_id = 100 + i;
		files[i].ldf_fh_len = LAYOUT_SEG_MAX_FH;
		memset(files[i].ldf_fh, (uint8_t)i, LAYOUT_SEG_MAX_FH);
	}
	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 4096,
		.ls_k = LAYOUT_SEG_MAX_FILES,
		.ls_m = 0,
		.ls_nfiles = LAYOUT_SEG_MAX_FILES,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32,
		.ls_files = files,
	};
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode->i_layout_segments = lss;
	inode_sync_to_disk(inode);
	inode_active_put(inode);

	struct inode *loaded = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_ptr_nonnull(loaded->i_layout_segments);
	ck_assert_uint_eq(loaded->i_layout_segments->lss_count, 1);
	const struct layout_segment *ls =
		&loaded->i_layout_segments->lss_segs[0];
	ck_assert_uint_eq(ls->ls_layout_type, LAYOUT4_FLEX_FILES_V2);
	ck_assert_uint_eq(ls->ls_nfiles, LAYOUT_SEG_MAX_FILES);
	ck_assert_ptr_nonnull(ls->ls_files);
	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		uint8_t expected[LAYOUT_SEG_MAX_FH];

		memset(expected, (uint8_t)i, sizeof(expected));
		ck_assert_uint_eq(ls->ls_files[i].ldf_dstore_id, 100 + i);
		ck_assert_uint_eq(ls->ls_files[i].ldf_fh_len,
				  LAYOUT_SEG_MAX_FH);
		ck_assert_int_eq(memcmp(ls->ls_files[i].ldf_fh, expected,
					sizeof(expected)),
				 0);
	}
	inode_active_put(loaded);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_all_standard_encoding_tags)
{
	const struct {
		uint32_t encoding;
		uint16_t k, m;
		uint32_t nfiles;
	} cases[] = {
		{ REFFS_ENCODING_PASSTHROUGH, 2, 0, 2 },
		{ REFFS_ENCODING_REPLICATED, 2, 0, 2 },
		{ REFFS_ENCODING_RS_VANDERMONDE, 1, 1, 2 },
		{ REFFS_ENCODING_MOJETTE_SYSTEMATIC, 1, 1, 2 },
		{ REFFS_ENCODING_MOJETTE_NON_SYSTEMATIC, 1, 1, 2 },
		{ REFFS_ENCODING_XOR_PARITY, 1, 1, 2 },
		{ REFFS_ENCODING_LINUX_MD_RAID, 2, 2, 4 },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint64_t sb_id = 320 + i;
		struct super_block *sb = super_block_alloc(
			sb_id, "/rdb_tags", REFFS_STORAGE_ROCKSDB, state_dir);
		struct inode *inode;
		struct layout_segments *lss = layout_segments_alloc();
		struct layout_data_file *files =
			calloc(cases[i].nfiles, sizeof(*files));
		bool renamed = true;

		ck_assert_ptr_nonnull(sb);
		ck_assert_ptr_nonnull(lss);
		ck_assert_ptr_nonnull(files);
		inode = inode_alloc(sb, 0);
		ck_assert_ptr_nonnull(inode);
		inode->i_mode = S_IFREG | 0644;
		inode->i_nlink = 1;
		for (uint32_t f = 0; f < cases[i].nfiles; f++) {
			files[f].ldf_dstore_id = 100 + f;
			files[f].ldf_fh_len = 4;
			memcpy(files[f].ldf_fh, "fh00", 4);
		}
		struct layout_segment seg = {
			.ls_stripe_unit = 4096,
			.ls_k = cases[i].k,
			.ls_m = cases[i].m,
			.ls_nfiles = cases[i].nfiles,
			.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
			.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32,
			.ls_encoding_type = cases[i].encoding,
			.ls_files = files,
		};
		ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
		inode->i_layout_segments = lss;
		ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed),
				 0);
		ck_assert(!renamed);
		inode_active_put(inode);
		super_block_drain(sb);
		super_block_put(sb);
		rcu_barrier();

		sb = super_block_alloc(sb_id, "/rdb_tags",
				       REFFS_STORAGE_ROCKSDB, state_dir);
		ck_assert_ptr_nonnull(sb);
		inode = inode_alloc(sb, 0);
		ck_assert_ptr_nonnull(inode);
		ck_assert_ptr_nonnull(inode->i_layout_segments);
		ck_assert_uint_eq(inode->i_layout_segments->lss_disk_version,
				  REFFS_DISK_VERSION_2);
		ck_assert_uint_eq(
			inode->i_layout_segments->lss_segs[0].ls_encoding_type,
			cases[i].encoding);
		inode_active_put(inode);
		super_block_drain(sb);
		super_block_put(sb);
		rcu_barrier();
	}
}
END_TEST

START_TEST(test_rocksdb_versioned_maximum_layout)
{
	const uint64_t sb_id = 310;
	struct super_block *sb = super_block_alloc(
		sb_id, "/rdb_v2_max", REFFS_STORAGE_ROCKSDB, state_dir);
	struct inode *inode;
	struct layout_segments *lss;
	struct layout_data_file *files;
	uint64_t ino;
	bool renamed = true;
	size_t len;
	char *val;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0644;
	inode->i_nlink = 1;
	ino = inode->i_ino;
	lss = layout_segments_alloc();
	files = calloc(LAYOUT_SEG_MAX_FILES, sizeof(*files));
	ck_assert_ptr_nonnull(lss);
	ck_assert_ptr_nonnull(files);
	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		files[i].ldf_dstore_id = 100 + i;
		files[i].ldf_fh_len = LAYOUT_SEG_MAX_FH;
		memset(files[i].ldf_fh, (uint8_t)i, LAYOUT_SEG_MAX_FH);
	}
	struct layout_segment seg = {
		.ls_stripe_unit = 4096,
		.ls_k = LAYOUT_SEG_MAX_FILES,
		.ls_nfiles = LAYOUT_SEG_MAX_FILES,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32,
		.ls_encoding_type = REFFS_ENCODING_PASSTHROUGH,
		.ls_files = files,
	};
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode->i_layout_segments = lss;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	ck_assert(!renamed);
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	val = read_layout_value(sb_id, ino, &len);
	ck_assert_uint_eq(len,
			  LAYOUT_ROCKSDB_V2_PREFIX_SIZE +
				  sizeof(struct layout_segment_disk) +
				  LAYOUT_SEG_V2_TAG_SIZE +
				  LAYOUT_SEG_MAX_FILES *
					  sizeof(struct layout_data_file_disk));
	if (getenv("REFFS_V2_ROCKSDB_MAX_CAPTURE")) {
		FILE *out =
			fopen(getenv("REFFS_V2_ROCKSDB_MAX_CAPTURE"), "wbx");

		ck_assert_ptr_nonnull(out);
		ck_assert_int_eq(fwrite(val, 1, len, out), len);
		ck_assert_int_eq(fclose(out), 0);
	}
	rocksdb_free(val);
	sb = super_block_alloc(sb_id, "/rdb_v2_max", REFFS_STORAGE_ROCKSDB,
			       state_dir);
	ck_assert_ptr_nonnull(sb);
	inode = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(inode);
	ck_assert_ptr_nonnull(inode->i_layout_segments);
	ck_assert_uint_eq(inode->i_layout_segments->lss_disk_version,
			  REFFS_DISK_VERSION_2);
	ck_assert_uint_eq(inode->i_layout_segments->lss_segs[0].ls_nfiles,
			  LAYOUT_SEG_MAX_FILES);
	inode_active_put(inode);
	super_block_drain(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_rocksdb_corrupt_descendant_layout_stops_recovery)
{
	struct super_block *sb = super_block_alloc(
		307, "/rdb_recovery", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	struct inode *root = sb->sb_dirent->rd_inode;
	inode_sync_to_disk(root);
	struct reffs_dirent *rd = dirent_alloc(sb->sb_dirent, "child",
					       reffs_life_action_birth, false);
	ck_assert_ptr_nonnull(rd);
	struct inode *child = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(child);
	child->i_mode = S_IFREG | 0644;
	child->i_nlink = 1;
	uint64_t child_ino = child->i_ino;
	dirent_attach_inode(rd, child);
	inode_sync_to_disk(child);
	sb->sb_ops->dir_sync(root);
	inode_active_put(child);
	dirent_put(rd);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	const char bad = 0x42;
	put_layout_value(307, child_ino, &bad, sizeof(bad));
	sb = super_block_alloc(307, "/rdb_recovery", REFFS_STORAGE_ROCKSDB,
			       state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_lt(reffs_fs_recover(sb), 0);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
	assert_layout_value_preserved(307, child_ino, &bad, sizeof(bad));
}
END_TEST

START_TEST(test_rocksdb_old_reader_rejects_versioned_prefix)
{
	/* V1 accepts a count-zero value only when it ends after generation. */
	static const uint8_t v1_empty[12] = { 0 };
	/* Candidate V2 discriminator: count zero, marker, version, count. */
	static const uint8_t v2_prefix[] = {
		0,   0,	  0, 0, 'F', 'F', 'V', '2', 'L', 'A',
		'Y', '2', 2, 0, 0,   0,	  0,   0,   0,	 0,
	};
	struct super_block *sb = super_block_alloc(
		308, "/rdb_version_probe", REFFS_STORAGE_ROCKSDB, state_dir);
	struct inode *root, *child;
	struct reffs_dirent *rd;
	uint64_t child_ino;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	root = sb->sb_dirent->rd_inode;
	inode_sync_to_disk(root);
	rd = dirent_alloc(sb->sb_dirent, "child", reffs_life_action_birth,
			  false);
	ck_assert_ptr_nonnull(rd);
	child_ino = ++sb->sb_next_ino;
	child = inode_alloc(sb, child_ino);
	ck_assert_ptr_nonnull(child);
	child->i_mode = S_IFREG | 0644;
	child->i_nlink = 1;
	ck_assert_uint_eq(child->i_ino, child_ino);
	dirent_attach_inode(rd, child);
	rd->rd_ino = child_ino;
	inode_sync_to_disk(child);
	sb->sb_ops->dir_sync(root);
	inode_active_put(child);
	dirent_put(rd);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	put_layout_value(308, child_ino, v1_empty, sizeof(v1_empty));
	sb = super_block_alloc(308, "/rdb_version_probe", REFFS_STORAGE_ROCKSDB,
			       state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(reffs_fs_recover(sb), 0);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	assert_layout_value_preserved(308, child_ino, v1_empty,
				      sizeof(v1_empty));
	put_layout_value(308, child_ino, v2_prefix, sizeof(v2_prefix));
	sb = super_block_alloc(308, "/rdb_version_probe", REFFS_STORAGE_ROCKSDB,
			       state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_lt(reffs_fs_recover(sb), 0);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
	assert_layout_value_preserved(308, child_ino, v2_prefix,
				      sizeof(v2_prefix));
}
END_TEST

START_TEST(test_rocksdb_inode_extension_refuses_cold_recovery)
{
	const uint64_t sb_id = 309;
	struct super_block *sb = super_block_alloc(
		sb_id, "/rdb_inode_version", REFFS_STORAGE_ROCKSDB, state_dir);
	struct inode *root, *child;
	struct reffs_dirent *rd;
	uint64_t child_ino;
	char *original, *actual, *extended;
	size_t length, actual_len;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	root = sb->sb_dirent->rd_inode;
	inode_sync_to_disk(root);
	rd = dirent_alloc(sb->sb_dirent, "child", reffs_life_action_birth,
			  false);
	ck_assert_ptr_nonnull(rd);
	child_ino = ++sb->sb_next_ino;
	child = inode_alloc(sb, child_ino);
	ck_assert_ptr_nonnull(child);
	child->i_mode = S_IFREG | 0644;
	child->i_nlink = 1;
	dirent_attach_inode(rd, child);
	rd->rd_ino = child_ino;
	inode_sync_to_disk(child);
	sb->sb_ops->dir_sync(root);
	inode_active_put(child);
	dirent_put(rd);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	/* The exact existing V1 value remains readable on cold recovery. */
	sb = super_block_alloc(sb_id, "/rdb_inode_version",
			       REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(reffs_fs_recover(sb), 0);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	original = inode_value(sb_id, child_ino, &length, NULL, 0);
	ck_assert_uint_eq(length, sizeof(struct inode_disk));
	extended = malloc(length + 1);
	ck_assert_ptr_nonnull(extended);
	memcpy(extended, original, length);
	extended[length] = 0x5a;
	rocksdb_free(original);
	actual = inode_value(sb_id, child_ino, &actual_len, extended,
			     length + 1);
	ck_assert_uint_eq(actual_len, length + 1);
	ck_assert_int_eq(memcmp(actual, extended, actual_len), 0);
	rocksdb_free(actual);

	sb = super_block_alloc(sb_id, "/rdb_inode_version",
			       REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	/* Descendant allocation maps the invalid value to a recovery EIO. */
	ck_assert_int_eq(reffs_fs_recover(sb), -EIO);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
	actual = inode_value(sb_id, child_ino, &actual_len, NULL, 0);
	ck_assert_uint_eq(actual_len, length + 1);
	ck_assert_int_eq(memcmp(actual, extended, actual_len), 0);
	rocksdb_free(actual);
	free(extended);
}
END_TEST

START_TEST(test_rocksdb_v4_inode_refused_without_replacement)
{
	const uint64_t sb_id = 313;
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
	uint8_t encoded[REFFS_V4_INODE_MAX_LEN];
	struct super_block *sb;
	char *actual;
	size_t length = 0, actual_len;

	sb = super_block_alloc(sb_id, "/rdb_v4_inode_refusal",
			       REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
	ck_assert_int_eq(reffs_v4_inode_encode(&record, encoded,
					       sizeof(encoded), &length),
			 0);
	ck_assert_int_ne(length, sizeof(struct inode_disk));
	actual = inode_value(sb_id, record.inode_no, &actual_len, encoded,
			     length);
	ck_assert_uint_eq(actual_len, length);
	ck_assert_int_eq(memcmp(actual, encoded, length), 0);
	rocksdb_free(actual);

	sb = super_block_alloc(sb_id, "/rdb_v4_inode_refusal",
			       REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_ptr_null(inode_alloc(sb, record.inode_no));
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
	actual = inode_value(sb_id, record.inode_no, &actual_len, NULL, 0);
	ck_assert_uint_eq(actual_len, length);
	ck_assert_int_eq(memcmp(actual, encoded, length), 0);
	rocksdb_free(actual);
}
END_TEST

START_TEST(test_rocksdb_key_ordering)
{
	/* Verify BE64 keys sort correctly in RocksDB */
	struct super_block *sb = super_block_alloc(
		305, "/rdb_keys", REFFS_STORAGE_ROCKSDB, state_dir);
	ck_assert_ptr_nonnull(sb);

	int ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	ck_assert_int_eq(ret, 0);

	/* Create inodes with specific numbers and sync */
	uint64_t inos[] = { 100, 1, 65536, 256 };
	for (int i = 0; i < 4; i++) {
		struct inode *inode = inode_alloc(sb, inos[i]);
		ck_assert_ptr_nonnull(inode);
		inode->i_mode = S_IFREG | 0644;
		inode->i_uid = inos[i]; /* use uid as marker */
		inode_sync_to_disk(inode);
		inode_active_put(inode);
	}

	/* Load back -- each should have the correct uid */
	for (int i = 0; i < 4; i++) {
		struct inode *loaded = inode_alloc(sb, inos[i]);
		ck_assert_ptr_nonnull(loaded);
		ck_assert_uint_eq(loaded->i_uid, inos[i]);
		inode_active_put(loaded);
	}

	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Namespace database tests                                            */
/* ------------------------------------------------------------------ */

START_TEST(test_rocksdb_ns_v4_family_refuses_v1_init)
{
	const char *names[] = { "default", "registry", "clients",
				"incarnations", REFFS_V4_ROCKSDB_NS_FAMILY };
	rocksdb_column_family_handle_t *handles[5] = { 0 };
	const rocksdb_options_t *cf_opts[5];
	const struct persist_ops *ops = NULL;
	rocksdb_options_t *opts;
	rocksdb_writeoptions_t *wopts;
	rocksdb_readoptions_t *ropts;
	rocksdb_t *db;
	char path[PATH_MAX], *err = NULL, *value;
	void *ctx = NULL;
	size_t value_len;
	int n;

	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ops->fini(ctx);
	ops = NULL;
	ctx = NULL;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	opts = rocksdb_options_create();
	wopts = rocksdb_writeoptions_create();
	ropts = rocksdb_readoptions_create();
	rocksdb_options_set_create_missing_column_families(opts, 1);
	rocksdb_writeoptions_set_sync(wopts, 1);
	for (size_t i = 0; i < 5; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_column_families(opts, path, 5, names, cf_opts,
					  handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	rocksdb_put_cf(db, wopts, handles[4], REFFS_V4_ROCKSDB_NS_KEY,
		       sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, "V4", 2, &err);
	ck_assert_ptr_null(err);
	for (size_t i = 0; i < 5; i++) {
		rocksdb_column_family_handle_destroy(handles[i]);
		handles[i] = NULL;
	}
	rocksdb_close(db);
	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), -EIO);
	ck_assert_ptr_null(ops);
	ck_assert_ptr_null(ctx);
	db = rocksdb_open_column_families(opts, path, 5, names, cf_opts,
					  handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	value = rocksdb_get_cf(db, ropts, handles[4], REFFS_V4_ROCKSDB_NS_KEY,
			       sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, &value_len,
			       &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(value);
	ck_assert_uint_eq(value_len, 2);
	ck_assert_int_eq(memcmp(value, "V4", 2), 0);
	rocksdb_free(value);
	for (size_t i = 0; i < 5; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_readoptions_destroy(ropts);
	rocksdb_writeoptions_destroy(wopts);
	rocksdb_options_destroy(opts);
}
END_TEST

/* Set and inspect the saved counter while the namespace context is closed. */
static char *namespace_registry_header_value(const void *replacement,
					     size_t replacement_len,
					     size_t *value_len)
{
	const char *names[] = { "default", "registry", "clients",
				"incarnations" };
	const rocksdb_options_t *cf_opts[4];
	rocksdb_column_family_handle_t *handles[4] = { 0 };
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();
	rocksdb_writeoptions_t *wopts = rocksdb_writeoptions_create();
	char path[PATH_MAX], *err = NULL, *value;
	const char key[] = "sb_registry_header";
	int n;

	for (size_t i = 0; i < 4; i++)
		cf_opts[i] = opts;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	rocksdb_t *db = rocksdb_open_column_families(opts, path, 4, names,
						     cf_opts, handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	if (replacement) {
		rocksdb_writeoptions_set_sync(wopts, 1);
		rocksdb_put_cf(db, wopts, handles[0], key, sizeof(key) - 1,
			       replacement, replacement_len, &err);
		ck_assert_ptr_null(err);
	}
	value = rocksdb_get_cf(db, ropts, handles[0], key, sizeof(key) - 1,
			       value_len, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(value);
	rocksdb_writeoptions_destroy(wopts);
	rocksdb_readoptions_destroy(ropts);
	for (size_t i = 0; i < 4; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_options_destroy(opts);
	return value;
}

START_TEST(test_rocksdb_ns_registry_counter_persists)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;
	size_t len = 0;
	char *value;
	struct sb_registry_header hdr;

	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), SB_REGISTRY_FIRST_ID);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx),
			  SB_REGISTRY_FIRST_ID + 1);
	ops->fini(ctx);
	value = namespace_registry_header_value(NULL, 0, &len);
	ck_assert_uint_eq(len, sizeof(hdr));
	memcpy(&hdr, value, sizeof(hdr));
	rocksdb_free(value);
	ck_assert_uint_eq(hdr.srh_next_id, SB_REGISTRY_FIRST_ID + 2);
	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx),
			  SB_REGISTRY_FIRST_ID + 2);
	ops->fini(ctx);
}
END_TEST

START_TEST(test_rocksdb_ns_fresh_counter_refuses_existing_registry)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;
	char path[PATH_MAX];
	int fd, n;

	n = snprintf(path, sizeof(path), "%s/%s", state_dir, SB_REGISTRY_FILE);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_int_eq(symlink("missing-target", path), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), 0);
	ck_assert_int_eq(unlink(path), 0);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), 0);
	ck_assert_int_eq(unlink(path), 0);
	/* Both refusals left the RocksDB counter absent. */
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), SB_REGISTRY_FIRST_ID);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	/* An already valid RocksDB counter continues while V1 is present. */
	ck_assert_uint_eq(ops->registry_alloc_id(ctx),
			  SB_REGISTRY_FIRST_ID + 1);
	ops->fini(ctx);
}
END_TEST

START_TEST(test_rocksdb_ns_registry_counter_refuses_bad_header)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;
	size_t len = 0;
	char *value;
	struct sb_registry_header valid = {
		.srh_magic = SB_REGISTRY_MAGIC,
		.srh_version = SB_REGISTRY_VERSION,
		.srh_count = 0,
		.srh_next_id = SB_REGISTRY_FIRST_ID,
	};
	struct sb_registry_header bad[5];

	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), SB_REGISTRY_FIRST_ID);
	ops->fini(ctx);
	value = namespace_registry_header_value(&valid, sizeof(valid) - 1,
						&len);
	ck_assert_uint_eq(len, sizeof(valid) - 1);
	rocksdb_free(value);
	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), 0);
	ops->fini(ctx);
	value = namespace_registry_header_value(NULL, 0, &len);
	ck_assert_uint_eq(len, sizeof(valid) - 1);
	rocksdb_free(value);

	for (size_t i = 0; i < 5; i++)
		bad[i] = valid;
	bad[0].srh_magic ^= 1;
	bad[1].srh_version++;
	bad[2].srh_count = 1;
	bad[3].srh_next_id = SB_REGISTRY_FIRST_ID - 1;
	bad[4].srh_next_id = UINT32_MAX;
	for (size_t i = 0; i < 5; i++) {
		value = namespace_registry_header_value(&bad[i], sizeof(bad[i]),
							&len);
		rocksdb_free(value);
		ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx),
				 0);
		ck_assert_uint_eq(ops->registry_alloc_id(ctx), 0);
		ops->fini(ctx);
		value = namespace_registry_header_value(NULL, 0, &len);
		ck_assert_uint_eq(len, sizeof(bad[i]));
		ck_assert_int_eq(memcmp(value, &bad[i], len), 0);
		rocksdb_free(value);
	}
	valid.srh_next_id = UINT32_MAX - 1;
	value = namespace_registry_header_value(&valid, sizeof(valid), &len);
	rocksdb_free(value);
	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), UINT32_MAX - 1);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx), 0);
	ops->fini(ctx);
	value = namespace_registry_header_value(NULL, 0, &len);
	ck_assert_uint_eq(len, sizeof(valid));
	memcpy(&valid, value, len);
	rocksdb_free(value);
	ck_assert_uint_eq(valid.srh_next_id, UINT32_MAX);
}
END_TEST

struct registry_alloc_thread {
	const struct persist_ops *ops;
	void *ctx;
	uint64_t ids[4];
};

static void *registry_alloc_thread_run(void *arg)
{
	struct registry_alloc_thread *thread = arg;

	for (size_t i = 0; i < 4; i++)
		thread->ids[i] = thread->ops->registry_alloc_id(thread->ctx);
	return NULL;
}

START_TEST(test_rocksdb_ns_registry_counter_serializes)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;
	struct registry_alloc_thread args[8];
	pthread_t threads[8];
	bool seen[32] = { false };

	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	for (size_t i = 0; i < 8; i++) {
		args[i] = (struct registry_alloc_thread){ .ops = ops,
							  .ctx = ctx };
		ck_assert_int_eq(pthread_create(&threads[i], NULL,
						registry_alloc_thread_run,
						&args[i]),
				 0);
	}
	for (size_t i = 0; i < 8; i++) {
		ck_assert_int_eq(pthread_join(threads[i], NULL), 0);
		for (size_t j = 0; j < 4; j++) {
			uint64_t id = args[i].ids[j];

			ck_assert(id >= SB_REGISTRY_FIRST_ID &&
				  id < SB_REGISTRY_FIRST_ID + 32);
			ck_assert(!seen[id - SB_REGISTRY_FIRST_ID]);
			seen[id - SB_REGISTRY_FIRST_ID] = true;
		}
	}
	ops->fini(ctx);
	ck_assert_int_eq(rocksdb_namespace_init(state_dir, &ops, &ctx), 0);
	ck_assert_uint_eq(ops->registry_alloc_id(ctx),
			  SB_REGISTRY_FIRST_ID + 32);
	ops->fini(ctx);
}
END_TEST

START_TEST(test_rocksdb_ns_server_state)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;

	int ret = rocksdb_namespace_init(state_dir, &ops, &ctx);
	ck_assert_int_eq(ret, 0);
	ck_assert_ptr_nonnull(ops);
	ck_assert_ptr_nonnull(ctx);

	/* Save server state */
	struct server_persistent_state sps = {
		.sps_magic = 0x52454646U,
		.sps_version = 1,
		.sps_boot_seq = 42,
		.sps_clean_shutdown = 1,
		.sps_slot_next = 7,
		.sps_lease_time = 90,
	};

	ret = ops->server_state_save(ctx, &sps);
	ck_assert_int_eq(ret, 0);

	/* Load it back */
	struct server_persistent_state loaded = { 0 };
	ret = ops->server_state_load(ctx, &loaded);
	ck_assert_int_eq(ret, 0);
	ck_assert_uint_eq(loaded.sps_boot_seq, 42);
	ck_assert_uint_eq(loaded.sps_slot_next, 7);
	ck_assert_uint_eq(loaded.sps_lease_time, 90);

	ops->fini(ctx);
}
END_TEST

START_TEST(test_rocksdb_ns_server_state_fresh)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;

	int ret = rocksdb_namespace_init(state_dir, &ops, &ctx);
	ck_assert_int_eq(ret, 0);

	/* Load from fresh DB -- should return -ENOENT */
	struct server_persistent_state sps = { 0 };
	ret = ops->server_state_load(ctx, &sps);
	ck_assert_int_eq(ret, -ENOENT);

	ops->fini(ctx);
}
END_TEST

START_TEST(test_rocksdb_ns_incarnation_roundtrip)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;

	int ret = rocksdb_namespace_init(state_dir, &ops, &ctx);
	ck_assert_int_eq(ret, 0);

	/* Add two incarnation records */
	struct client_incarnation_record crc1 = {
		.crc_magic = 0x434C4943U,
		.crc_slot = 1,
		.crc_boot_seq = 5,
		.crc_incarnation = 1,
	};
	struct client_incarnation_record crc2 = {
		.crc_magic = 0x434C4943U,
		.crc_slot = 2,
		.crc_boot_seq = 5,
		.crc_incarnation = 1,
	};

	ret = ops->client_incarnation_add(ctx, &crc1);
	ck_assert_int_eq(ret, 0);
	ret = ops->client_incarnation_add(ctx, &crc2);
	ck_assert_int_eq(ret, 0);

	/* Load all */
	struct client_incarnation_record loaded[8];
	size_t count = 0;
	ret = ops->client_incarnation_load(ctx, loaded, 8, &count);
	ck_assert_int_eq(ret, 0);
	ck_assert_uint_eq(count, 2);

	/* Remove one */
	ret = ops->client_incarnation_remove(ctx, 1);
	ck_assert_int_eq(ret, 0);

	/* Load again -- should be 1 */
	count = 0;
	ret = ops->client_incarnation_load(ctx, loaded, 8, &count);
	ck_assert_int_eq(ret, 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(loaded[0].crc_slot, 2);

	ops->fini(ctx);
}
END_TEST

struct identity_cb_data {
	int count;
	uint32_t last_slot;
};

static int identity_cb(const struct client_identity_record *r, void *a)
{
	struct identity_cb_data *d = a;

	d->count++;
	d->last_slot = r->cir_slot;
	return 0;
}

START_TEST(test_rocksdb_ns_client_identity)
{
	const struct persist_ops *ops = NULL;
	void *ctx = NULL;

	int ret = rocksdb_namespace_init(state_dir, &ops, &ctx);
	ck_assert_int_eq(ret, 0);

	/* Append an identity record */
	struct client_identity_record cir = {
		.cir_magic = 0x434C4944U,
		.cir_slot = 10,
		.cir_ownerid_len = 6,
	};
	memcpy(cir.cir_ownerid, "client", 6);
	strncpy(cir.cir_domain, "test.com", sizeof(cir.cir_domain) - 1);

	ret = ops->client_identity_append(ctx, &cir);
	ck_assert_int_eq(ret, 0);

	/* Load via callback */
	struct identity_cb_data cb_data = { 0, 0 };
	ret = ops->client_identity_load(ctx, identity_cb, &cb_data);

	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(cb_data.count, 1);
	ck_assert_uint_eq(cb_data.last_slot, 10);

	ops->fini(ctx);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

static Suite *rocksdb_suite(void)
{
	Suite *s = suite_create("rocksdb_backend");
	TCase *tc;

	tc = tcase_create("per_sb");
	tcase_add_checked_fixture(tc, rdb_setup, rdb_teardown);
	tcase_add_test(tc, test_rocksdb_sb_alloc_free);
	tcase_add_test(tc, test_rocksdb_unknown_family_refuses_incumbent_open);
	tcase_add_test(tc, test_rocksdb_inode_roundtrip);
	tcase_add_test(tc, test_rocksdb_chunked_flag_reload);
	tcase_add_test(tc, test_rocksdb_data_posix_roundtrip);
	tcase_add_test(tc, test_rocksdb_dir_roundtrip);
	tcase_add_test(tc, test_rocksdb_inode_delete_cleanup);
	tcase_add_test(tc, test_rocksdb_ldf_flags_roundtrip);
	tcase_add_test(tc, test_rocksdb_versioned_encoding_roundtrip);
	tcase_add_test(tc, test_rocksdb_all_standard_encoding_tags);
	tcase_add_test(tc, test_rocksdb_maximum_valid_layout_roundtrip);
	tcase_add_test(tc, test_rocksdb_versioned_maximum_layout);
	tcase_add_test(tc,
		       test_rocksdb_corrupt_descendant_layout_stops_recovery);
	tcase_add_test(tc, test_rocksdb_old_reader_rejects_versioned_prefix);
	tcase_add_test(tc, test_rocksdb_inode_extension_refuses_cold_recovery);
	tcase_add_test(tc, test_rocksdb_v4_inode_refused_without_replacement);
	tcase_add_test(tc, test_rocksdb_key_ordering);
	suite_add_tcase(s, tc);

	tc = tcase_create("namespace");
	tcase_add_checked_fixture(tc, rdb_setup, rdb_teardown);
	tcase_add_test(tc, test_rocksdb_ns_server_state);
	tcase_add_test(tc, test_rocksdb_ns_v4_family_refuses_v1_init);
	tcase_add_test(tc, test_rocksdb_ns_server_state_fresh);
	tcase_add_test(tc, test_rocksdb_ns_incarnation_roundtrip);
	tcase_add_test(tc, test_rocksdb_ns_client_identity);
	tcase_add_test(tc, test_rocksdb_ns_registry_counter_persists);
	tcase_add_test(tc,
		       test_rocksdb_ns_fresh_counter_refuses_existing_registry);
	tcase_add_test(tc, test_rocksdb_ns_registry_counter_refuses_bad_header);
	tcase_add_test(tc, test_rocksdb_ns_registry_counter_serializes);
	suite_add_tcase(s, tc);

	return s;
}

int main(void)
{
	int nfailed;
	Suite *s = rocksdb_suite();
	SRunner *sr = srunner_create(s);

	srunner_run_all(sr, CK_NORMAL);
	nfailed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return nfailed ? 1 : 0;
}
