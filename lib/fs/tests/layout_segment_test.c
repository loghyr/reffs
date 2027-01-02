/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * Unit tests for layout segment persistence.
 *
 * Tests:
 *   1. alloc/free: basic container lifecycle
 *   2. add segment: add a segment with data files, verify fields
 *   3. persist/load: sync to POSIX disk, reload, verify round-trip
 *   4. multiple segments: persist 2 segments (continuations), verify
 *   5. dstore_id persisted: verify dstore ID (not name) round-trips
 */

#include <stdatomic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>

#include <check.h>

#include "reffs/backend.h"
#include "reffs/coding_spec.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/super_block.h"
#include "reffs/fs.h"
#include "reffs/log.h"
#include "nfsv42_xdr.h"
#include "fs_test_harness.h"

/* Persistence tests need a POSIX-backed superblock. */
static struct super_block *g_posix_sb;
static char g_tmpdir[PATH_MAX];
static int grant_sync_calls;
static int grant_sync_result;
static bool grant_sync_mark_v2;

static int grant_inode_sync_checked(struct inode *inode, bool *renamed)
{
	grant_sync_calls++;
	if (renamed)
		*renamed = false;
	if (!grant_sync_result && grant_sync_mark_v2)
		atomic_store(&inode->i_layout_segments->lss_disk_version,
			     REFFS_DISK_VERSION_2);
	return grant_sync_result;
}

static void setup_mem(void)
{
	reffs_test_setup_server();
	fs_test_setup();
}

static void teardown_mem(void)
{
	fs_test_teardown();
	reffs_test_teardown_server();
}

static void setup_posix(void)
{
	char tmpl[] = "/tmp/reffs_layout_test_XXXXXX";

	reffs_test_setup_server();

	ck_assert_ptr_nonnull(mkdtemp(tmpl));
	strncpy(g_tmpdir, tmpl, sizeof(g_tmpdir));

	char sb_path[PATH_MAX];

	snprintf(sb_path, sizeof(sb_path), "%s/sb_1", g_tmpdir);
	mkdir(sb_path, 0755);

	g_posix_sb = super_block_alloc(SUPER_BLOCK_ROOT_ID, "/",
				       REFFS_STORAGE_POSIX, g_tmpdir);
	ck_assert_ptr_nonnull(g_posix_sb);
	super_block_dirent_create(g_posix_sb, NULL, reffs_life_action_birth);
}

static void teardown_posix(void)
{
	if (g_posix_sb) {
		super_block_release_dirents(g_posix_sb);
		super_block_put(g_posix_sb);
		g_posix_sb = NULL;
	}

	char cmd[PATH_MAX];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_tmpdir);
	system(cmd);

	reffs_test_teardown_server();
}

/* Helper: create a data file entry with test values. */
static struct layout_data_file make_data_file(uint32_t dstore_id,
					      uint8_t fh_val, int64_t size)
{
	struct layout_data_file ldf = { 0 };

	ldf.ldf_dstore_id = dstore_id;
	ldf.ldf_fh_len = 8;
	memset(ldf.ldf_fh, fh_val, 8);
	ldf.ldf_size = size;
	ldf.ldf_uid = 1000;
	ldf.ldf_gid = 1000;
	ldf.ldf_mode = 0644;
	clock_gettime(CLOCK_REALTIME, &ldf.ldf_mtime);
	ldf.ldf_atime = ldf.ldf_mtime;
	ldf.ldf_ctime = ldf.ldf_mtime;
	return ldf;
}

/* ------------------------------------------------------------------ */
/* In-memory lifecycle tests                                           */
/* ------------------------------------------------------------------ */

START_TEST(test_ffv2_layout_detection_scans_all_segments)
{
	struct layout_segments *lss = layout_segments_alloc();
	struct layout_segment first = { .ls_layout_type = LAYOUT4_FLEX_FILES };
	struct layout_segment second = {
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
	};

	ck_assert_ptr_nonnull(lss);
	ck_assert(!layout_segments_has_ffv2(NULL));
	ck_assert(!layout_segments_has_ffv2(lss));
	ck_assert_int_eq(layout_segments_add(lss, &first), 0);
	ck_assert(!layout_segments_has_ffv2(lss));
	ck_assert_int_eq(layout_segments_add(lss, &second), 0);
	ck_assert(layout_segments_has_ffv2(lss));
	layout_segments_free(lss);
}
END_TEST

START_TEST(test_ffv2_grant_requires_saved_encoding)
{
	const struct reffs_storage_ops ops = {
		.inode_sync_checked = grant_inode_sync_checked,
	};
	struct super_block sb = { .sb_ops = &ops };
	struct layout_data_file file = { 0 };
	struct layout_segment seg = {
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_encoding_type = REFFS_ENCODING_PASSTHROUGH,
		.ls_files = &file,
	};
	struct layout_segments lss = {
		.lss_count = 1,
		.lss_segs = &seg,
	};
	struct inode inode = {
		.i_sb = &sb,
		.i_layout_segments = &lss,
	};
	uint32_t encoding = 0xdeadbeef;

	grant_sync_calls = 0;
	grant_sync_result = -EIO;
	grant_sync_mark_v2 = true;
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 -EIO);
	ck_assert_uint_eq(encoding, 0xdeadbeef);
	ck_assert_uint_eq(lss.lss_disk_version, 0);
	ck_assert_int_eq(grant_sync_calls, 1);

	grant_sync_result = 0;
	grant_sync_mark_v2 = false;
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 -EIO);
	ck_assert_uint_eq(encoding, 0xdeadbeef);
	ck_assert_int_eq(grant_sync_calls, 2);

	grant_sync_mark_v2 = true;
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 0);
	ck_assert_uint_eq(encoding, REFFS_ENCODING_PASSTHROUGH);
	ck_assert_uint_eq(lss.lss_disk_version, REFFS_DISK_VERSION_2);
	ck_assert_int_eq(grant_sync_calls, 3);

	/* A changed export default cannot change the recorded grant tag. */
	sb.sb_default_coding.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE;
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 0);
	ck_assert_uint_eq(encoding, REFFS_ENCODING_PASSTHROUGH);
	ck_assert_int_eq(grant_sync_calls, 4);

	/* An old V1 FFv2 segment has no proven coding identity. */
	seg.ls_encoding_type = LAYOUT_ENCODING_UNKNOWN;
	encoding = 0xdeadbeef;
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 -ESTALE);
	ck_assert_uint_eq(encoding, 0xdeadbeef);
	ck_assert_int_eq(grant_sync_calls, 4);
	seg.ls_encoding_type = REFFS_ENCODING_PASSTHROUGH;

	/* A V1 format cannot be relabeled to V2 by ordinary checkpoint. */
	atomic_store(&lss.lss_disk_version, REFFS_DISK_VERSION_1);
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 -ESTALE);
	ck_assert_int_eq(grant_sync_calls, 4);
}
END_TEST

START_TEST(test_ffv2_grant_refuses_unsupported_checkpoint)
{
	const struct reffs_storage_ops ops = { 0 };
	struct super_block sb = { .sb_ops = &ops };
	struct layout_data_file file = { 0 };
	struct layout_segment seg = {
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_encoding_type = REFFS_ENCODING_PASSTHROUGH,
		.ls_files = &file,
	};
	struct layout_segments lss = {
		.lss_count = 1,
		.lss_segs = &seg,
	};
	struct inode inode = {
		.i_sb = &sb,
		.i_layout_segments = &lss,
	};
	uint32_t encoding = 0xdeadbeef;

	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(encoding, 0xdeadbeef);
	seg.ls_k = 2;
	ck_assert_int_eq(layout_segments_ffv2_grant_ready(&inode, &encoding),
			 -ESTALE);
}
END_TEST

START_TEST(test_alloc_free)
{
	struct layout_segments *lss = layout_segments_alloc();

	ck_assert_ptr_nonnull(lss);
	ck_assert_uint_eq(lss->lss_count, 0);
	ck_assert_ptr_null(lss->lss_segs);

	layout_segments_free(lss);
	layout_segments_free(NULL); /* NULL-safe */
}
END_TEST

START_TEST(test_add_segment)
{
	struct layout_segments *lss = layout_segments_alloc();

	ck_assert_ptr_nonnull(lss);

	struct layout_data_file *files =
		calloc(2, sizeof(struct layout_data_file));

	files[0] = make_data_file(10, 0xAA, 4096);
	files[1] = make_data_file(20, 0xBB, 4096);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 0,
		.ls_k = 2,
		.ls_m = 1,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_files = files,
	};

	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	ck_assert_uint_eq(lss->lss_count, 1);
	ck_assert_uint_eq(lss->lss_segs[0].ls_k, 2);
	ck_assert_uint_eq(lss->lss_segs[0].ls_m, 1);
	ck_assert_uint_eq(lss->lss_segs[0].ls_nfiles, 2);
	ck_assert_uint_eq(lss->lss_segs[0].ls_layout_type,
			  LAYOUT4_FLEX_FILES_V2);
	ck_assert_uint_eq(lss->lss_segs[0].ls_files[0].ldf_dstore_id, 10);
	ck_assert_uint_eq(lss->lss_segs[0].ls_files[1].ldf_dstore_id, 20);
	ck_assert_int_eq(layout_segments_disk_format(lss),
			 REFFS_DISK_VERSION_1);
	lss->lss_segs[0].ls_encoding_type = REFFS_ENCODING_RS_VANDERMONDE;
	ck_assert_int_eq(layout_segments_disk_format(lss), -EINVAL);
	lss->lss_segs[0].ls_k = 1;
	ck_assert_int_eq(layout_segments_disk_format(lss),
			 REFFS_DISK_VERSION_2);
	lss->lss_disk_version = REFFS_DISK_VERSION_1;
	ck_assert_int_eq(layout_segments_disk_format(lss), -EINVAL);
	lss->lss_disk_version = 0;
	struct layout_segment old = {
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_files = calloc(1, sizeof(struct layout_data_file)),
	};
	ck_assert_ptr_nonnull(old.ls_files);
	ck_assert_int_eq(layout_segments_add(lss, &old), 0);
	ck_assert_int_eq(layout_segments_disk_format(lss), -EINVAL);

	layout_segments_free(lss);
}
END_TEST

/* ------------------------------------------------------------------ */
/* POSIX persistence tests                                             */
/* ------------------------------------------------------------------ */

START_TEST(test_persist_load)
{
	struct inode *inode = inode_alloc(g_posix_sb, 500);

	ck_assert_ptr_nonnull(inode);

	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(3, sizeof(struct layout_data_file));

	files[0] = make_data_file(100, 0x11, 8192);
	files[1] = make_data_file(200, 0x22, 8192);
	files[2] = make_data_file(300, 0x33, 8192);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 65536,
		.ls_k = 2,
		.ls_m = 1,
		.ls_nfiles = 3,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_files = files,
	};

	layout_segments_add(lss, &seg);
	inode->i_layout_segments = lss;

	/* Persist to disk. */
	inode_sync_to_disk(inode);

	/* Clear in-memory, re-load via backend hook. */
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);

	ck_assert_ptr_nonnull(inode->i_layout_segments);
	ck_assert_uint_eq(inode->i_layout_segments->lss_count, 1);

	struct layout_segment *ls = &inode->i_layout_segments->lss_segs[0];

	ck_assert_uint_eq(ls->ls_stripe_unit, 65536);
	ck_assert_uint_eq(ls->ls_k, 2);
	ck_assert_uint_eq(ls->ls_m, 1);
	ck_assert_uint_eq(ls->ls_nfiles, 3);
	ck_assert_uint_eq(ls->ls_layout_type, LAYOUT4_FLEX_FILES_V2);
	ck_assert_uint_eq(ls->ls_encoding_type, LAYOUT_ENCODING_UNKNOWN);
	ck_assert_uint_eq(inode->i_layout_segments->lss_disk_version,
			  REFFS_DISK_VERSION_1);
	inode->i_mode = S_IFREG | 0644;
	ls->ls_encoding_type = REFFS_ENCODING_RS_VANDERMONDE;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, NULL), -EINVAL);
	ls->ls_encoding_type = LAYOUT_ENCODING_UNKNOWN;

	/* Verify dstore IDs survived the round-trip. */
	ck_assert_uint_eq(ls->ls_files[0].ldf_dstore_id, 100);
	ck_assert_uint_eq(ls->ls_files[1].ldf_dstore_id, 200);
	ck_assert_uint_eq(ls->ls_files[2].ldf_dstore_id, 300);

	/* Verify FHs. */
	for (int i = 0; i < 8; i++) {
		ck_assert_uint_eq(ls->ls_files[0].ldf_fh[i], 0x11);
		ck_assert_uint_eq(ls->ls_files[1].ldf_fh[i], 0x22);
		ck_assert_uint_eq(ls->ls_files[2].ldf_fh[i], 0x33);
	}

	/* Verify cached attrs. */
	ck_assert_int_eq(ls->ls_files[0].ldf_size, 8192);
	ck_assert_uint_eq(ls->ls_files[0].ldf_uid, 1000);
	ck_assert_uint_eq(ls->ls_files[0].ldf_mode, 0644);

	inode_active_put(inode);
}
END_TEST

START_TEST(test_persist_load_maximum_valid_files_and_handles)
{
	struct inode *inode = inode_alloc(g_posix_sb, 502);
	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(LAYOUT_SEG_MAX_FILES, sizeof(*files));

	ck_assert_ptr_nonnull(inode);
	ck_assert_ptr_nonnull(lss);
	ck_assert_ptr_nonnull(files);
	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		files[i] = make_data_file(100 + i, (uint8_t)i, 4096);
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
		.ls_files = files,
	};

	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode->i_layout_segments = lss;
	inode_sync_to_disk(inode);
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
	ck_assert_ptr_nonnull(inode->i_layout_segments);
	ck_assert_uint_eq(inode->i_layout_segments->lss_count, 1);
	const struct layout_segment *loaded =
		&inode->i_layout_segments->lss_segs[0];

	ck_assert_uint_eq(loaded->ls_nfiles, LAYOUT_SEG_MAX_FILES);
	ck_assert_ptr_nonnull(loaded->ls_files);
	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		uint8_t expected[LAYOUT_SEG_MAX_FH];

		memset(expected, (uint8_t)i, sizeof(expected));
		ck_assert_uint_eq(loaded->ls_files[i].ldf_dstore_id, 100 + i);
		ck_assert_uint_eq(loaded->ls_files[i].ldf_fh_len,
				  LAYOUT_SEG_MAX_FH);
		ck_assert_int_eq(memcmp(loaded->ls_files[i].ldf_fh, expected,
					sizeof(expected)),
				 0);
	}
	inode_active_put(inode);
}
END_TEST

START_TEST(test_multiple_segments)
{
	struct inode *inode = inode_alloc(g_posix_sb, 501);

	ck_assert_ptr_nonnull(inode);

	struct layout_segments *lss = layout_segments_alloc();

	/* Segment 0: bytes 0-1M */
	struct layout_data_file *f1 =
		calloc(2, sizeof(struct layout_data_file));

	f1[0] = make_data_file(10, 0xAA, 524288);
	f1[1] = make_data_file(20, 0xBB, 524288);

	struct layout_segment seg1 = {
		.ls_offset = 0,
		.ls_length = 1048576,
		.ls_stripe_unit = 65536,
		.ls_k = 1,
		.ls_m = 1,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
		.ls_files = f1,
	};

	layout_segments_add(lss, &seg1);

	/* Segment 1: bytes 1M+ (continuation). */
	struct layout_data_file *f2 =
		calloc(2, sizeof(struct layout_data_file));

	f2[0] = make_data_file(30, 0xCC, 0);
	f2[1] = make_data_file(40, 0xDD, 0);

	struct layout_segment seg2 = {
		.ls_offset = 1048576,
		.ls_length = 0,
		.ls_stripe_unit = 131072,
		.ls_k = 1,
		.ls_m = 1,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_files = f2,
	};

	layout_segments_add(lss, &seg2);
	inode->i_layout_segments = lss;

	inode_sync_to_disk(inode);

	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);

	ck_assert_ptr_nonnull(inode->i_layout_segments);
	ck_assert_uint_eq(inode->i_layout_segments->lss_count, 2);

	struct layout_segment *s0 = &inode->i_layout_segments->lss_segs[0];

	ck_assert_uint_eq(s0->ls_offset, 0);
	ck_assert_uint_eq(s0->ls_length, 1048576);
	ck_assert_uint_eq(s0->ls_layout_type, LAYOUT4_FLEX_FILES);
	ck_assert_uint_eq(s0->ls_files[0].ldf_dstore_id, 10);
	ck_assert_uint_eq(s0->ls_files[1].ldf_dstore_id, 20);

	struct layout_segment *s1 = &inode->i_layout_segments->lss_segs[1];

	ck_assert_uint_eq(s1->ls_offset, 1048576);
	ck_assert_uint_eq(s1->ls_length, 0);
	ck_assert_uint_eq(s1->ls_stripe_unit, 131072);
	ck_assert_uint_eq(s1->ls_layout_type, LAYOUT4_FLEX_FILES_V2);
	ck_assert_uint_eq(s1->ls_files[0].ldf_dstore_id, 30);
	ck_assert_uint_eq(s1->ls_files[1].ldf_dstore_id, 40);

	inode_active_put(inode);
}
END_TEST

/* ------------------------------------------------------------------ */
/* lss_gen counter tests                                                */
/* ------------------------------------------------------------------ */

START_TEST(test_lss_gen_starts_at_zero)
{
	struct layout_segments *lss = layout_segments_alloc();

	ck_assert_ptr_nonnull(lss);
	ck_assert_uint_eq(
		atomic_load_explicit(&lss->lss_gen, memory_order_relaxed), 0);

	layout_segments_free(lss);
}
END_TEST

START_TEST(test_lss_gen_bumps_on_add)
{
	struct layout_segments *lss = layout_segments_alloc();

	ck_assert_ptr_nonnull(lss);

	uint64_t gen_pre =
		atomic_load_explicit(&lss->lss_gen, memory_order_relaxed);

	struct layout_data_file *files =
		calloc(1, sizeof(struct layout_data_file));

	files[0] = make_data_file(7, 0xAB, 1024);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 0,
		.ls_k = 1,
		.ls_m = 0,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
		.ls_files = files,
	};

	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);

	uint64_t gen_post =
		atomic_load_explicit(&lss->lss_gen, memory_order_relaxed);

	ck_assert_uint_gt(gen_post, gen_pre);

	/* Second add bumps again. */
	struct layout_data_file *files2 =
		calloc(1, sizeof(struct layout_data_file));

	files2[0] = make_data_file(8, 0xCD, 2048);
	seg.ls_files = files2;

	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);

	uint64_t gen_post2 =
		atomic_load_explicit(&lss->lss_gen, memory_order_relaxed);

	ck_assert_uint_gt(gen_post2, gen_post);

	layout_segments_free(lss);
}
END_TEST

START_TEST(test_lss_gen_persists_across_inode_sync)
{
	struct inode *inode = inode_alloc(g_posix_sb, 600);

	ck_assert_ptr_nonnull(inode);

	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(2, sizeof(struct layout_data_file));

	files[0] = make_data_file(50, 0xEE, 4096);
	files[1] = make_data_file(60, 0xFF, 4096);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 0,
		.ls_k = 2,
		.ls_m = 0,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
		.ls_files = files,
	};

	layout_segments_add(lss, &seg);
	inode->i_layout_segments = lss;

	uint64_t gen_pre =
		atomic_load_explicit(&lss->lss_gen, memory_order_relaxed);

	ck_assert_uint_gt(gen_pre, 0);

	/* Persist + reload via backend. */
	inode_sync_to_disk(inode);
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
	ck_assert_ptr_nonnull(inode->i_layout_segments);

	uint64_t gen_loaded = atomic_load_explicit(
		&inode->i_layout_segments->lss_gen, memory_order_relaxed);

	ck_assert_uint_eq(gen_loaded, gen_pre);

	inode_active_put(inode);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Per-segment checksum algorithm                                       */
/* ------------------------------------------------------------------ */

/*
 * The in-memory ls_checksum_algorithm survives layout_segments_add
 * and is read back from the container.  Validates the field plumbing
 * up to and including layout_segments_add's copy semantics.
 */
START_TEST(test_segment_carries_checksum_algorithm)
{
	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(1, sizeof(struct layout_data_file));

	files[0] = make_data_file(99, 0xFE, 1024);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 0,
		.ls_k = 1,
		.ls_m = 0,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32C,
		.ls_files = files,
	};

	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	ck_assert_uint_eq(lss->lss_segs[0].ls_checksum_algorithm,
			  LAYOUT_CHECKSUM_ALG_CRC32C);

	layout_segments_free(lss);
}
END_TEST

/*
 * ls_checksum_algorithm round-trips through the POSIX backend's
 * .layouts file.  Persist with CRC32C, reload, verify the value
 * comes back; persist with NONE (0) and verify the load path
 * applies the CRC32 default per layout_segment.h.
 */
START_TEST(test_persist_checksum_algorithm)
{
	struct inode *inode = inode_alloc(g_posix_sb, 700);

	ck_assert_ptr_nonnull(inode);

	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(1, sizeof(struct layout_data_file));

	files[0] = make_data_file(70, 0x77, 4096);

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 0,
		.ls_k = 1,
		.ls_m = 0,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32C,
		.ls_files = files,
	};

	layout_segments_add(lss, &seg);
	inode->i_layout_segments = lss;

	inode_sync_to_disk(inode);
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
	ck_assert_ptr_nonnull(inode->i_layout_segments);
	ck_assert_uint_eq(
		inode->i_layout_segments->lss_segs[0].ls_checksum_algorithm,
		LAYOUT_CHECKSUM_ALG_CRC32C);

	/*
	 * Now persist with NONE and verify the load path defaults to
	 * CRC32 -- the migration story for segments written before
	 * the algorithm field existed.
	 */
	inode->i_layout_segments->lss_segs[0].ls_checksum_algorithm =
		LAYOUT_CHECKSUM_ALG_NONE;
	inode_sync_to_disk(inode);
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
	ck_assert_uint_eq(
		inode->i_layout_segments->lss_segs[0].ls_checksum_algorithm,
		LAYOUT_CHECKSUM_ALG_CRC32);

	inode_active_put(inode);
}
END_TEST

/* ------------------------------------------------------------------ */
/* ldf_flags persistence                                                 */
/* ------------------------------------------------------------------ */

/*
 * The per-mirror ldf_flags field carries FFV2_DS_FLAGS_REPAIR / SPARE
 * across MDS restarts so the system does not lose track of a half-
 * repaired file.  These tests exercise the disk round-trip.
 */
START_TEST(test_ldf_flags_default_zero)
{
	struct layout_data_file ldf = make_data_file(10, 0xAA, 4096);

	ck_assert_uint_eq(ldf.ldf_flags, 0);
}
END_TEST

START_TEST(test_ldf_flags_persist_roundtrip)
{
	struct inode *inode = inode_alloc(g_posix_sb, 700);

	ck_assert_ptr_nonnull(inode);

	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(2, sizeof(struct layout_data_file));

	files[0] = make_data_file(10, 0xAA, 4096);
	files[1] = make_data_file(20, 0xBB, 4096);
	files[1].ldf_flags = FFV2_DS_FLAGS_REPAIR;

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 65536,
		.ls_k = 1,
		.ls_m = 1,
		.ls_nfiles = 2,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_files = files,
	};

	layout_segments_add(lss, &seg);
	inode->i_layout_segments = lss;

	inode_sync_to_disk(inode);
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
	ck_assert_ptr_nonnull(inode->i_layout_segments);

	struct layout_data_file *l0 =
		&inode->i_layout_segments->lss_segs[0].ls_files[0];
	struct layout_data_file *l1 =
		&inode->i_layout_segments->lss_segs[0].ls_files[1];

	ck_assert_uint_eq(l0->ldf_flags, 0);
	ck_assert_uint_eq(l1->ldf_flags, FFV2_DS_FLAGS_REPAIR);

	inode_active_put(inode);
}
END_TEST

START_TEST(test_ldf_flags_persist_combined)
{
	struct inode *inode = inode_alloc(g_posix_sb, 701);

	ck_assert_ptr_nonnull(inode);

	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files =
		calloc(1, sizeof(struct layout_data_file));

	files[0] = make_data_file(10, 0xCC, 4096);
	files[0].ldf_flags = FFV2_DS_FLAGS_REPAIR;

	struct layout_segment seg = {
		.ls_offset = 0,
		.ls_length = 0,
		.ls_stripe_unit = 65536,
		.ls_k = 1,
		.ls_m = 0,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
		.ls_files = files,
	};

	layout_segments_add(lss, &seg);
	inode->i_layout_segments = lss;

	inode_sync_to_disk(inode);
	layout_segments_free(inode->i_layout_segments);
	inode->i_layout_segments = NULL;

	ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
	ck_assert_uint_eq(
		inode->i_layout_segments->lss_segs[0].ls_files[0].ldf_flags,
		FFV2_DS_FLAGS_REPAIR);

	inode_active_put(inode);
}
END_TEST

/* ------------------------------------------------------------------ */

START_TEST(test_versioned_encoding_roundtrip)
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
		struct inode *inode = inode_alloc(g_posix_sb, 700 + i);
		struct layout_segments *lss = layout_segments_alloc();
		struct layout_data_file *files =
			calloc(cases[i].nfiles, sizeof(*files));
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
		char path[PATH_MAX];
		struct reffs_disk_header hdr;
		struct layout_segment_disk lsd;
		uint32_t count, tag;
		uint64_t gen;
		bool renamed = false;
		FILE *file;

		ck_assert_ptr_nonnull(inode);
		ck_assert_ptr_nonnull(lss);
		ck_assert_ptr_nonnull(files);
		inode->i_mode = S_IFREG | 0644;
		for (uint32_t f = 0; f < cases[i].nfiles; f++)
			files[f] = make_data_file(10 + f, 0x11 + f, 4096);
		ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
		inode->i_layout_segments = lss;
		ck_assert_int_eq(layout_segments_disk_format(lss),
				 REFFS_DISK_VERSION_2);
		ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed),
				 0);
		ck_assert(renamed);
		ck_assert_uint_eq(lss->lss_disk_version, REFFS_DISK_VERSION_2);
		uint32_t grant_encoding = LAYOUT_ENCODING_UNKNOWN;

		ck_assert_int_eq(layout_segments_ffv2_grant_ready(
					 inode, &grant_encoding),
				 0);
		ck_assert_uint_eq(grant_encoding, cases[i].encoding);

		snprintf(path, sizeof(path), "%s/sb_1/ino_%lu.layouts",
			 g_tmpdir, (unsigned long)inode->i_ino);
		file = fopen(path, "rb");
		ck_assert_ptr_nonnull(file);
		ck_assert_int_eq(fread(&hdr, 1, sizeof(hdr), file),
				 sizeof(hdr));
		ck_assert_int_eq(fread(&count, 1, sizeof(count), file),
				 sizeof(count));
		ck_assert_int_eq(fread(&gen, 1, sizeof(gen), file),
				 sizeof(gen));
		ck_assert_int_eq(fread(&lsd, 1, sizeof(lsd), file),
				 sizeof(lsd));
		ck_assert_int_eq(fread(&tag, 1, sizeof(tag), file),
				 sizeof(tag));
		ck_assert_uint_eq(hdr.rdh_magic, REFFS_DISK_MAGIC_LAY);
		ck_assert_uint_eq(hdr.rdh_version, REFFS_DISK_VERSION_2);
		ck_assert_uint_eq(count, 1);
		ck_assert_uint_eq(lsd.ls_nfiles, cases[i].nfiles);
		ck_assert_uint_eq(tag, cases[i].encoding);
		ck_assert_int_eq(fseek(file, 0, SEEK_END), 0);
		ck_assert_int_eq(
			ftell(file),
			sizeof(hdr) + sizeof(count) + sizeof(gen) +
				sizeof(lsd) + sizeof(tag) +
				cases[i].nfiles *
					sizeof(struct layout_data_file_disk));
		ck_assert_int_eq(fclose(file), 0);
		if (i == 0 && getenv("REFFS_V2_POSIX_CAPTURE")) {
			FILE *in = fopen(path, "rb");
			FILE *out =
				fopen(getenv("REFFS_V2_POSIX_CAPTURE"), "wbx");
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

		layout_segments_free(inode->i_layout_segments);
		inode->i_layout_segments = NULL;
		ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode), 0);
		ck_assert_ptr_nonnull(inode->i_layout_segments);
		lss = inode->i_layout_segments;
		ck_assert_uint_eq(lss->lss_disk_version, REFFS_DISK_VERSION_2);
		ck_assert_uint_eq(lss->lss_segs[0].ls_encoding_type,
				  cases[i].encoding);
		if (i == 0) {
			struct reffs_coding_spec saved =
				g_posix_sb->sb_default_coding;

			g_posix_sb->sb_default_coding.cs_encoding_type =
				REFFS_ENCODING_RS_VANDERMONDE;
			grant_encoding = LAYOUT_ENCODING_UNKNOWN;
			ck_assert_int_eq(layout_segments_ffv2_grant_ready(
						 inode, &grant_encoding),
					 0);
			ck_assert_uint_eq(grant_encoding, cases[i].encoding);
			g_posix_sb->sb_default_coding = saved;
		}
		lss->lss_segs[0].ls_encoding_type = LAYOUT_ENCODING_UNKNOWN;
		ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed),
				 -EINVAL);
		lss->lss_segs[0].ls_encoding_type = cases[i].encoding;
		if (i == sizeof(cases) / sizeof(cases[0]) - 1) {
			long tag_offset = sizeof(hdr) + sizeof(count) +
					  sizeof(gen) + sizeof(lsd);
			uint32_t bad = 0;

			file = fopen(path, "r+b");
			ck_assert_ptr_nonnull(file);
			ck_assert_int_eq(fseek(file, tag_offset, SEEK_SET), 0);
			ck_assert_int_eq(fwrite(&bad, 1, sizeof(bad), file),
					 sizeof(bad));
			ck_assert_int_eq(fclose(file), 0);
			layout_segments_free(inode->i_layout_segments);
			inode->i_layout_segments = NULL;
			ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode),
					 -EINVAL);
			file = fopen(path, "r+b");
			ck_assert_ptr_nonnull(file);
			ck_assert_int_eq(fseek(file, tag_offset, SEEK_SET), 0);
			bad = 0xdeadbeef;
			ck_assert_int_eq(fwrite(&bad, 1, sizeof(bad), file),
					 sizeof(bad));
			ck_assert_int_eq(fclose(file), 0);
			ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode),
					 -EINVAL);

			file = fopen(path, "r+b");
			ck_assert_ptr_nonnull(file);
			ck_assert_int_eq(fseek(file, tag_offset, SEEK_SET), 0);
			ck_assert_int_eq(fwrite(&tag, 1, sizeof(tag), file),
					 sizeof(tag));
			ck_assert_int_eq(fclose(file), 0);
			ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode),
					 0);
			layout_segments_free(inode->i_layout_segments);
			inode->i_layout_segments = NULL;

			bad = 3;
			file = fopen(path, "r+b");
			ck_assert_ptr_nonnull(file);
			ck_assert_int_eq(
				fseek(file, sizeof(uint32_t), SEEK_SET), 0);
			ck_assert_int_eq(fwrite(&bad, 1, sizeof(bad), file),
					 sizeof(bad));
			ck_assert_int_eq(fclose(file), 0);
			ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode),
					 -EOPNOTSUPP);
			file = fopen(path, "r+b");
			ck_assert_ptr_nonnull(file);
			ck_assert_int_eq(
				fseek(file, sizeof(uint32_t), SEEK_SET), 0);
			bad = REFFS_DISK_VERSION_2;
			ck_assert_int_eq(fwrite(&bad, 1, sizeof(bad), file),
					 sizeof(bad));
			ck_assert_int_eq(fclose(file), 0);
			ck_assert_int_eq(truncate(path, tag_offset + 2), 0);
			ck_assert_int_eq(g_posix_sb->sb_ops->inode_alloc(inode),
					 -EINVAL);
		}
		inode_active_put(inode);
	}
}
END_TEST

/* ------------------------------------------------------------------ */

Suite *layout_segment_suite(void)
{
	Suite *s = suite_create("Layout Segment Persistence");

	TCase *tc_mem = tcase_create("lifecycle");

	tcase_add_checked_fixture(tc_mem, setup_mem, teardown_mem);
	tcase_add_test(tc_mem, test_alloc_free);
	tcase_add_test(tc_mem, test_ffv2_layout_detection_scans_all_segments);
	tcase_add_test(tc_mem, test_ffv2_grant_requires_saved_encoding);
	tcase_add_test(tc_mem, test_ffv2_grant_refuses_unsupported_checkpoint);
	tcase_add_test(tc_mem, test_add_segment);
	tcase_add_test(tc_mem, test_lss_gen_starts_at_zero);
	tcase_add_test(tc_mem, test_lss_gen_bumps_on_add);
	tcase_add_test(tc_mem, test_segment_carries_checksum_algorithm);
	suite_add_tcase(s, tc_mem);

	TCase *tc_posix = tcase_create("persistence");

	tcase_add_checked_fixture(tc_posix, setup_posix, teardown_posix);
	tcase_add_test(tc_posix, test_persist_load);
	tcase_add_test(tc_posix, test_versioned_encoding_roundtrip);
	tcase_add_test(tc_posix,
		       test_persist_load_maximum_valid_files_and_handles);
	tcase_add_test(tc_posix, test_multiple_segments);
	tcase_add_test(tc_posix, test_lss_gen_persists_across_inode_sync);
	tcase_add_test(tc_posix, test_persist_checksum_algorithm);
	tcase_add_test(tc_mem, test_ldf_flags_default_zero);
	tcase_add_test(tc_posix, test_ldf_flags_persist_roundtrip);
	tcase_add_test(tc_posix, test_ldf_flags_persist_combined);
	suite_add_tcase(s, tc_posix);

	return s;
}

int main(void)
{
	return fs_test_run(layout_segment_suite());
}
