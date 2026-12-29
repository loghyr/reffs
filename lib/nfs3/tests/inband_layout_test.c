/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <check.h>
#include <rpc/rpc.h>
#include <rpc/auth_unix.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "nfsv3_xdr.h"
#include "nfsv42_xdr.h"
#include "reffs/dstore.h"
#include "reffs/filehandle.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/rpc.h"
#include "reffs/super_block.h"
#include "reffs/vfs.h"
#include "dstore_mock.h"
#include "fs_test_harness.h"

extern struct rpc_operations_handler nfs3_operations_handler[];

static struct super_block *test_sb;
static struct inode *test_inode;
static struct dstore_mock *test_ds;
static unsigned int read_calls;
static unsigned int write_calls;

static ssize_t mock_read(struct dstore *ds __attribute__((unused)),
			 const uint8_t *fh __attribute__((unused)),
			 uint32_t fh_len __attribute__((unused)),
			 void *buf, size_t len,
			 uint64_t offset __attribute__((unused)),
			 uint32_t uid __attribute__((unused)),
			 uint32_t gid __attribute__((unused)))
{
	read_calls++;
	memset(buf, 0x3A, len);
	return (ssize_t)len;
}

static ssize_t mock_write(struct dstore *ds __attribute__((unused)),
			  const uint8_t *fh __attribute__((unused)),
			  uint32_t fh_len __attribute__((unused)),
			  const void *buf __attribute__((unused)),
			  size_t len,
			  uint64_t offset __attribute__((unused)),
			  uint32_t uid __attribute__((unused)),
			  uint32_t gid __attribute__((unused)))
{
	write_calls++;
	return (ssize_t)len;
}

static void setup(void)
{
	reffs_test_setup_server();
	fs_test_setup();
	ck_assert_int_eq(dstore_init(), 0);
	test_sb = super_block_find(SUPER_BLOCK_ROOT_ID);
	ck_assert_ptr_nonnull(test_sb);
	test_inode = inode_alloc(test_sb,
		__atomic_add_fetch(&test_sb->sb_next_ino, 1, __ATOMIC_RELAXED));
	ck_assert_ptr_nonnull(test_inode);
	test_inode->i_mode = S_IFREG | 0666;
	read_calls = 0;
	write_calls = 0;
	test_ds = NULL;
}

static void teardown(void)
{
	if (test_ds) {
		dstore_mock_free(test_ds);
		test_ds = NULL;
	}
	if (test_inode) {
		layout_segments_free(test_inode->i_layout_segments);
		test_inode->i_layout_segments = NULL;
		inode_active_put(test_inode);
		test_inode = NULL;
	}
	super_block_put(test_sb);
	test_sb = NULL;
	fs_test_teardown();
	dstore_fini();
	reffs_test_teardown_server();
}

static struct layout_segments *make_layout(unsigned int nfiles)
{
	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files = calloc(nfiles, sizeof(*files));
	struct layout_segment seg = {
		.ls_length = 4096,
		.ls_k = nfiles,
		.ls_nfiles = nfiles,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
		.ls_files = files,
	};

	ck_assert_ptr_nonnull(lss);
	ck_assert_ptr_nonnull(files);
	for (unsigned int i = 0; i < nfiles; i++)
		files[i].ldf_dstore_id = 900 + i;
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	return lss;
}

static nfsstat3 run_read(void)
{
	struct network_file_handle nfh = {
		.nfh_sb = test_sb->sb_id,
		.nfh_ino = test_inode->i_ino,
	};
	READ3args args = { 0 };
	READ3res res = { 0 };
	struct protocol_handler ph = {
		.ph_args = &args,
		.ph_res = &res,
	};
	struct rpc_trans rt = {
		.rt_context = &ph,
	};
	nfsstat3 status;

	args.file.data.data_len = sizeof(nfh);
	args.file.data.data_val = (char *)&nfh;
	args.count = 1;
	rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	rt.rt_info.ri_cred.rc_unix.aup_uid = fs_test_uid;
	rt.rt_info.ri_cred.rc_unix.aup_gid = fs_test_gid;
	nfs3_operations_handler[NFSPROC3_READ].roh_action(&rt);
	status = res.status;
	if (status == NFS3_OK) {
		ck_assert_uint_eq(res.READ3res_u.resok.data.data_len, 1);
		ck_assert_uint_eq((uint8_t)res.READ3res_u.resok
			.data.data_val[0], 0x3A);
		free(res.READ3res_u.resok.data.data_val);
	}
	return status;
}

static nfsstat3 run_write(void)
{
	struct network_file_handle nfh = {
		.nfh_sb = test_sb->sb_id,
		.nfh_ino = test_inode->i_ino,
	};
	char byte = 0x5A;
	WRITE3args args = { 0 };
	WRITE3res res = { 0 };
	struct protocol_handler ph = {
		.ph_args = &args,
		.ph_res = &res,
	};
	struct rpc_trans rt = {
		.rt_context = &ph,
	};

	args.file.data.data_len = sizeof(nfh);
	args.file.data.data_val = (char *)&nfh;
	args.count = 1;
	args.data.data_len = 1;
	args.data.data_val = &byte;
	args.stable = FILE_SYNC;
	rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	rt.rt_info.ri_cred.rc_unix.aup_uid = fs_test_uid;
	rt.rt_info.ri_cred.rc_unix.aup_gid = fs_test_gid;
	nfs3_operations_handler[NFSPROC3_WRITE].roh_action(&rt);
	if (res.status == NFS3_OK)
		ck_assert_uint_eq(res.WRITE3res_u.resok.count, 1);
	return res.status;
}

static nfsstat3 run_setattr(bool set_size, uint64_t size,
			   bool set_mode, uint32_t mode)
{
	struct network_file_handle nfh = {
		.nfh_sb = test_sb->sb_id,
		.nfh_ino = test_inode->i_ino,
	};
	SETATTR3args args = { 0 };
	SETATTR3res res = { 0 };
	struct protocol_handler ph = {
		.ph_args = &args,
		.ph_res = &res,
	};
	struct rpc_trans rt = {
		.rt_context = &ph,
	};

	args.object.data.data_len = sizeof(nfh);
	args.object.data.data_val = (char *)&nfh;
	args.new_attributes.size.set_it = set_size;
	args.new_attributes.size.set_size3_u.size = size;
	args.new_attributes.mode.set_it = set_mode;
	args.new_attributes.mode.set_mode3_u.mode = mode;
	rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	rt.rt_info.ri_cred.rc_unix.aup_uid = 0;
	rt.rt_info.ri_cred.rc_unix.aup_gid = 0;
	nfs3_operations_handler[NFSPROC3_SETATTR].roh_action(&rt);
	return res.status;
}

static void assert_refused(nfsstat3 status)
{
	int64_t old_size = test_inode->i_size;
	struct data_block *old_db = test_inode->i_db;

	ck_assert_int_eq(run_read(), status);
	ck_assert_int_eq(run_write(), status);
	ck_assert_int_eq(test_inode->i_size, old_size);
	ck_assert_ptr_eq(test_inode->i_db, old_db);
	ck_assert_uint_eq(read_calls, 0);
	ck_assert_uint_eq(write_calls, 0);
}

START_TEST(test_refuses_two_data_files)
{
	test_inode->i_layout_segments = make_layout(2);
	test_ds = dstore_mock_alloc(900);
	ck_assert_ptr_nonnull(test_ds);
	test_ds->dm_ops.read = mock_read;
	test_ds->dm_ops.write = mock_write;
	assert_refused(NFS3ERR_IO);
}
END_TEST

START_TEST(test_refuses_two_segments)
{
	struct layout_data_file *second = calloc(1, sizeof(*second));
	struct layout_segment seg = {
		.ls_offset = 4096,
		.ls_length = 4096,
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
		.ls_files = second,
	};

	ck_assert_ptr_nonnull(second);
	second->ldf_dstore_id = 901;
	test_inode->i_layout_segments = make_layout(1);
	ck_assert_int_eq(layout_segments_add(test_inode->i_layout_segments,
					      &seg), 0);
	assert_refused(NFS3ERR_IO);
}
END_TEST

START_TEST(test_refuses_missing_dstore)
{
	test_inode->i_layout_segments = make_layout(1);
	assert_refused(NFS3ERR_JUKEBOX);
}
END_TEST

START_TEST(test_refuses_dstore_without_io_ops)
{
	test_inode->i_layout_segments = make_layout(1);
	test_ds = dstore_mock_alloc(900);
	ck_assert_ptr_nonnull(test_ds);
	assert_refused(NFS3ERR_IO);
}
END_TEST

START_TEST(test_single_file_uses_remote_dstore)
{
	test_inode->i_layout_segments = make_layout(1);
	test_ds = dstore_mock_alloc(900);
	ck_assert_ptr_nonnull(test_ds);
	test_ds->dm_ops.read = mock_read;
	test_ds->dm_ops.write = mock_write;
	ck_assert_int_eq(run_read(), NFS3_OK);
	ck_assert_int_eq(run_write(), NFS3_OK);
	ck_assert_uint_eq(read_calls, 1);
	ck_assert_uint_eq(write_calls, 1);
	ck_assert_ptr_null(test_inode->i_db);
}
END_TEST

START_TEST(test_ffv2_single_file_refuses_mds_io)
{
	test_inode->i_layout_segments = make_layout(1);
	test_inode->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	test_ds = dstore_mock_alloc(900);
	ck_assert_ptr_nonnull(test_ds);
	test_ds->dm_ops.read = mock_read;
	test_ds->dm_ops.write = mock_write;
	assert_refused(NFS3ERR_IO);
}
END_TEST

START_TEST(test_layout_refuses_v3_size_but_allows_metadata)
{
	mode_t old_mode = test_inode->i_mode;

	test_inode->i_layout_segments = make_layout(1);
	test_inode->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	ck_assert_int_eq(run_setattr(true, 8, true, 0600), NFS3ERR_IO);
	ck_assert_int_eq(test_inode->i_size, 0);
	ck_assert_ptr_null(test_inode->i_db);
	ck_assert_uint_eq(test_inode->i_mode, old_mode);

	ck_assert_int_eq(run_setattr(false, 0, true, 0644), NFS3_OK);
	ck_assert_uint_eq(test_inode->i_mode, S_IFREG | 0644);
	ck_assert_ptr_null(test_inode->i_db);

	layout_segments_free(test_inode->i_layout_segments);
	test_inode->i_layout_segments = NULL;
	ck_assert_int_eq(run_setattr(true, 8, false, 0), NFS3_OK);
	ck_assert_int_eq(test_inode->i_size, 8);
	ck_assert_ptr_nonnull(test_inode->i_db);
}
END_TEST

START_TEST(test_legacy_layout_refuses_v3_size)
{
	test_inode->i_layout_segments = make_layout(1);
	ck_assert_int_eq(run_setattr(true, 8, false, 0), NFS3ERR_IO);
	ck_assert_int_eq(test_inode->i_size, 0);
	ck_assert_ptr_null(test_inode->i_db);
}
END_TEST

START_TEST(test_unchecked_create_refuses_existing_layout_size)
{
	struct inode *root = inode_find(test_sb, INODE_ROOT_ID);
	struct inode *file = NULL;
	struct authunix_parms ap = { .aup_uid = 0, .aup_gid = 0 };
	struct reffs_sattr initial = { .size_set = true, .size = 8 };
	struct network_file_handle nfh = {
		.nfh_sb = test_sb->sb_id,
		.nfh_ino = INODE_ROOT_ID,
	};
	CREATE3args args = { 0 };
	CREATE3res res = { 0 };
	struct protocol_handler ph = { .ph_args = &args, .ph_res = &res };
	struct rpc_trans rt = { .rt_context = &ph };
	struct data_block *old_db;
	char name[] = "layout-create";

	ck_assert_ptr_nonnull(root);
	ck_assert_int_eq(vfs_create(root, name, 0666, &ap, &file, NULL,
				    NULL), 0);
	ck_assert_ptr_nonnull(file);
	ck_assert_int_eq(vfs_setattr(file, &initial, NULL), 0);
	old_db = file->i_db;
	ck_assert_ptr_nonnull(old_db);
	file->i_layout_segments = make_layout(1);
	file->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;

	args.where.dir.data.data_len = sizeof(nfh);
	args.where.dir.data.data_val = (char *)&nfh;
	args.where.name = name;
	args.how.mode = UNCHECKED;
	args.how.createhow3_u.obj_attributes.size.set_it = TRUE;
	args.how.createhow3_u.obj_attributes.size.set_size3_u.size = 0;
	rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	rt.rt_info.ri_cred.rc_unix.aup_uid = 0;
	rt.rt_info.ri_cred.rc_unix.aup_gid = 0;
	nfs3_operations_handler[NFSPROC3_CREATE].roh_action(&rt);
	ck_assert_int_eq(res.status, NFS3ERR_IO);
	ck_assert_int_eq(file->i_size, 8);
	ck_assert_ptr_eq(file->i_db, old_db);
	ck_assert_uint_eq(file->i_mode, S_IFREG | 0666);

	args.how.createhow3_u.obj_attributes.size.set_it = FALSE;
	args.how.createhow3_u.obj_attributes.mode.set_it = TRUE;
	args.how.createhow3_u.obj_attributes.mode.set_mode3_u.mode = 0600;
	memset(&res, 0, sizeof(res));
	nfs3_operations_handler[NFSPROC3_CREATE].roh_action(&rt);
	ck_assert_int_eq(res.status, NFS3_OK);
	ck_assert_int_eq(file->i_size, 8);
	ck_assert_uint_eq(file->i_mode, S_IFREG | 0600);
	free(res.CREATE3res_u.resok.obj.post_op_fh3_u.handle.data.data_val);

	layout_segments_free(file->i_layout_segments);
	file->i_layout_segments = NULL;
	args.how.createhow3_u.obj_attributes.size.set_it = TRUE;
	memset(&res, 0, sizeof(res));
	nfs3_operations_handler[NFSPROC3_CREATE].roh_action(&rt);
	ck_assert_int_eq(res.status, NFS3_OK);
	ck_assert_int_eq(file->i_size, 0);
	free(res.CREATE3res_u.resok.obj.post_op_fh3_u.handle.data.data_val);
	ck_assert_int_eq(vfs_remove(root, name, &ap, NULL, NULL), 0);
	inode_active_put(file);
	inode_active_put(root);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("NFSv3 in-band layout safety");
	TCase *tc = tcase_create("direct handler");

	tcase_add_checked_fixture(tc, setup, teardown);
	tcase_add_test(tc, test_refuses_two_data_files);
	tcase_add_test(tc, test_refuses_two_segments);
	tcase_add_test(tc, test_refuses_missing_dstore);
	tcase_add_test(tc, test_refuses_dstore_without_io_ops);
	tcase_add_test(tc, test_single_file_uses_remote_dstore);
	tcase_add_test(tc, test_ffv2_single_file_refuses_mds_io);
	tcase_add_test(tc, test_layout_refuses_v3_size_but_allows_metadata);
	tcase_add_test(tc, test_legacy_layout_refuses_v3_size);
	tcase_add_test(tc, test_unchecked_create_refuses_existing_layout_size);
	suite_add_tcase(suite, tc);
	return fs_test_run(suite);
}
