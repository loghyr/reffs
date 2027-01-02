/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * reflected_getattr_test -- DS fan-out trigger and dedup logic.
 *
 * Tests that COMPOUND_DS_ATTRS_REFRESHED is set and cleared correctly,
 * and that inode_has_write_layout() reports the right state.
 *
 * Group A: inode_has_write_layout() baseline (no compound needed).
 *   Manually inserts layout_stateid entries via cds_lfht_add (same
 *   pattern as stateid_unhash.c) without requiring a live client.
 *
 * Group B: PUTFH must clear COMPOUND_DS_ATTRS_REFRESHED when switching
 *   inodes (gap G1).  Calls nfs4_op_putfh() directly with two inodes.
 *
 * Group C: SETATTR(size) fan-out (gap G2).  Calls nfs4_op_setattr()
 *   with FATTR4_SIZE, a dstore mock, and layout segments attached to
 *   the inode.  Verifies async fan-out fires and sets the flag.
 *
 * Group D: nfs4_layout_implicit_return_rw() -- implicit layout return
 *   (G3/G4 logic).  Calls the helper directly with a real test client
 *   and layout_stateid_alloc'd stateids.  Tests that the RW bit is
 *   cleared and no async fan-out fires when there are no layout segs.
 *
 * Group E: DELEGRETURN implicit layout return (G4).  Calls
 *   nfs4_op_delegreturn() with a real delegation stateid.  Tests that
 *   an async reflected GETATTR fan-out fires when a write layout is
 *   outstanding at DELEGRETURN time.
 *
 * Group F: LAYOUTERROR and LAYOUTSTATS -- no fencing path.
 *   Tests that verify these ops return the expected status and that
 *   LAYOUTSTATS always returns NFS4ERR_NOTSUPP.
 *
 * Group G: LAYOUTGET standalone.  Tests early-exit paths: missing
 *   filehandle, disabled layout type, and no dstores registered.
 *
 * Group H: LAYOUTCOMMIT (Option B).
 *   Tests that verify LAYOUTCOMMIT updates i_size but NOT i_mtime,
 *   and that it returns 0 (sync) in all cases.
 *
 * Group J: FFv2 LAYOUTRETURN with an unhandled local error report.
 *   A nonempty report retains layout state; an empty report releases it.
 *
 * The cases below cover the reflected-GETATTR behavior exercised by
 * the test fixture.
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <limits.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>

#include <urcu.h>
#include <urcu/rculfhash.h>

#include <check.h>
#include <openssl/sha.h>

#include "nfsv42_xdr.h"
#include "reffs/rpc.h"
#include "reffs/io.h"
#include "reffs/server.h"
#include "reffs/task.h"
#include "reffs/time.h"
#include "reffs/inode.h"
#include "reffs/data_block.h"
#include "reffs/backend.h"
#include "reffs/super_block.h"
#include "reffs/filehandle.h"
#include "reffs/stateid.h"
#include "nfs4/compound.h"
#include "nfs4/ops.h"
#include "nfs4/attr.h"
#include "nfs4/stateid.h"
#include "nfs4/client.h"
#include "nfs4/cb.h"
#include "nfs4/session.h"
#include "nfs4/client_persist.h"
#include "nfs4_test_harness.h"

#include "reffs/dstore.h"
#include "reffs/ffv2_prototype.h"
#include "reffs/fixed_inventory.h"
#include "reffs/fixed_layout.h"
#include "reffs/layout_segment.h"
#include "reffs/runway.h"
#include "reffs/vfs.h"
#include "dstore_mock.h"

int layoutget_settle_files(struct layout_data_file *files, uint32_t nfiles,
			   bool chunked, uint32_t fence_min,
			   uint32_t fence_max);

/* ------------------------------------------------------------------ */
/* Shared test fixture                                                 */
/* ------------------------------------------------------------------ */

static struct super_block *test_sb;
static struct inode *inode_a;
static struct inode *inode_b;

static void rg_setup(void)
{
	nfs4_test_setup();
	test_sb = super_block_find(SUPER_BLOCK_ROOT_ID);
	ck_assert_ptr_nonnull(test_sb);

	/*
	 * Allocate two fresh inodes with distinct ino numbers.
	 * inode_alloc(sb, 0) uses ino=0 as a literal hash key, so two
	 * calls with ino=0 return the same inode.  Use sb_next_ino to
	 * assign unique numbers, matching the pattern in
	 * super_block_dirent_create().
	 */
	uint64_t ino_a =
		__atomic_add_fetch(&test_sb->sb_next_ino, 1, __ATOMIC_RELAXED);
	inode_a = inode_alloc(test_sb, ino_a);
	ck_assert_ptr_nonnull(inode_a);

	uint64_t ino_b =
		__atomic_add_fetch(&test_sb->sb_next_ino, 1, __ATOMIC_RELAXED);
	inode_b = inode_alloc(test_sb, ino_b);
	ck_assert_ptr_nonnull(inode_b);
}

static void rg_teardown(void)
{
	if (inode_a) {
		inode_active_put(inode_a);
		inode_a = NULL;
	}
	if (inode_b) {
		inode_active_put(inode_b);
		inode_b = NULL;
	}
	if (test_sb) {
		super_block_put(test_sb);
		test_sb = NULL;
	}
	nfs4_test_teardown();
}

/* ------------------------------------------------------------------ */
/* Helper: manually insert a layout_stateid into inode->i_stateids.  */
/*                                                                    */
/* We bypass layout_stateid_alloc (which requires a live client) so  */
/* Group A tests can exercise inode_has_write_layout() in isolation.  */
/* ------------------------------------------------------------------ */

static void insert_layout_stateid(struct inode *inode,
				  struct layout_stateid *ls,
				  uint64_t iomode_bits)
{
	memset(ls, 0, sizeof(*ls));
	ls->ls_state = iomode_bits;
	ls->ls_stid.s_inode = inode;
	ls->ls_stid.s_id = 99;
	ls->ls_stid.s_tag = Layout_Stateid;

	cds_lfht_node_init(&ls->ls_stid.s_inode_node);
	rcu_read_lock();
	ls->ls_stid.s_state = STID_IS_INODE_HASHED;
	cds_lfht_add(inode->i_stateids, 99, &ls->ls_stid.s_inode_node);
	rcu_read_unlock();
}

static void remove_layout_stateid(struct layout_stateid *ls)
{
	rcu_read_lock();
	cds_lfht_del(ls->ls_stid.s_inode->i_stateids,
		     &ls->ls_stid.s_inode_node);
	rcu_read_unlock();
}

/* ------------------------------------------------------------------ */
/* Group A: inode_has_write_layout() baseline                         */
/* ------------------------------------------------------------------ */

/*
 * An inode with no layout stateids has no write layout.
 */
START_TEST(test_inode_has_no_layout)
{
	ck_assert(!inode_has_write_layout(inode_a));
}
END_TEST

/*
 * A layout stateid with only the READ iomode bit set is not a write layout.
 */
START_TEST(test_inode_has_read_only_layout)
{
	struct layout_stateid ls;

	insert_layout_stateid(inode_a, &ls, LAYOUT_STATEID_IOMODE_READ);

	ck_assert(!inode_has_write_layout(inode_a));

	remove_layout_stateid(&ls);
}
END_TEST

/*
 * A layout stateid with LAYOUT_STATEID_IOMODE_RW set IS a write layout.
 */
START_TEST(test_inode_has_write_layout_rw)
{
	struct layout_stateid ls;

	insert_layout_stateid(inode_a, &ls, LAYOUT_STATEID_IOMODE_RW);

	ck_assert(inode_has_write_layout(inode_a));

	remove_layout_stateid(&ls);
}
END_TEST

/*
 * A layout stateid with both READ and RW bits set is a write layout.
 */
START_TEST(test_inode_has_write_layout_both_bits)
{
	struct layout_stateid ls;

	insert_layout_stateid(inode_a, &ls,
			      LAYOUT_STATEID_IOMODE_READ |
				      LAYOUT_STATEID_IOMODE_RW);

	ck_assert(inode_has_write_layout(inode_a));

	remove_layout_stateid(&ls);
}
END_TEST

/*
 * After clearing the RW bit the stateid is no longer a write layout.
 */
START_TEST(test_inode_write_layout_cleared)
{
	struct layout_stateid ls;

	insert_layout_stateid(inode_a, &ls, LAYOUT_STATEID_IOMODE_RW);

	ck_assert(inode_has_write_layout(inode_a));

	__atomic_and_fetch(&ls.ls_state, ~LAYOUT_STATEID_IOMODE_RW,
			   __ATOMIC_ACQ_REL);

	ck_assert(!inode_has_write_layout(inode_a));

	remove_layout_stateid(&ls);
}
END_TEST

/*
 * inode_has_write_layout is per-inode: a write layout on inode A
 * does not affect inode B.
 */
START_TEST(test_write_layout_per_inode)
{
	struct layout_stateid ls;

	insert_layout_stateid(inode_a, &ls, LAYOUT_STATEID_IOMODE_RW);

	ck_assert(inode_has_write_layout(inode_a));
	ck_assert(!inode_has_write_layout(inode_b));

	remove_layout_stateid(&ls);
}
END_TEST

/*
 * NULL inode returns false without crashing.
 */
START_TEST(test_has_write_layout_null_inode)
{
	ck_assert(!inode_has_write_layout(NULL));
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group B: PUTFH must clear COMPOUND_DS_ATTRS_REFRESHED (gap G1)     */
/* ------------------------------------------------------------------ */

/*
 * Compound context used by Group B tests.
 */
struct rg_ctx {
	struct rpc_trans rt;
	struct task task;
	struct compound *compound;
};

static struct rg_ctx *make_rg_ctx(unsigned int nops)
{
	struct rg_ctx *ctx = calloc(1, sizeof(*ctx));

	ck_assert_ptr_nonnull(ctx);

	atomic_store_explicit(&ctx->task.t_state, TASK_RUNNING,
			      memory_order_relaxed);
	ctx->rt.rt_task = &ctx->task;
	ctx->rt.rt_fd = -1;

	struct compound *c = calloc(1, sizeof(*c));

	ck_assert_ptr_nonnull(c);
	c->c_rt = &ctx->rt;
	c->c_args = calloc(1, sizeof(COMPOUND4args));
	c->c_res = calloc(1, sizeof(COMPOUND4res));
	ck_assert_ptr_nonnull(c->c_args);
	ck_assert_ptr_nonnull(c->c_res);

	if (nops > 0) {
		c->c_args->argarray.argarray_len = nops;
		c->c_args->argarray.argarray_val =
			calloc(nops, sizeof(nfs_argop4));
		ck_assert_ptr_nonnull(c->c_args->argarray.argarray_val);

		c->c_res->resarray.resarray_len = nops;
		c->c_res->resarray.resarray_val =
			calloc(nops, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(c->c_res->resarray.resarray_val);
	}

	c->c_server_state = server_state_find();
	ck_assert_ptr_nonnull(c->c_server_state);

	ctx->rt.rt_compound = c;
	ctx->compound = c;

	return ctx;
}

static void free_rg_ctx(struct rg_ctx *ctx)
{
	if (!ctx)
		return;

	struct compound *c = ctx->compound;

	if (c) {
		server_state_put(c->c_server_state);
		inode_active_put(c->c_inode);
		super_block_put(c->c_curr_sb);
		super_block_put(c->c_saved_sb);
		stateid_put(c->c_curr_stid);
		stateid_put(c->c_saved_stid);
		if (c->c_args) {
			for (u_int i = 0; i < c->c_args->argarray.argarray_len;
			     i++) {
				nfs_argop4 *a =
					&c->c_args->argarray.argarray_val[i];
				if (a->argop == OP_PUTFH)
					free(a->nfs_argop4_u.opputfh.object
						     .nfs_fh4_val);
				/*
				 * Free bitmap4_val allocated by bitmap4_copy()
				 * in nattr_to_inode -> SETATTR attrsset.
				 * Must be done before freeing c_args (resop is
				 * not set in unit tests; match via argop).
				 */
				if (a->argop == OP_SETATTR && c->c_res &&
				    i < c->c_res->resarray.resarray_len)
					bitmap4_destroy(
						&c->c_res->resarray
							 .resarray_val[i]
							 .nfs_resop4_u.opsetattr
							 .attrsset);
			}
			free(c->c_args->argarray.argarray_val);
			free(c->c_args);
		}
		if (c->c_res) {
			free(c->c_res->resarray.resarray_val);
			free(c->c_res);
		}
		free(c);
	}
	free(ctx);
}

/*
 * Set up a PUTFH arg for slot idx pointing at the given inode.
 */
static void set_putfh_arg(struct rg_ctx *ctx, unsigned int idx,
			  struct inode *inode)
{
	nfs_argop4 *a = &ctx->compound->c_args->argarray.argarray_val[idx];

	a->argop = OP_PUTFH;

	struct network_file_handle *nfh = calloc(1, sizeof(*nfh));

	ck_assert_ptr_nonnull(nfh);
	nfh->nfh_vers = FILEHANDLE_VERSION_1;
	nfh->nfh_sb = inode->i_sb->sb_id;
	nfh->nfh_ino = inode->i_ino;

	a->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)nfh;
	a->nfs_argop4_u.opputfh.object.nfs_fh4_len = sizeof(*nfh);
}

static void expect_getfh_v1(struct rg_ctx *ctx, unsigned int idx, uint64_t sb,
			    uint64_t ino)
{
	struct compound *c = ctx->compound;
	GETFH4res *res;
	struct network_file_handle nfh;

	c->c_curr_op = idx;
	c->c_args->argarray.argarray_val[idx].argop = OP_GETFH;
	ck_assert_int_eq(nfs4_op_getfh(c), 0);
	res = &c->c_res->resarray.resarray_val[idx].nfs_resop4_u.opgetfh;
	ck_assert_int_eq(res->status, NFS4_OK);
	ck_assert_uint_eq(res->GETFH4res_u.resok4.object.nfs_fh4_len,
			  sizeof(nfh));
	memcpy(&nfh, res->GETFH4res_u.resok4.object.nfs_fh4_val, sizeof(nfh));
	ck_assert_uint_eq(nfh.nfh_vers, FILEHANDLE_VERSION_CURR);
	ck_assert_uint_eq(nfh.nfh_reserved_1, 0);
	ck_assert_uint_eq(nfh.nfh_reserved_2, 0);
	ck_assert_uint_eq(nfh.nfh_reserved_3, 0);
	ck_assert_uint_eq(nfh.nfh_sb, sb);
	ck_assert_uint_eq(nfh.nfh_ino, ino);
	free(res->GETFH4res_u.resok4.object.nfs_fh4_val);
	res->GETFH4res_u.resok4.object.nfs_fh4_val = NULL;
}

START_TEST(test_getfh_emits_v1_after_putrootfh)
{
	struct rg_ctx *ctx = make_rg_ctx(2);
	struct compound *c = ctx->compound;

	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_PUTROOTFH;
	ck_assert_int_eq(nfs4_op_putrootfh(c), 0);
	ck_assert_int_eq(c->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opputrootfh.status,
			 NFS4_OK);
	expect_getfh_v1(ctx, 1, SUPER_BLOCK_ROOT_ID, INODE_ROOT_ID);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_getfh_emits_v1_after_putfh)
{
	struct rg_ctx *ctx = make_rg_ctx(3);
	struct compound *c = ctx->compound;
	struct network_file_handle *nfh;

	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_PUTROOTFH;
	ck_assert_int_eq(nfs4_op_putrootfh(c), 0);
	ck_assert_int_eq(c->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opputrootfh.status,
			 NFS4_OK);
	set_putfh_arg(ctx, 1, inode_a);
	nfh = (struct network_file_handle *)c->c_args->argarray.argarray_val[1]
		      .nfs_argop4_u.opputfh.object.nfs_fh4_val;
	nfh->nfh_vers = FILEHANDLE_VERSION_CURR;
	c->c_curr_op = 1;
	ck_assert_int_eq(nfs4_op_putfh(c), 0);
	ck_assert_int_eq(
		c->c_res->resarray.resarray_val[1].nfs_resop4_u.opputfh.status,
		NFS4_OK);
	expect_getfh_v1(ctx, 2, inode_a->i_sb->sb_id, inode_a->i_ino);
	free_rg_ctx(ctx);
}
END_TEST

/*
 * Point the compound's current filehandle at inode and populate
 * c_curr_sb and c_inode so the PUTFH handler sees a real prior state.
 *
 * Must be called before any PUTFH that is meant to SWITCH inodes.
 */
static void set_compound_current_inode(struct rg_ctx *ctx, struct inode *inode)
{
	struct compound *c = ctx->compound;

	super_block_put(c->c_curr_sb);
	c->c_curr_sb = super_block_get(inode->i_sb);

	inode_active_put(c->c_inode);
	c->c_inode = inode;
	inode_active_get(inode);

	c->c_curr_nfh.nfh_sb = inode->i_sb->sb_id;
	c->c_curr_nfh.nfh_ino = inode->i_ino;
}

static struct layout_segments *make_inband_layout(unsigned int nfiles)
{
	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files = calloc(nfiles, sizeof(*files));
	struct layout_segment seg = {
		.ls_length = 4096,
		.ls_k = nfiles,
		.ls_nfiles = nfiles,
		.ls_files = files,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
	};

	ck_assert_ptr_nonnull(lss);
	ck_assert_ptr_nonnull(files);
	for (unsigned int i = 0; i < nfiles; i++)
		files[i].ldf_dstore_id = 900 + i;
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	return lss;
}

static void inband_assert_refused(bool write, nfsstat4 expected)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	char byte = 0x5A;
	int64_t old_size = inode_a->i_size;
	struct data_block *old_db = inode_a->i_db;
	uint16_t old_mode;

	inode_a->i_mode = S_IFREG | 0666;
	inode_a->i_mode |= S_ISUID;
	old_mode = inode_a->i_mode;
	set_compound_current_inode(ctx, inode_a);
	c->c_ap.aup_uid = 12345;
	if (write) {
		WRITE4args *args = &c->c_args->argarray.argarray_val[0]
					    .nfs_argop4_u.opwrite;

		c->c_args->argarray.argarray_val[0].argop = OP_WRITE;
		args->data.data_val = &byte;
		args->data.data_len = 1;
		ck_assert_int_eq(nfs4_op_write(c), 0);
		ck_assert_int_eq(c->c_res->resarray.resarray_val[0]
					 .nfs_resop4_u.opwrite.status,
				 expected);
	} else {
		c->c_args->argarray.argarray_val[0].argop = OP_READ;
		c->c_args->argarray.argarray_val[0].nfs_argop4_u.opread.count =
			1;
		ck_assert_int_eq(nfs4_op_read(c), 0);
		ck_assert_int_eq(c->c_res->resarray.resarray_val[0]
					 .nfs_resop4_u.opread.status,
				 expected);
	}
	ck_assert_int_eq(inode_a->i_size, old_size);
	ck_assert_ptr_eq(inode_a->i_db, old_db);
	ck_assert_uint_eq(inode_a->i_mode, old_mode);
	free_rg_ctx(ctx);
}

START_TEST(test_inband_refuses_two_data_files)
{
	inode_a->i_layout_segments = make_inband_layout(2);
	inband_assert_refused(false, NFS4ERR_IO);
	inband_assert_refused(true, NFS4ERR_IO);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
}
END_TEST

START_TEST(test_inband_refuses_missing_single_dstore)
{
	inode_a->i_layout_segments = make_inband_layout(1);
	inband_assert_refused(false, NFS4ERR_DELAY);
	inband_assert_refused(true, NFS4ERR_DELAY);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
}
END_TEST

START_TEST(test_inband_refuses_dstore_without_io_ops)
{
	struct dstore_mock *dm = dstore_mock_alloc(900);

	ck_assert_ptr_nonnull(dm);
	inode_a->i_layout_segments = make_inband_layout(1);
	inband_assert_refused(false, NFS4ERR_IO);
	inband_assert_refused(true, NFS4ERR_IO);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_inband_refuses_multiple_segments)
{
	struct layout_segments *lss = make_inband_layout(1);
	struct layout_data_file *second = calloc(1, sizeof(*second));
	struct layout_segment seg = {
		.ls_offset = 4096,
		.ls_length = 4096,
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_files = second,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
	};

	ck_assert_ptr_nonnull(second);
	second->ldf_dstore_id = 901;
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode_a->i_layout_segments = lss;
	inband_assert_refused(false, NFS4ERR_IO);
	inband_assert_refused(true, NFS4ERR_IO);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
}
END_TEST

static unsigned int inband_read_calls;
static unsigned int inband_write_calls;

static ssize_t inband_mock_read(struct dstore *ds __attribute__((unused)),
				const uint8_t *fh __attribute__((unused)),
				uint32_t fh_len __attribute__((unused)),
				void *buf, size_t len,
				uint64_t offset __attribute__((unused)),
				uint32_t uid __attribute__((unused)),
				uint32_t gid __attribute__((unused)))
{
	inband_read_calls++;
	memset(buf, 0x3A, len);
	return (ssize_t)len;
}

static ssize_t inband_mock_write(struct dstore *ds __attribute__((unused)),
				 const uint8_t *fh __attribute__((unused)),
				 uint32_t fh_len __attribute__((unused)),
				 const void *buf __attribute__((unused)),
				 size_t len,
				 uint64_t offset __attribute__((unused)),
				 uint32_t uid __attribute__((unused)),
				 uint32_t gid __attribute__((unused)))
{
	inband_write_calls++;
	return (ssize_t)len;
}

START_TEST(test_inband_single_file_uses_remote_dstore)
{
	struct dstore_mock *dm = dstore_mock_alloc(900);
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	char byte = 0x5A;
	READ4res *read_res;
	WRITE4res *write_res;

	ck_assert_ptr_nonnull(dm);
	dm->dm_ops.read = inband_mock_read;
	dm->dm_ops.write = inband_mock_write;
	inband_read_calls = 0;
	inband_write_calls = 0;
	inode_a->i_layout_segments = make_inband_layout(1);
	inode_a->i_mode = S_IFREG | 0666;
	set_compound_current_inode(ctx, inode_a);

	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_READ;
	c->c_args->argarray.argarray_val[0].nfs_argop4_u.opread.count = 1;
	ck_assert_int_eq(nfs4_op_read(c), 0);
	read_res = &c->c_res->resarray.resarray_val[0].nfs_resop4_u.opread;
	ck_assert_int_eq(read_res->status, NFS4_OK);
	ck_assert_uint_eq(read_res->READ4res_u.resok4.data.data_len, 1);
	ck_assert_uint_eq((uint8_t)read_res->READ4res_u.resok4.data.data_val[0],
			  0x3A);
	ck_assert_uint_eq(inband_read_calls, 1);
	free(read_res->READ4res_u.resok4.data.data_val);
	read_res->READ4res_u.resok4.data.data_val = NULL;

	c->c_args->argarray.argarray_val[0].argop = OP_WRITE;
	c->c_args->argarray.argarray_val[0].nfs_argop4_u.opwrite.data.data_val =
		&byte;
	c->c_args->argarray.argarray_val[0].nfs_argop4_u.opwrite.data.data_len =
		1;
	ck_assert_int_eq(nfs4_op_write(c), 0);
	write_res = &c->c_res->resarray.resarray_val[0].nfs_resop4_u.opwrite;
	ck_assert_int_eq(write_res->status, NFS4_OK);
	ck_assert_uint_eq(write_res->WRITE4res_u.resok4.count, 1);
	ck_assert_uint_eq(inband_write_calls, 1);
	ck_assert_ptr_null(inode_a->i_db);

	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_inband_ffv2_single_file_refuses_mds_io)
{
	struct dstore_mock *dm = dstore_mock_alloc(900);

	ck_assert_ptr_nonnull(dm);
	dm->dm_ops.read = inband_mock_read;
	dm->dm_ops.write = inband_mock_write;
	inband_read_calls = 0;
	inband_write_calls = 0;
	inode_a->i_layout_segments = make_inband_layout(1);
	inode_a->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	inband_assert_refused(false, NFS4ERR_IO);
	inband_assert_refused(true, NFS4ERR_IO);
	ck_assert_uint_eq(inband_read_calls, 0);
	ck_assert_uint_eq(inband_write_calls, 0);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_ffv2_refuses_other_local_data_ops)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	nfs_argop4 *arg = &c->c_args->argarray.argarray_val[0];
	nfs_resop4 *res = &c->c_res->resarray.resarray_val[0];
	struct data_block *old_db = inode_a->i_db;
	int64_t old_size = inode_a->i_size;

	inode_a->i_mode = S_IFREG | 0666;
	inode_a->i_layout_segments = make_inband_layout(1);
	inode_a->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	set_compound_current_inode(ctx, inode_a);

	arg->argop = OP_READ_PLUS;
	arg->nfs_argop4_u.opread_plus.rpa_count = 1;
	ck_assert_int_eq(nfs4_op_read_plus(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opread_plus.rp_status, NFS4ERR_IO);

	arg->argop = OP_SEEK;
	arg->nfs_argop4_u.opseek.sa_what = NFS4_CONTENT_DATA;
	ck_assert_int_eq(nfs4_op_seek(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opseek.sa_status, NFS4ERR_IO);

	arg->argop = OP_ALLOCATE;
	arg->nfs_argop4_u.opallocate.aa_length = 1;
	ck_assert_int_eq(nfs4_op_allocate(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opallocate.ar_status, NFS4ERR_IO);

	arg->argop = OP_DEALLOCATE;
	arg->nfs_argop4_u.opdeallocate.da_length = 1;
	ck_assert_int_eq(nfs4_op_deallocate(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opdeallocate.dr_status, NFS4ERR_IO);

	ck_assert_ptr_eq(inode_a->i_db, old_db);
	ck_assert_int_eq(inode_a->i_size, old_size);
	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
}
END_TEST

START_TEST(test_ffv2_refuses_copy_and_clone_in_both_roles)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	nfs_argop4 *arg = &c->c_args->argarray.argarray_val[0];
	nfs_resop4 *res = &c->c_res->resarray.resarray_val[0];

	inode_a->i_mode = S_IFREG | 0666;
	inode_b->i_mode = S_IFREG | 0666;
	set_compound_current_inode(ctx, inode_a);
	c->c_saved_sb = super_block_get(test_sb);
	c->c_saved_nfh.nfh_sb = test_sb->sb_id;
	c->c_saved_nfh.nfh_ino = inode_b->i_ino;
	arg->argop = OP_COPY;
	arg->nfs_argop4_u.opcopy.ca_synchronous = TRUE;

	for (unsigned int role = 0; role < 2; role++) {
		struct inode *selected = role ? inode_a : inode_b;

		selected->i_layout_segments = make_inband_layout(1);
		selected->i_layout_segments->lss_segs[0].ls_layout_type =
			LAYOUT4_FLEX_FILES_V2;
		ck_assert_int_eq(nfs4_op_copy(c), 0);
		ck_assert_int_eq(res->nfs_resop4_u.opcopy.cr_status,
				 NFS4ERR_IO);
		arg->argop = OP_CLONE;
		ck_assert_int_eq(nfs4_op_clone(c), 0);
		ck_assert_int_eq(res->nfs_resop4_u.opclone.cl_status,
				 NFS4ERR_IO);
		ck_assert_ptr_null(inode_a->i_db);
		ck_assert_ptr_null(inode_b->i_db);
		layout_segments_free(selected->i_layout_segments);
		selected->i_layout_segments = NULL;
		arg->argop = OP_COPY;
	}
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_quarantined_saved_source_refuses_two_file_operations)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	nfs_argop4 *op = &c->c_args->argarray.argarray_val[0];
	nfs_resop4 *res = &c->c_res->resarray.resarray_val[0];

	inode_a->i_mode = S_IFREG | 0666;
	inode_b->i_mode = S_IFREG | 0666;
	set_compound_current_inode(ctx, inode_a);
	c->c_saved_sb = super_block_get(test_sb);
	c->c_saved_nfh.nfh_sb = test_sb->sb_id;
	c->c_saved_nfh.nfh_ino = inode_b->i_ino;
	atomic_store_explicit(&inode_b->i_chunk_class_quarantined, true,
			      memory_order_release);

	op->argop = OP_COPY;
	op->nfs_argop4_u.opcopy.ca_synchronous = TRUE;
	op->nfs_argop4_u.opcopy.ca_count = 4096;
	res->nfs_resop4_u.opcopy.cr_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_copy(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opcopy.cr_status, NFS4ERR_IO);

	op->argop = OP_CLONE;
	op->nfs_argop4_u.opclone.cl_count = 4096;
	res->nfs_resop4_u.opclone.cl_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_clone(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opclone.cl_status, NFS4ERR_IO);

	op->argop = OP_EXCHANGE_RANGE;
	op->nfs_argop4_u.opexchange_range.era_count = 4096;
	res->nfs_resop4_u.opexchange_range.err_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_exchange_range(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opexchange_range.err_status,
			 NFS4ERR_IO);
	ck_assert_ptr_null(inode_a->i_db);
	ck_assert_ptr_null(inode_b->i_db);
	ck_assert_int_eq(inode_a->i_size, 0);
	ck_assert_int_eq(inode_b->i_size, 0);

	/* Clear only the synthetic marker, then close admission separately:
	 * a pending class transition must refuse all saved-source uses. */
	atomic_store_explicit(&inode_b->i_chunk_class_quarantined, false,
			      memory_order_release);
	ck_assert(inode_class_admission_close(inode_b));
	op->argop = OP_COPY;
	op->nfs_argop4_u.opcopy.ca_synchronous = TRUE;
	op->nfs_argop4_u.opcopy.ca_count = 4096;
	res->nfs_resop4_u.opcopy.cr_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_copy(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opcopy.cr_status, NFS4ERR_DELAY);
	op->argop = OP_CLONE;
	op->nfs_argop4_u.opclone.cl_count = 4096;
	res->nfs_resop4_u.opclone.cl_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_clone(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opclone.cl_status, NFS4ERR_DELAY);
	op->argop = OP_EXCHANGE_RANGE;
	op->nfs_argop4_u.opexchange_range.era_count = 4096;
	res->nfs_resop4_u.opexchange_range.err_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_exchange_range(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opexchange_range.err_status,
			 NFS4ERR_DELAY);
	ck_assert_ptr_null(inode_a->i_db);
	ck_assert_ptr_null(inode_b->i_db);
	inode_class_admission_drain(inode_b);
	ck_assert(inode_class_admission_open(inode_b));

	/* With the gate reopened, each call reaches ordinary validation. */
	op->argop = OP_COPY;
	op->nfs_argop4_u.opcopy.ca_synchronous = TRUE;
	op->nfs_argop4_u.opcopy.ca_count = 4096;
	res->nfs_resop4_u.opcopy.cr_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_copy(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opcopy.cr_status, NFS4ERR_INVAL);
	op->argop = OP_CLONE;
	op->nfs_argop4_u.opclone.cl_count = 4096;
	res->nfs_resop4_u.opclone.cl_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_clone(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opclone.cl_status, NFS4ERR_INVAL);
	op->argop = OP_EXCHANGE_RANGE;
	op->nfs_argop4_u.opexchange_range.era_count = 4096;
	res->nfs_resop4_u.opexchange_range.err_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_exchange_range(c), 0);
	ck_assert_int_eq(res->nfs_resop4_u.opexchange_range.err_status,
			 NFS4ERR_INVAL);
	ck_assert_ptr_null(inode_a->i_db);
	ck_assert_ptr_null(inode_b->i_db);
	ck_assert(inode_class_admission_close(inode_b));
	inode_class_admission_drain(inode_b);
	ck_assert(inode_class_admission_open(inode_b));
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_ffv2_refuses_exchange_range_in_both_roles)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	nfs_argop4 *op = &c->c_args->argarray.argarray_val[0];
	EXCHANGE_RANGE4args *args = &op->nfs_argop4_u.opexchange_range;
	EXCHANGE_RANGE4res *res = &c->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.opexchange_range;
	char src[4096], dst[4096], observed[4096];

	memset(src, 'S', sizeof(src));
	memset(dst, 'D', sizeof(dst));
	inode_a->i_mode = S_IFREG | 0666;
	inode_b->i_mode = S_IFREG | 0666;
	inode_a->i_db = data_block_alloc(inode_a, dst, sizeof(dst), 0);
	inode_b->i_db = data_block_alloc(inode_b, src, sizeof(src), 0);
	ck_assert_ptr_nonnull(inode_a->i_db);
	ck_assert_ptr_nonnull(inode_b->i_db);
	inode_a->i_size = sizeof(dst);
	inode_b->i_size = sizeof(src);
	set_compound_current_inode(ctx, inode_a);
	c->c_saved_sb = super_block_get(test_sb);
	c->c_saved_nfh.nfh_sb = test_sb->sb_id;
	c->c_saved_nfh.nfh_ino = inode_b->i_ino;
	op->argop = OP_EXCHANGE_RANGE;
	args->era_count = sizeof(src);

	for (unsigned int role = 0; role < 2; role++) {
		struct inode *selected = role ? inode_a : inode_b;

		selected->i_layout_segments = make_inband_layout(1);
		selected->i_layout_segments->lss_segs[0].ls_layout_type =
			LAYOUT4_FLEX_FILES_V2;
		res->err_status = NFS4_OK;
		ck_assert_int_eq(nfs4_op_exchange_range(c), 0);
		ck_assert_int_eq(res->err_status, NFS4ERR_IO);
		ck_assert_int_eq(inode_a->i_size, sizeof(dst));
		ck_assert_int_eq(inode_b->i_size, sizeof(src));
		ck_assert_int_eq(data_block_read(inode_a->i_db, observed,
						 sizeof(observed), 0),
				 sizeof(observed));
		ck_assert_int_eq(memcmp(observed, dst, sizeof(dst)), 0);
		ck_assert_int_eq(data_block_read(inode_b->i_db, observed,
						 sizeof(observed), 0),
				 sizeof(observed));
		ck_assert_int_eq(memcmp(observed, src, sizeof(src)), 0);
		layout_segments_free(selected->i_layout_segments);
		selected->i_layout_segments = NULL;
	}

	res->err_status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_exchange_range(c), 0);
	ck_assert_int_eq(res->err_status, NFS4_OK);
	ck_assert_int_eq(data_block_read(inode_a->i_db, observed,
					 sizeof(observed), 0),
			 sizeof(observed));
	ck_assert_int_eq(memcmp(observed, src, sizeof(src)), 0);
	ck_assert_int_eq(data_block_read(inode_b->i_db, observed,
					 sizeof(observed), 0),
			 sizeof(observed));
	ck_assert_int_eq(memcmp(observed, dst, sizeof(dst)), 0);

	free_rg_ctx(ctx);
	data_block_put(inode_a->i_db);
	inode_a->i_db = NULL;
	data_block_put(inode_b->i_db);
	inode_b->i_db = NULL;
}
END_TEST

/*
 * PUTFH to a different inode MUST clear COMPOUND_DS_ATTRS_REFRESHED.
 *
 * Scenario: compound starts with inode A active and the flag set.
 * After PUTFH(B), the flag must be clear -- a DS fan-out done for
 * inode A must not suppress a needed fan-out for inode B.
 */
START_TEST(test_putfh_clears_flag_on_ino_switch)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/* Put inode A into current state with the flag set. */
	set_compound_current_inode(ctx, inode_a);
	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;

	/* Execute PUTFH pointing at inode B. */
	set_putfh_arg(ctx, 0, inode_b);
	c->c_curr_op = 0;
	uint32_t status = nfs4_op_putfh(c);

	ck_assert_int_eq(status, NFS4_OK);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_putfh_rejects_non_v1_before_inode_switch)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	set_compound_current_inode(ctx, inode_a);
	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;
	set_putfh_arg(ctx, 0, inode_b);
	c->c_curr_op = 0;
	PUTFH4args *arg =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opputfh;
	PUTFH4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.opputfh;
	struct network_file_handle *fh = (void *)arg->object.nfs_fh4_val;
	struct network_file_handle before = c->c_curr_nfh;

	fh->nfh_vers = 2;
	ck_assert_int_eq(nfs4_op_putfh(c), 0);
	ck_assert_int_eq(res->status, NFS4ERR_BADHANDLE);
	ck_assert_ptr_eq(c->c_inode, inode_a);
	ck_assert_int_eq(memcmp(&c->c_curr_nfh, &before, sizeof(before)), 0);
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);
	fh->nfh_vers = FILEHANDLE_VERSION_1;
	fh->nfh_reserved_2 = 1;
	ck_assert_int_eq(nfs4_op_putfh(c), 0);
	ck_assert_int_eq(res->status, NFS4ERR_BADHANDLE);
	ck_assert_ptr_eq(c->c_inode, inode_a);
	ck_assert_int_eq(memcmp(&c->c_curr_nfh, &before, sizeof(before)), 0);
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);
	fh->nfh_reserved_2 = 0;
	res->status = NFS4_OK;
	ck_assert_int_eq(nfs4_op_putfh(c), 0);
	ck_assert_int_eq(res->status, NFS4_OK);
	ck_assert_ptr_eq(c->c_inode, inode_b);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_putfh_rejects_null_v1_payload)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	set_compound_current_inode(ctx, inode_a);
	set_putfh_arg(ctx, 0, inode_b);
	c->c_curr_op = 0;
	PUTFH4args *arg =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opputfh;
	PUTFH4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.opputfh;
	free(arg->object.nfs_fh4_val);
	arg->object.nfs_fh4_val = NULL;
	ck_assert_int_eq(nfs4_op_putfh(c), 0);
	ck_assert_int_eq(res->status, NFS4ERR_BADHANDLE);
	ck_assert_ptr_eq(c->c_inode, inode_a);
	ck_assert_uint_eq(c->c_curr_nfh.nfh_ino, inode_a->i_ino);
	free_rg_ctx(ctx);
}
END_TEST

/*
 * PUTFH to the SAME inode must NOT clear COMPOUND_DS_ATTRS_REFRESHED.
 *
 * An idempotent re-PUT of the same filehandle (e.g., inside a
 * PUTFH+SAVEFH+PUTFH pattern) should not invalidate a flag that was
 * set by a fan-out for the same inode earlier in the compound.
 */
START_TEST(test_putfh_preserves_flag_same_ino)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/* Put inode A into current state with the flag set. */
	set_compound_current_inode(ctx, inode_a);
	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;

	/* Execute PUTFH pointing at the same inode A. */
	set_putfh_arg(ctx, 0, inode_a);
	c->c_curr_op = 0;
	uint32_t status = nfs4_op_putfh(c);

	ck_assert_int_eq(status, NFS4_OK);
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * PUTFH to a different inode must clear the flag even when no write
 * layout is active on either inode.
 *
 * The flag clearing is a mechanical invariant: "this flag describes
 * inode X, not inode Y".  It is not gated on layout state.
 */
START_TEST(test_putfh_clears_flag_no_layout)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/*
	 * Set the flag as if something set it earlier in the compound
	 * (even though neither inode has a layout -- the dedup logic
	 * does not depend on layout state).
	 */
	set_compound_current_inode(ctx, inode_a);
	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;

	set_putfh_arg(ctx, 0, inode_b);
	c->c_curr_op = 0;
	uint32_t status = nfs4_op_putfh(c);

	ck_assert_int_eq(status, NFS4_OK);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
}
END_TEST

/*
 * Two successive PUTFH ops each to a different inode: first PUTFH
 * clears the flag; second PUTFH (switching back to A) also clears it.
 *
 * This covers the three-visit case:
 *   PUTFH(a) GETATTR PUTFH(b) GETATTR PUTFH(a) GETATTR
 * where each switch must clear the flag so each GETATTR gets an
 * independent fan-out decision.
 */
START_TEST(test_putfh_clears_flag_on_each_switch)
{
	struct rg_ctx *ctx = make_rg_ctx(2);
	struct compound *c = ctx->compound;

	/* Start at inode A; simulate a fan-out having set the flag. */
	set_compound_current_inode(ctx, inode_a);
	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;

	/* First PUTFH: switch to B. */
	set_putfh_arg(ctx, 0, inode_b);
	c->c_curr_op = 0;
	ck_assert_int_eq(nfs4_op_putfh(c), NFS4_OK);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	/* Simulate a second fan-out for inode B setting the flag. */
	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;

	/* Second PUTFH: switch back to A. */
	set_putfh_arg(ctx, 1, inode_a);
	c->c_curr_op = 1;
	ck_assert_int_eq(nfs4_op_putfh(c), NFS4_OK);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group D fixture: real nfs4_client for implicit-LR tests           */
/* ------------------------------------------------------------------ */

static struct server_state *g_ss;
static struct nfs4_client *g_nc;

static struct nfs_impl_id4 rg_make_impl_id(void)
{
	static char domain[] = "rg-test.example.com";
	static char name[] = "rg-test";
	struct nfs_impl_id4 id = {
		.nii_domain = { .utf8string_val = domain,
				.utf8string_len = sizeof(domain) - 1 },
		.nii_name = { .utf8string_val = name,
			      .utf8string_len = sizeof(name) - 1 },
	};
	return id;
}

static void rg_client_setup(void)
{
	rg_setup();

	g_ss = server_state_find();
	ck_assert_ptr_nonnull(g_ss);

	static char owner_buf[] = "rg-implicit-lr-client";
	client_owner4 owner = {
		.co_ownerid = { .co_ownerid_val = owner_buf,
				.co_ownerid_len = sizeof(owner_buf) - 1 },
	};
	verifier4 v;
	struct sockaddr_in sin;
	struct nfs_impl_id4 impl = rg_make_impl_id();

	memset(&v, 0xBC, sizeof(v));
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(0x7f000001);
	sin.sin_port = htons(2049);

	nfsstat4 eid_status;
	g_nc = nfs4_client_alloc_or_find(g_ss, &owner, &impl, &v, &sin, 1001,
					 false, &eid_status);
	ck_assert_ptr_nonnull(g_nc);
}

static void rg_client_teardown(void)
{
	if (g_nc) {
		nfs4_client_expire(g_ss, g_nc);
		g_nc = NULL;
	}
	if (g_ss) {
		server_state_put(g_ss);
		g_ss = NULL;
	}
	rg_teardown();
}

/*
 * Build a minimal compound for nfs4_layout_implicit_return_rw() calls.
 * Sets c_inode (active_get ref) and c_nfs4_client.
 * free_rg_ctx() handles cleanup.
 */
static struct rg_ctx *make_implicit_lr_ctx(struct inode *inode,
					   struct nfs4_client *nc)
{
	struct rg_ctx *ctx = make_rg_ctx(0);
	struct compound *c = ctx->compound;

	c->c_inode = inode;
	inode_active_get(inode);
	c->c_nfs4_client = nc;

	return ctx;
}

/* ------------------------------------------------------------------ */
/* Group D: nfs4_layout_implicit_return_rw() direct tests (G3/G4)    */
/* ------------------------------------------------------------------ */

/*
 * No client on the compound -> the helper returns 0 immediately.
 * This is the guard at the top of nfs4_layout_implicit_return_rw().
 */
START_TEST(test_implicit_lr_null_client)
{
	struct rg_ctx *ctx = make_implicit_lr_ctx(inode_a, NULL);
	struct compound *c = ctx->compound;

	uint32_t ret =
		nfs4_layout_implicit_return_rw(c, nfs4_op_layoutreturn_resume);

	ck_assert_int_eq(ret, 0);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * Client is present but the inode has no layout stateids -> returns 0.
 */
START_TEST(test_implicit_lr_no_layout_stateids)
{
	struct rg_ctx *ctx = make_implicit_lr_ctx(inode_a, g_nc);
	struct compound *c = ctx->compound;

	uint32_t ret =
		nfs4_layout_implicit_return_rw(c, nfs4_op_layoutreturn_resume);

	ck_assert_int_eq(ret, 0);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * Layout stateid with IOMODE_READ only -- no RW bit set.
 * nfs4_layout_implicit_return_rw() skips stateids without the RW bit,
 * so it returns 0 and the stateid is undisturbed.
 */
START_TEST(test_implicit_lr_read_only)
{
	struct client *client = nfs4_client_to_client(g_nc);
	struct layout_stateid *ls = layout_stateid_alloc(inode_a, client);

	ck_assert_ptr_nonnull(ls);
	__atomic_or_fetch(&ls->ls_state, LAYOUT_STATEID_IOMODE_READ,
			  __ATOMIC_RELEASE);

	struct rg_ctx *ctx = make_implicit_lr_ctx(inode_a, g_nc);
	struct compound *c = ctx->compound;

	uint32_t ret =
		nfs4_layout_implicit_return_rw(c, nfs4_op_layoutreturn_resume);

	ck_assert_int_eq(ret, 0);
	/* RD bit must still be set -- the stateid was not touched. */
	ck_assert(__atomic_load_n(&ls->ls_state, __ATOMIC_ACQUIRE) &
		  LAYOUT_STATEID_IOMODE_READ);

	free_rg_ctx(ctx);

	/* Manually release the undisturbed stateid. */
	stateid_inode_unhash(&ls->ls_stid);
	stateid_client_unhash(&ls->ls_stid);
	stateid_put(&ls->ls_stid);
	synchronize_rcu();
}
END_TEST

/*
 * Layout stateid with IOMODE_RW set, but no layout segments on the inode
 * (lss_count == 0).  The helper must:
 *   - clear the RW bit on the stateid
 *   - unhash and free the stateid (no other bits remain)
 *   - return 0 (no fan-out launched -- lss_count guard)
 *
 * After the call the stateid is freed via RCU; do not touch ls.
 */
START_TEST(test_implicit_lr_rw_no_segments)
{
	struct client *client = nfs4_client_to_client(g_nc);
	struct layout_stateid *ls = layout_stateid_alloc(inode_a, client);

	ck_assert_ptr_nonnull(ls);
	__atomic_or_fetch(&ls->ls_state, LAYOUT_STATEID_IOMODE_RW,
			  __ATOMIC_RELEASE);

	struct rg_ctx *ctx = make_implicit_lr_ctx(inode_a, g_nc);
	struct compound *c = ctx->compound;

	uint32_t ret =
		nfs4_layout_implicit_return_rw(c, nfs4_op_layoutreturn_resume);

	/*
	 * No layout segments: the T2 fan-out guard prevents async launch.
	 * The stateid was cleared and freed (RCU-deferred), so we can
	 * verify nothing went async.
	 */
	ck_assert_int_eq(ret, 0);

	/* No write layout should remain on the inode. */
	ck_assert(!inode_has_write_layout(inode_a));

	free_rg_ctx(ctx);
	synchronize_rcu();
}
END_TEST

/*
 * COMPOUND_DS_ATTRS_REFRESHED already set.  Even though there is no
 * write layout here, verify the flag does not cause incorrect behavior
 * when combined with the "no layout stateid" path.
 */
START_TEST(test_implicit_lr_flag_already_set_no_layout)
{
	struct rg_ctx *ctx = make_implicit_lr_ctx(inode_a, g_nc);
	struct compound *c = ctx->compound;

	c->c_flags |= COMPOUND_DS_ATTRS_REFRESHED;

	uint32_t ret =
		nfs4_layout_implicit_return_rw(c, nfs4_op_layoutreturn_resume);

	ck_assert_int_eq(ret, 0);

	free_rg_ctx(ctx);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group F: LAYOUTERROR and LAYOUTSTATS (no-fencing path)            */
/* ------------------------------------------------------------------ */

/*
 * Build a compound pre-loaded with the current FH pointing at inode
 * and all op slots available.  Used by Group F and Group H.
 */
static struct rg_ctx *make_op_ctx(struct inode *inode, unsigned int nops)
{
	struct rg_ctx *ctx = make_rg_ctx(nops);
	struct compound *c = ctx->compound;

	c->c_inode = inode;
	inode_active_get(inode);
	c->c_curr_nfh.nfh_sb = inode->i_sb->sb_id;
	c->c_curr_nfh.nfh_ino = inode->i_ino;
	c->c_curr_op = 0;

	return ctx;
}

/*
 * LAYOUTSTATS is stubbed as NFS4ERR_NOTSUPP (the op is parsed by the
 * server but statistics tracking is deferred).
 */
START_TEST(test_layoutstats_notsupp)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTSTATS;

	uint32_t ret = nfs4_op_layoutstats(c);

	LAYOUTSTATS4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutstats;
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(res->lsr_status, NFS4ERR_NOTSUPP);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTERROR with an empty current filehandle returns NFS4ERR_NOFILEHANDLE.
 */
START_TEST(test_layouterror_no_filehandle)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/* Leave c_curr_nfh zeroed (empty) and c_inode NULL. */
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTERROR;
	LAYOUTERROR4args *lea =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayouterror;
	lea->lea_errors.lea_errors_len = 0;
	lea->lea_errors.lea_errors_val = NULL;

	uint32_t ret = nfs4_op_layouterror(c);

	LAYOUTERROR4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayouterror;
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(res->ler_status, NFS4ERR_NOFILEHANDLE);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTERROR with a valid FH but an empty error list (no errors to
 * report).  The function iterates zero times and returns NFS4_OK (0).
 */
START_TEST(test_layouterror_empty_errors)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTERROR;
	LAYOUTERROR4args *lea =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayouterror;
	lea->lea_errors.lea_errors_len = 0;
	lea->lea_errors.lea_errors_val = NULL;

	uint32_t ret = nfs4_op_layouterror(c);

	LAYOUTERROR4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayouterror;
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(res->ler_status, NFS4_OK);

	free_rg_ctx(ctx);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group H: LAYOUTCOMMIT (Option B)                                   */
/* ------------------------------------------------------------------ */

/*
 * LAYOUTCOMMIT without a new-offset report (no_newoffset = false).
 * The inode size must remain unchanged and the op returns 0 (sync).
 */
START_TEST(test_layoutcommit_no_newoffset)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;
	int64_t size_before = inode_a->i_size;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTCOMMIT;
	LAYOUTCOMMIT4args *lca =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutcommit;
	lca->loca_last_write_offset.no_newoffset = false;

	uint32_t ret = nfs4_op_layoutcommit(c);

	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(inode_a->i_size, size_before);

	LAYOUTCOMMIT4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutcommit;
	ck_assert_int_eq(res->locr_status, NFS4_OK);
	ck_assert(!res->LAYOUTCOMMIT4res_u.locr_resok4.locr_newsize
			   .ns_sizechanged);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTCOMMIT with a new-offset larger than the current size.
 * i_size must grow to offset+1; locr_newsize reflects the new size.
 */
START_TEST(test_layoutcommit_updates_size)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	inode_a->i_size = 0;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTCOMMIT;
	LAYOUTCOMMIT4args *lca =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutcommit;
	lca->loca_last_write_offset.no_newoffset = true;
	lca->loca_last_write_offset.newoffset4_u.no_offset = 4095;

	uint32_t ret = nfs4_op_layoutcommit(c);

	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(inode_a->i_size, 4096); /* offset + 1 */

	LAYOUTCOMMIT4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutcommit;
	ck_assert_int_eq(res->locr_status, NFS4_OK);
	ck_assert(
		res->LAYOUTCOMMIT4res_u.locr_resok4.locr_newsize.ns_sizechanged);
	ck_assert_int_eq(res->LAYOUTCOMMIT4res_u.locr_resok4.locr_newsize
				 .newsize4_u.ns_size,
			 4096);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTCOMMIT with a new-offset SMALLER than the current size must NOT
 * shrink the file (one-direction update per Option B decision).
 */
START_TEST(test_layoutcommit_no_shrink)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	inode_a->i_size = 8192;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTCOMMIT;
	LAYOUTCOMMIT4args *lca =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutcommit;
	lca->loca_last_write_offset.no_newoffset = true;
	lca->loca_last_write_offset.newoffset4_u.no_offset = 999;

	uint32_t ret = nfs4_op_layoutcommit(c);

	ck_assert_int_eq(ret, 0);
	/* Size must not shrink below the current 8192. */
	ck_assert_int_eq(inode_a->i_size, 8192);

	LAYOUTCOMMIT4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutcommit;
	ck_assert_int_eq(res->locr_status, NFS4_OK);
	/*
	 * ns_sizechanged is false because the size did not actually change
	 * (new_end = 1000 < current 8192, so the if-branch was not taken).
	 */
	ck_assert(!res->LAYOUTCOMMIT4res_u.locr_resok4.locr_newsize
			   .ns_sizechanged);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * Option B design decision: LAYOUTCOMMIT updates i_size but NOT i_mtime.
 * Fresh mtime is only available after a reflected GETATTR (T1 or T2).
 * The test documents this by recording mtime before/after and asserting
 * they are identical.
 */
START_TEST(test_layoutcommit_mtime_stale)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	inode_a->i_size = 0;
	struct timespec mtime_before = inode_a->i_mtime;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTCOMMIT;
	LAYOUTCOMMIT4args *lca =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutcommit;
	lca->loca_last_write_offset.no_newoffset = true;
	lca->loca_last_write_offset.newoffset4_u.no_offset = 1023;

	uint32_t ret = nfs4_op_layoutcommit(c);

	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(inode_a->i_size, 1024);

	/*
	 * i_mtime must be unchanged -- Option B: only i_size is updated
	 * from lca_last_write_offset.  i_mtime is refreshed only when
	 * T1 or T2 fires a reflected GETATTR to the DSes.
	 */
	ck_assert_int_eq(inode_a->i_mtime.tv_sec, mtime_before.tv_sec);
	ck_assert_int_eq(inode_a->i_mtime.tv_nsec, mtime_before.tv_nsec);

	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_barrier_delays_after_callback_ack)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	nfsstat4 status = NFS4_OK;

	inode_a->i_layout_barrier.active = true;
	inode_a->i_layout_barrier.uncertain = true;
	inode_a->i_layout_barrier.recall_in_flight = true;
	inode_a->i_layout_barrier.recall_acked = true;
	ck_assert_uint_eq(nfs4_layout_metadata_barrier(ctx->compound, &status,
						       nfs4_op_getattr),
			  0);
	ck_assert_int_eq(status, NFS4ERR_DELAY);
	ck_assert(inode_a->i_layout_barrier.uncertain);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_barrier_requires_commit_and_return)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	nfsstat4 status = NFS4_OK;

	inode_a->i_layout_barrier.active = true;
	inode_a->i_layout_barrier.uncertain = true;
	inode_a->i_layout_barrier.recall_in_flight = true;
	inode_a->i_layout_barrier.commit_seen = true;
	ck_assert_uint_eq(nfs4_layout_metadata_barrier(ctx->compound, &status,
						       nfs4_op_close),
			  0);
	ck_assert_int_eq(status, NFS4ERR_DELAY);
	status = NFS4_OK;
	inode_a->i_layout_barrier.return_seen = true;
	ck_assert_uint_eq(nfs4_layout_metadata_barrier(ctx->compound, &status,
						       nfs4_op_close),
			  0);
	ck_assert_int_eq(status, NFS4_OK);
	ck_assert(!inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.recall_in_flight);
	free_rg_ctx(ctx);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Fixtures: dstore mock variants of the base and client fixtures     */
/* ------------------------------------------------------------------ */

/*
 * Like rg_setup/rg_teardown, but also initialises the global dstore
 * hash table.  Required for any test that allocates a dstore_mock or
 * calls code that walks the dstore table (SETATTR fan-out, LAYOUTGET).
 */
static void rg_dstore_setup(void)
{
	rg_setup();
	ck_assert_int_eq(dstore_init(), 0);
}

static void rg_dstore_teardown(void)
{
	/*
	 * Tear down NFS4 / inode state before destroying the dstore table.
	 * rg_teardown -> nfs4_test_teardown may expire stateids; the dstore
	 * table must remain valid until that completes.
	 */
	rg_teardown();
	dstore_fini();
}

/*
 * Like rg_client_setup/rg_client_teardown, but also initialises the
 * dstore table.  Required for Group E (DELEGRETURN fan-out).
 */
static void rg_client_dstore_setup(void)
{
	rg_client_setup();
	ck_assert_int_eq(dstore_init(), 0);
}

static void rg_client_dstore_teardown(void)
{
	/*
	 * Expire the client (releases stateids) before the dstore table
	 * is destroyed.  nfs4_client_expire may walk layout stateids.
	 */
	rg_client_teardown();
	dstore_fini();
}

static struct dstore_mock *fixed_dm;
static char fixed_directory[] = "/tmp/reffs-layoutget-fixed-XXXXXX";
static const struct reffs_storage_ops *fixed_original_ops;
static struct reffs_storage_ops fixed_test_ops;
static int fixed_test_checkpoint_error;

static int fixed_test_inode_sync_checked(struct inode *inode, bool *renamed)
{
	/* The memory fixture models a successful durable checkpoint.  The
	 * actual POSIX and RocksDB checkpoints are tested separately. */
	if (fixed_test_checkpoint_error)
		return fixed_test_checkpoint_error;
	atomic_store(&inode->i_layout_segments->lss_disk_version,
		     REFFS_DISK_VERSION_2);
	if (renamed)
		*renamed = false;
	return 0;
}

static void
fixed_snapshot_source(const struct reffs_prototype_registration_config *config,
		      uint8_t source[16])
{
	uint8_t input[40 + 2 * REFFS_CONFIG_PROTOTYPE_PERSISTED_HANDLE_SIZE] = {
		0
	};
	uint8_t digest[SHA256_DIGEST_LENGTH];

	memcpy(input, "NFSD-FFV2-SET-V1", 16);
	memcpy(input + 16, config->store_uuid, sizeof(config->store_uuid));
	input[35] = 1;
	input[39] = 1;
	for (uint32_t i = 0; i < 2; i++)
		memcpy(input + 40 +
			       i * REFFS_CONFIG_PROTOTYPE_PERSISTED_HANDLE_SIZE,
		       config->objects[i].persisted_handle,
		       REFFS_CONFIG_PROTOTYPE_PERSISTED_HANDLE_SIZE);
	SHA256(input, sizeof(input), digest);
	memcpy(source, digest, 16);
}

static void rg_fixed_layout_setup(void)
{
	struct reffs_prototype_registration_config *config;
	struct ffv2_prototype_snapshot *snapshot;
	uint32_t writer;

	rg_client_setup();
	ck_assert_int_eq(dstore_init(), 0);
	fixed_dm = dstore_mock_alloc(77);
	ck_assert_ptr_nonnull(fixed_dm);
	/* The fixed prototype fixture supplies registered v4.2 data grants. */
	fixed_dm->dm_ds->ds_tight_coupled = true;
	config = &fixed_dm->dm_ds->ds_prototype_config;
	memset(config, 0, sizeof(*config));
	config->enabled = true;
	config->fixed_inventory = true;
	strcpy(config->auth_domain, "layoutget.example");
	memset(config->store_uuid, 0x31, sizeof(config->store_uuid));
	memset(config->binding_token, 0x42, sizeof(config->binding_token));
	config->chunk_size = 4096;
	config->data_count = 1;
	config->parity_count = 1;
	writer = ffv2_writer_id(nfs4_client_to_client(g_nc)->c_id);
	config->writer_id = writer;
	config->pnfs_clientid = UINT64_C(0xd500000000000077);
	config->object_count = 2;
	for (uint32_t i = 0; i < 2; i++) {
		snprintf(config->objects[i].name,
			 sizeof(config->objects[i].name), "member-%u", i);
		config->objects[i].ordinary_handle_len = 4;
		memset(config->objects[i].ordinary_handle, 0x10 + i, 4);
		memset(config->objects[i].persisted_handle, 0x30 + i,
		       sizeof(config->objects[i].persisted_handle));
	}
	ck_assert_ptr_nonnull(mkdtemp(fixed_directory));
	ck_assert_int_lt(snprintf(fixed_dm->dm_ds->ds_state_dir,
				  sizeof(fixed_dm->dm_ds->ds_state_dir), "%s",
				  fixed_directory),
			 (int)sizeof(fixed_dm->dm_ds->ds_state_dir));
	fixed_dm->dm_ds->ds_fixed_inventory =
		calloc(1, sizeof(*fixed_dm->dm_ds->ds_fixed_inventory));
	ck_assert_ptr_nonnull(fixed_dm->dm_ds->ds_fixed_inventory);
	ck_assert_int_eq(ffv2_fixed_inventory_identity_init(
				 &fixed_dm->dm_ds->ds_fixed_inventory->identity,
				 fixed_dm->dm_ds->ds_id,
				 fixed_dm->dm_ds->ds_address,
				 fixed_dm->dm_ds->ds_path, config),
			 0);
	ck_assert_int_eq(
		ffv2_fixed_inventory_save(fixed_dm->dm_ds->ds_state_dir,
					  fixed_dm->dm_ds->ds_fixed_inventory),
		0);

	snapshot = calloc(1, sizeof(*snapshot));
	ck_assert_ptr_nonnull(snapshot);
	snapshot->dstore_id = fixed_dm->dm_ds->ds_id;
	snapshot->chunk_size = config->chunk_size;
	snapshot->data_count = config->data_count;
	snapshot->parity_count = config->parity_count;
	snapshot->writer_id = config->writer_id;
	snapshot->pnfs_clientid = config->pnfs_clientid;
	snapshot->generation = 9;
	snapshot->object_count = config->object_count;
	fixed_snapshot_source(config, snapshot->source_uuid);
	memset(snapshot->service_uuid, 0x61, sizeof(snapshot->service_uuid));
	memset(snapshot->replay_uuid, 0x72, sizeof(snapshot->replay_uuid));
	for (uint32_t i = 0; i < 2; i++) {
		snapshot->members[i].ordinary_handle_len = 4;
		memcpy(snapshot->members[i].ordinary_handle,
		       config->objects[i].ordinary_handle, 4);
		snapshot->members[i].mapped_handle_len = 8;
		memset(snapshot->members[i].mapped_handle, 0x60 + i, 8);
		memset(snapshot->members[i].stateid, 0x70 + i, 16);
	}
	ck_assert_int_eq(
		ffv2_prototype_snapshot_replace(fixed_dm->dm_ds, snapshot), 0);
	test_sb->sb_dstore_ids[0] = fixed_dm->dm_ds->ds_id;
	test_sb->sb_ndstores = 1;
	test_sb->sb_stripe_unit = 4096;
	test_sb->sb_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32;
	test_sb->sb_default_coding.cs_encoding_type =
		REFFS_ENCODING_RS_VANDERMONDE;
	test_sb->sb_default_coding.cs_k = 1;
	test_sb->sb_default_coding.cs_m = 1;
	fixed_original_ops = test_sb->sb_ops;
	fixed_test_checkpoint_error = 0;
	fixed_test_ops = *fixed_original_ops;
	fixed_test_ops.inode_sync_checked = fixed_test_inode_sync_checked;
	test_sb->sb_ops = &fixed_test_ops;
	test_sb->sb_layout_types |= SB_LAYOUT_FLEX_FILES_V2;
}

static void rg_fixed_layout_teardown(void)
{
	char path[PATH_MAX];

	fixed_test_checkpoint_error = 0;
	test_sb->sb_ops = fixed_original_ops;
	rg_client_teardown();
	ffv2_prototype_snapshot_clear(fixed_dm->dm_ds);
	fixed_dm->dm_ds->ds_prototype_config.enabled = false;
	dstore_mock_free(fixed_dm);
	fixed_dm = NULL;
	dstore_fini();
	snprintf(path, sizeof(path), "%s/ffv2-fixed-inventory-77",
		 fixed_directory);
	unlink(path);
	snprintf(path, sizeof(path), "%s/ffv2-fixed-status-77.json",
		 fixed_directory);
	unlink(path);
	rmdir(fixed_directory);
	strcpy(fixed_directory, "/tmp/reffs-layoutget-fixed-XXXXXX");
}

/* ------------------------------------------------------------------ */
/* Group C: SETATTR(size) fan-out sets COMPOUND_DS_ATTRS_REFRESHED    */
/* ------------------------------------------------------------------ */

/*
 * Encode FATTR4_SIZE into a stack-allocated fattr4.
 * bm_word and attr_words are caller-provided arrays; the fattr4 holds
 * pointers into them.  Both must remain live until the op under test
 * completes.  Safe for single-call-at-a-time tests (all ours are).
 *
 * XDR uint64 = two network-order uint32_t words (high then low).
 * FATTR4_SIZE is attribute bit 4, so it lives in bitmap word 0.
 */
static void fill_fattr4_size(fattr4 *fa, uint64_t size, uint32_t *bm_word,
			     uint32_t *attr_words)
{
	bm_word[0] = 1U << FATTR4_SIZE; /* bit 4 in word 0 */

	fa->attrmask.bitmap4_len = 1;
	fa->attrmask.bitmap4_val = bm_word;

	attr_words[0] = htonl((uint32_t)(size >> 32));
	attr_words[1] = htonl((uint32_t)(size & 0xFFFFFFFF));
	fa->attr_vals.attrlist4_len = sizeof(uint32_t) * 2;
	fa->attr_vals.attrlist4_val = (char *)attr_words;
}

/*
 * SETATTR(size) with an active write layout triggers an async truncate
 * fan-out to all DSes.  After the fan-out completes, the compound must
 * have COMPOUND_DS_ATTRS_REFRESHED set and the mock DS must have seen
 * exactly one truncate call.
 */
START_TEST(test_setattr_size_fanout_sets_flag)
{
	struct dstore_mock *dm = dstore_mock_alloc(20);

	ck_assert_ptr_nonnull(dm);

	/*
	 * Attach a layout segment pointing at dstore 20 so the fan-out
	 * path in nfs4_op_setattr sees lss_count > 0.
	 */
	inode_a->i_layout_segments = mock_layout_segments_alloc(20, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);

	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;

	SETATTR4args *sa =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	memset(&sa->stateid, 0, sizeof(sa->stateid)); /* anonymous stateid */

	uint32_t bm_word[1], attr_words[2];

	fill_fattr4_size(&sa->obj_attributes, 4096, bm_word, attr_words);

	uint32_t ret = nfs4_op_setattr(c);

	ck_assert_uint_eq(ret, NFS4_OP_FLAG_ASYNC);

	/*
	 * Drive the fan-out: spin until the truncate pthread finishes,
	 * then invoke nfs4_op_setattr_resume inline.
	 */
	mock_drive_fanout(&ctx->rt);

	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);
	ck_assert_uint_eq(dstore_mock_truncate_calls(dm), 1);

	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;

	free_rg_ctx(ctx);
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_ffv2_nonzero_size_refuses_before_fanout)
{
	struct dstore_mock *dm = dstore_mock_alloc(20);
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	SETATTR4args *args;
	SETATTR4res *res;
	uint32_t bm_word[1], attr_words[2];
	int64_t old_size = inode_a->i_size;
	struct data_block *old_db = inode_a->i_db;

	ck_assert_ptr_nonnull(dm);
	inode_a->i_layout_segments = mock_layout_segments_alloc(20, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);
	inode_a->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;
	args = &c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	fill_fattr4_size(&args->obj_attributes, 4096, bm_word, attr_words);
	ck_assert_uint_eq(nfs4_op_setattr(c), 0);
	res = &c->c_res->resarray.resarray_val[0].nfs_resop4_u.opsetattr;
	ck_assert_int_eq(res->status, NFS4ERR_NOTSUPP);
	ck_assert_uint_eq(dstore_mock_truncate_calls(dm), 0);
	ck_assert_int_eq(inode_a->i_size, old_size);
	ck_assert_ptr_eq(inode_a->i_db, old_db);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_ffv2_zero_size_still_fans_out)
{
	struct dstore_mock *dm = dstore_mock_alloc(20);
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	SETATTR4args *args;
	uint32_t bm_word[1], attr_words[2];

	ck_assert_ptr_nonnull(dm);
	inode_a->i_layout_segments = mock_layout_segments_alloc(20, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);
	inode_a->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;
	args = &c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	fill_fattr4_size(&args->obj_attributes, 0, bm_word, attr_words);
	ck_assert_uint_eq(nfs4_op_setattr(c), NFS4_OP_FLAG_ASYNC);
	mock_drive_fanout(&ctx->rt);
	ck_assert_uint_eq(dstore_mock_truncate_calls(dm), 1);
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);

	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_ffv2_zero_size_multiple_segments_refuses)
{
	struct dstore_mock *first = dstore_mock_alloc(20);
	struct dstore_mock *second = dstore_mock_alloc(21);
	struct reffs_sattr initial = { .size_set = true, .size = 16 };
	struct layout_data_file *file = calloc(1, sizeof(*file));
	struct layout_segment seg = {
		.ls_offset = 4096,
		.ls_length = 4096,
		.ls_nfiles = 1,
		.ls_files = file,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
	};
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	SETATTR4args *args;
	SETATTR4res *res;
	struct data_block *old_db;
	uint32_t bm_word[1], attr_words[2];

	ck_assert_ptr_nonnull(first);
	ck_assert_ptr_nonnull(second);
	ck_assert_ptr_nonnull(file);
	ck_assert_int_eq(vfs_setattr(inode_a, &initial, NULL), 0);
	old_db = inode_a->i_db;
	ck_assert_ptr_nonnull(old_db);
	inode_a->i_layout_segments = mock_layout_segments_alloc(20, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);
	inode_a->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES_V2;
	file->ldf_dstore_id = 21;
	ck_assert_int_eq(layout_segments_add(inode_a->i_layout_segments, &seg),
			 0);
	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;
	args = &c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	fill_fattr4_size(&args->obj_attributes, 0, bm_word, attr_words);
	ck_assert_uint_eq(nfs4_op_setattr(c), 0);
	res = &c->c_res->resarray.resarray_val[0].nfs_resop4_u.opsetattr;
	ck_assert_int_eq(res->status, NFS4ERR_NOTSUPP);
	ck_assert_uint_eq(dstore_mock_truncate_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_truncate_calls(second), 0);
	ck_assert_int_eq(inode_a->i_size, 16);
	ck_assert_ptr_eq(inode_a->i_db, old_db);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(first);
	dstore_mock_free(second);
}
END_TEST

START_TEST(test_ffv2_zero_size_multiple_files_refuses)
{
	struct dstore_mock *first = dstore_mock_alloc(20);
	struct dstore_mock *second = dstore_mock_alloc(21);
	struct reffs_sattr initial = { .size_set = true, .size = 16 };
	struct layout_segments *lss = layout_segments_alloc();
	struct layout_data_file *files = calloc(2, sizeof(*files));
	struct layout_segment seg = {
		.ls_length = 4096,
		.ls_k = 1,
		.ls_m = 1,
		.ls_nfiles = 2,
		.ls_files = files,
		.ls_layout_type = LAYOUT4_FLEX_FILES_V2,
	};
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	SETATTR4args *args;
	SETATTR4res *res;
	struct data_block *old_db;
	uint32_t bm_word[1], attr_words[2];

	ck_assert_ptr_nonnull(first);
	ck_assert_ptr_nonnull(second);
	ck_assert_ptr_nonnull(lss);
	ck_assert_ptr_nonnull(files);
	files[0].ldf_dstore_id = 20;
	files[1].ldf_dstore_id = 21;
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	ck_assert_int_eq(vfs_setattr(inode_a, &initial, NULL), 0);
	old_db = inode_a->i_db;
	ck_assert_ptr_nonnull(old_db);
	inode_a->i_layout_segments = lss;
	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;
	args = &c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	fill_fattr4_size(&args->obj_attributes, 0, bm_word, attr_words);
	ck_assert_uint_eq(nfs4_op_setattr(c), 0);
	res = &c->c_res->resarray.resarray_val[0].nfs_resop4_u.opsetattr;
	ck_assert_int_eq(res->status, NFS4ERR_NOTSUPP);
	ck_assert_uint_eq(dstore_mock_truncate_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_truncate_calls(second), 0);
	ck_assert_int_eq(inode_a->i_size, 16);
	ck_assert_ptr_eq(inode_a->i_db, old_db);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	dstore_mock_free(first);
	dstore_mock_free(second);
}
END_TEST

/*
 * SETATTR(size) with NO layout segments must NOT go async.  The flag
 * must remain clear (synchronous path, no DS fan-out).
 */
START_TEST(test_setattr_size_no_segs_no_fanout)
{
	/*
	 * No i_layout_segments -- the fan-out condition at line 4022 of
	 * attr.c requires lss_count > 0.  Without segments the synchronous
	 * path applies.
	 */
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;

	SETATTR4args *sa =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	memset(&sa->stateid, 0, sizeof(sa->stateid));

	uint32_t bm_word[1], attr_words[2];

	fill_fattr4_size(&sa->obj_attributes, 4096, bm_word, attr_words);

	uint32_t ret = nfs4_op_setattr(c);

	/* Synchronous -- must NOT return ASYNC. */
	ck_assert_uint_eq(ret, 0);
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_setattr_size_rejects_fixed_owner)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	uint32_t bm_word[1], attr_words[2];

	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_SETATTR;
	SETATTR4args *args =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opsetattr;
	memset(&args->stateid, 0, sizeof(args->stateid));
	fill_fattr4_size(&args->obj_attributes, 4096, bm_word, attr_words);
	inode_a->i_layout_barrier.active = true;
	int64_t old_size = inode_a->i_size;

	ck_assert_uint_eq(nfs4_op_setattr(c), 0);
	SETATTR4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.opsetattr;

	ck_assert_int_eq(res->status, NFS4ERR_NOTSUPP);
	ck_assert_int_eq(inode_a->i_size, old_size);
	free_rg_ctx(ctx);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group E: DELEGRETURN implicit layout return with deleg stateid     */
/* ------------------------------------------------------------------ */

/*
 * DELEGRETURN with an empty filehandle must fail with NFS4ERR_NOFILEHANDLE.
 */
START_TEST(test_delegreturn_no_fh)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/* Leave c_curr_nfh zero -- network_file_handle_empty() returns true. */
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_DELEGRETURN;

	uint32_t ret = nfs4_op_delegreturn(c);

	ck_assert_uint_eq(ret, 0);

	DELEGRETURN4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.opdelegreturn;
	ck_assert_int_eq(res->status, NFS4ERR_NOFILEHANDLE);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * DELEGRETURN with an all-zeros (special) stateid must fail with
 * NFS4ERR_BAD_STATEID.
 */
START_TEST(test_delegreturn_special_stateid)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_DELEGRETURN;

	DELEGRETURN4args *da =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opdelegreturn;
	memset(&da->deleg_stateid, 0, sizeof(da->deleg_stateid)); /* special */

	uint32_t ret = nfs4_op_delegreturn(c);

	ck_assert_uint_eq(ret, 0);

	DELEGRETURN4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.opdelegreturn;
	ck_assert_int_eq(res->status, NFS4ERR_BAD_STATEID);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * DELEGRETURN with a valid delegation stateid and no layout segments
 * must succeed synchronously (no DS fan-out).
 */
START_TEST(test_delegreturn_valid_no_layout)
{
	struct client *client = nfs4_client_to_client(g_nc);
	struct delegation_stateid *ds =
		delegation_stateid_alloc(inode_a, client);

	ck_assert_ptr_nonnull(ds);

	stateid4 wire_sid;

	pack_stateid4(&wire_sid, &ds->ds_stid);

	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_DELEGRETURN;

	DELEGRETURN4args *da =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opdelegreturn;
	da->deleg_stateid = wire_sid;

	/*
	 * After DELEGRETURN returns, ds and stid have been freed via RCU.
	 * No access to ds after this point.
	 */
	uint32_t ret = nfs4_op_delegreturn(c);

	/*
	 * No write layout on inode_a so nfs4_layout_implicit_return_rw
	 * returns 0 -- synchronous, no fan-out.
	 */
	ck_assert_uint_eq(ret, 0);

	DELEGRETURN4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.opdelegreturn;
	ck_assert_int_eq(res->status, NFS4_OK);

	free_rg_ctx(ctx);
	/*
	 * nfs4_op_delegreturn freed ds via call_rcu.  synchronize_rcu()
	 * ensures the RCU callback completes before teardown drops the
	 * inode ref (consistent with Group D test discipline).
	 */
	synchronize_rcu();
}
END_TEST

/*
 * DELEGRETURN when the client holds a write layout on the file must
 * trigger an async reflected GETATTR fan-out and set
 * COMPOUND_DS_ATTRS_REFRESHED.
 */
START_TEST(test_delegreturn_write_layout_fires_fanout)
{
	struct dstore_mock *dm = dstore_mock_alloc(21);

	ck_assert_ptr_nonnull(dm);

	/*
	 * Attach a layout segment and a write layout stateid so that
	 * nfs4_layout_implicit_return_rw finds work to do.
	 */
	inode_a->i_layout_segments = mock_layout_segments_alloc(21, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);

	struct client *client = nfs4_client_to_client(g_nc);

	/*
	 * ls is consumed (RW bit cleared, stateid freed via call_rcu) by
	 * nfs4_layout_implicit_return_rw inside nfs4_op_delegreturn.
	 * Do not access ls after nfs4_op_delegreturn returns.
	 */
	struct layout_stateid *ls = layout_stateid_alloc(inode_a, client);

	ck_assert_ptr_nonnull(ls);
	__atomic_or_fetch(&ls->ls_state, LAYOUT_STATEID_IOMODE_RW,
			  __ATOMIC_RELEASE);

	/* Allocate the delegation the client is about to return. */
	struct delegation_stateid *ds =
		delegation_stateid_alloc(inode_a, client);

	ck_assert_ptr_nonnull(ds);

	stateid4 wire_sid;

	pack_stateid4(&wire_sid, &ds->ds_stid);

	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_DELEGRETURN;

	DELEGRETURN4args *da =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.opdelegreturn;
	da->deleg_stateid = wire_sid;

	uint32_t ret = nfs4_op_delegreturn(c);

	ck_assert_uint_eq(ret, NFS4_OP_FLAG_ASYNC);

	mock_drive_fanout(&ctx->rt);

	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);
	ck_assert_uint_eq(dstore_mock_getattr_calls(dm), 1);

	/*
	 * Both ls (layout stateid) and ds (delegation stateid) were freed
	 * via call_rcu by nfs4_op_delegreturn/nfs4_layout_implicit_return_rw.
	 * synchronize_rcu() ensures those callbacks complete before the
	 * fixture teardown drops the inode ref -- consistent with Group D.
	 */
	synchronize_rcu();

	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;

	free_rg_ctx(ctx);
	dstore_mock_free(dm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group G: LAYOUTGET standalone tests                                */
/* ------------------------------------------------------------------ */

START_TEST(test_layoutget_settlement_failure_publishes_no_layout)
{
	struct dstore_mock *dm = dstore_mock_alloc(28);
	struct runway *rw = calloc(1, sizeof(*rw));
	uint32_t old_layout_types = test_sb->sb_layout_types;
	uint32_t old_ndstores = test_sb->sb_ndstores;
	uint32_t old_layout_width;

	ck_assert_ptr_nonnull(dm);
	ck_assert_ptr_nonnull(rw);
	rw->rw_ds = dstore_find(dm->dm_ds->ds_id);
	ck_assert_ptr_nonnull(rw->rw_ds);
	rw->rw_entries = calloc(8, sizeof(*rw->rw_entries));
	ck_assert_ptr_nonnull(rw->rw_entries);
	rw->rw_capacity = 8;
	rw->rw_count = 3; /* stay above the replenishment threshold */
	for (uint32_t i = 0; i < rw->rw_count; i++) {
		rw->rw_entries[i].re_fh_len = 1;
		rw->rw_entries[i].re_fh[0] = (uint8_t)(i + 1);
	}
	ck_assert_int_eq(pthread_mutex_init(&rw->rw_mutex, NULL), 0);
	atomic_store(&dm->dm_ds->ds_runway, rw);
	test_sb->sb_layout_types |= SB_LAYOUT_FLEX_FILES_V2;
	test_sb->sb_ndstores = 1;
	test_sb->sb_dstore_ids[0] = dm->dm_ds->ds_id;
	old_layout_width = g_ss->ss_layout_width;
	g_ss->ss_layout_width = 1;

	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		struct rg_ctx *ctx = make_rg_ctx(1);
		struct compound *c = ctx->compound;
		LAYOUTGET4res *res = &c->c_res->resarray.resarray_val[0]
					      .nfs_resop4_u.oplayoutget;
		LAYOUTGET4args *la = &c->c_args->argarray.argarray_val[0]
					      .nfs_argop4_u.oplayoutget;

		dstore_mock_reset(dm);
		if (attempt == 0)
			dm->dm_fence_error = -EIO;
		else
			dm->dm_chmod_error = -EIO;
		set_compound_current_inode(ctx, inode_a);
		c->c_nfs4_client = g_nc;
		c->c_curr_op = 0;
		c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;
		la->loga_layout_type = LAYOUT4_FLEX_FILES_V2;
		la->loga_length = UINT64_MAX;
		la->loga_iomode = LAYOUTIOMODE4_RW;
		la->loga_maxcount = 65536;

		ck_assert_uint_eq(nfs4_op_layoutget(c), 0);
		ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTUNAVAILABLE);
		ck_assert_ptr_null(inode_a->i_layout_segments);
		ck_assert(!inode_has_write_layout(inode_a));
		ck_assert_uint_eq(dstore_mock_fence_calls(dm), 1);
		ck_assert_uint_eq(dstore_mock_chmod_calls(dm), attempt);
		free_rg_ctx(ctx);
	}

	g_ss->ss_layout_width = old_layout_width;
	test_sb->sb_layout_types = old_layout_types;
	test_sb->sb_ndstores = old_ndstores;
	atomic_store(&dm->dm_ds->ds_runway, NULL);
	runway_destroy(rw);
	dstore_mock_free(dm);
}
END_TEST

START_TEST(test_layoutget_settlement_refuses_each_failed_step)
{
	struct dstore_mock *first = dstore_mock_alloc(26);
	struct dstore_mock *second = dstore_mock_alloc(27);
	struct layout_data_file files[2] = { 0 };

	ck_assert_ptr_nonnull(first);
	ck_assert_ptr_nonnull(second);
	for (uint32_t i = 0; i < 2; i++) {
		files[i].ldf_dstore_id = i ? 27 : 26;
		files[i].ldf_fh_len = 1;
		files[i].ldf_fh[0] = (uint8_t)i;
	}

	first->dm_fence_error = -EIO;
	ck_assert_int_eq(layoutget_settle_files(files, 2, true, 100, 200),
			 -EIO);
	ck_assert_uint_eq(dstore_mock_fence_calls(first), 1);
	ck_assert_uint_eq(dstore_mock_chmod_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_fence_calls(second), 0);

	dstore_mock_reset(first);
	first->dm_chmod_error = -EIO;
	ck_assert_int_eq(layoutget_settle_files(files, 2, true, 100, 200),
			 -EIO);
	ck_assert_uint_eq(dstore_mock_fence_calls(first), 1);
	ck_assert_uint_eq(dstore_mock_chmod_calls(first), 1);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_fence_calls(second), 0);

	dstore_mock_reset(first);
	first->dm_set_chunked_error = -EIO;
	ck_assert_int_eq(layoutget_settle_files(files, 2, true, 100, 200),
			 -EIO);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(first), 1);
	ck_assert_uint_eq(dstore_mock_fence_calls(second), 0);

	dstore_mock_reset(first);
	ck_assert_int_eq(layoutget_settle_files(files, 2, false, 100, 200), 0);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(second), 0);
	ck_assert_uint_eq(dstore_mock_fence_calls(second), 1);
	ck_assert_uint_eq(dstore_mock_chmod_calls(second), 1);

	dstore_mock_reset(first);
	dstore_mock_reset(second);
	ck_assert_int_eq(layoutget_settle_files(files, 2, true, 100, 200), 0);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(first), 1);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(second), 1);

	/* This runway path has no proof of the draft's other identification
	 * methods, so a missing setter must also refuse the CHUNK file. */
	dstore_mock_reset(first);
	dstore_mock_reset(second);
	first->dm_ops.set_chunked = NULL;
	ck_assert_int_eq(layoutget_settle_files(files, 2, true, 100, 200),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(first), 0);
	ck_assert_uint_eq(dstore_mock_set_chunked_calls(second), 0);

	files[0].ldf_dstore_id = UINT32_MAX;
	ck_assert_int_eq(layoutget_settle_files(files, 2, false, 100, 200),
			 -ENODEV);
	ck_assert_uint_eq(dstore_mock_fence_calls(second), 0);

	dstore_mock_free(first);
	dstore_mock_free(second);
}
END_TEST

/*
 * LAYOUTGET with an empty filehandle must fail with NFS4ERR_NOFILEHANDLE.
 */
START_TEST(test_layoutget_no_fh)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/* Leave c_curr_nfh zero -- no filehandle. */
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;

	LAYOUTGET4args *la =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutget;
	la->loga_layout_type = LAYOUT4_FLEX_FILES;

	uint32_t ret = nfs4_op_layoutget(c);

	ck_assert_uint_eq(ret, 0);

	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4ERR_NOFILEHANDLE);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTGET on an export with sb_layout_types=0 (the default for all
 * test exports) must fail with NFS4ERR_LAYOUTUNAVAILABLE.
 */
START_TEST(test_layoutget_layout_unavailable)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/*
	 * test_sb->sb_layout_types is 0 by default -- no layout type is
	 * configured for this export.  The layout-type check fires before
	 * any client validation, so c_nfs4_client is not needed here.
	 */
	set_compound_current_inode(ctx, inode_a);
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;

	LAYOUTGET4args *la =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutget;
	la->loga_layout_type = LAYOUT4_FLEX_FILES;

	uint32_t ret = nfs4_op_layoutget(c);

	ck_assert_uint_eq(ret, 0);

	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTUNAVAILABLE);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTGET on a flex-files-enabled export with no dstores registered
 * must fail with NFS4ERR_LAYOUTUNAVAILABLE (nds == 0 path in layout.c).
 */
START_TEST(test_layoutget_no_dstores)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/*
	 * Temporarily enable flex files on the test export so the handler
	 * passes the layout-type check and reaches the dstore collection.
	 * No dstores are registered so nds == 0 -> LAYOUTUNAVAILABLE.
	 */
	test_sb->sb_layout_types |= SB_LAYOUT_FLEX_FILES;

	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;

	LAYOUTGET4args *la =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutget;
	la->loga_layout_type = LAYOUT4_FLEX_FILES;
	la->loga_minlength = 0;
	la->loga_length = UINT64_MAX; /* NFS4_ALL_FILE equivalent */
	la->loga_iomode = LAYOUTIOMODE4_RW;

	uint32_t ret = nfs4_op_layoutget(c);

	test_sb->sb_layout_types &= ~SB_LAYOUT_FLEX_FILES;

	ck_assert_uint_eq(ret, 0);

	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTUNAVAILABLE);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTGET with loga_maxcount smaller than the encoded layout body
 * must fail with NFS4ERR_TOOSMALL per RFC 8881 S18.43.3.  Attaches a
 * pre-built segment on a single dstore mock so nfs4_op_layoutget skips
 * on-demand creation (i_layout_segments != NULL branch in layout.c),
 * builds a minimal ffv1 body, and then hits the TOOSMALL gate at the
 * lo_enc_size > args->loga_maxcount check.
 */
START_TEST(test_layoutget_toosmall)
{
	struct dstore_mock *dm = dstore_mock_alloc(22);

	ck_assert_ptr_nonnull(dm);

	inode_a->i_layout_segments = mock_layout_segments_alloc(22, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);
	/*
	 * Match ls_layout_type with the compound's loga_layout_type
	 * (LAYOUT4_FLEX_FILES set below) so the build dispatch at
	 * layout.c:1849-1876 reaches layoutget_build_v1 and the
	 * response's lo_content.loc_type is consistent with the
	 * segment's layout type.  mock_layout_segments_alloc leaves
	 * this field zero, which would also fall into build_v1 but
	 * would leave the response mis-typed.
	 */
	inode_a->i_layout_segments->lss_segs[0].ls_layout_type =
		LAYOUT4_FLEX_FILES;

	test_sb->sb_layout_types |= SB_LAYOUT_FLEX_FILES;

	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;

	LAYOUTGET4args *la =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutget;
	la->loga_layout_type = LAYOUT4_FLEX_FILES;
	la->loga_minlength = 0;
	la->loga_length = UINT64_MAX;
	la->loga_iomode = LAYOUTIOMODE4_RW;
	/*
	 * 1 byte cannot hold the outer array header (4 bytes) let alone
	 * the layout4 fixed fields (28 bytes) or the ff_layout4 body;
	 * guaranteed to trip the enforcement check.
	 */
	la->loga_maxcount = 1;

	uint32_t ret = nfs4_op_layoutget(c);

	test_sb->sb_layout_types &= ~SB_LAYOUT_FLEX_FILES;

	ck_assert_uint_eq(ret, 0);

	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4ERR_TOOSMALL);
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert(!inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.recall_in_flight);

	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	free_rg_ctx(ctx);
	dstore_mock_free(dm);
}
END_TEST

static struct rg_ctx *fixed_layoutget_context(uint32_t maxcount)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	LAYOUTGET4args *args;

	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;
	args = &c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutget;
	args->loga_layout_type = LAYOUT4_FLEX_FILES_V2;
	args->loga_minlength = 0;
	args->loga_length = UINT64_MAX;
	args->loga_iomode = LAYOUTIOMODE4_RW;
	args->loga_maxcount = maxcount;
	return ctx;
}

static void fixed_layoutget_response_free(LAYOUTGET4res *res)
{
	if (res->logr_status != NFS4_OK)
		return;
	LAYOUTGET4resok *ok = &res->LAYOUTGET4res_u.logr_resok4;

	for (uint32_t i = 0; i < ok->logr_layout.logr_layout_len; i++)
		free(ok->logr_layout.logr_layout_val[i]
			     .lo_content.loc_body.loc_body_val);
	free(ok->logr_layout.logr_layout_val);
	ok->logr_layout.logr_layout_val = NULL;
	ok->logr_layout.logr_layout_len = 0;
}

START_TEST(test_ordinary_chunk_layoutget_waits_for_registered_grants)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res = &ctx->compound->c_res->resarray.resarray_val[0]
				      .nfs_resop4_u.oplayoutget;
	struct layout_segments *lss = make_inband_layout(1);
	struct layout_segment *seg = &lss->lss_segs[0];

	/* Use the fixture's checked checkpoint, but no fixed assignment. */
	fixed_dm->dm_ds->ds_prototype_config.fixed_inventory = false;
	seg->ls_layout_type = LAYOUT4_FLEX_FILES_V2;
	seg->ls_encoding_type = FFV2_ENCODING_REPLICATED;
	seg->ls_stripe_unit = 4096;
	seg->ls_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32;
	seg->ls_files[0].ldf_dstore_id = fixed_dm->dm_ds->ds_id;
	atomic_store(&lss->lss_disk_version, REFFS_DISK_VERSION_2);
	inode_a->i_layout_segments = lss;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTTRYLATER);
	ck_assert_uint_eq(
		res->LAYOUTGET4res_u.logr_resok4.logr_layout.logr_layout_len,
		0);
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert_uint_eq(dstore_mock_trust_calls(fixed_dm), 0);

	free_rg_ctx(ctx);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
}
END_TEST

START_TEST(test_new_ordinary_chunk_layoutget_does_not_create_segment)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res = &ctx->compound->c_res->resarray.resarray_val[0]
				      .nfs_resop4_u.oplayoutget;
	uint32_t rotor = test_sb->sb_dstore_rotor;

	fixed_dm->dm_ds->ds_prototype_config.fixed_inventory = false;
	ck_assert_ptr_null(inode_a->i_layout_segments);
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTTRYLATER);
	ck_assert_ptr_null(inode_a->i_layout_segments);
	ck_assert_uint_eq(test_sb->sb_dstore_rotor, rotor);
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert_uint_eq(dstore_mock_trust_calls(fixed_dm), 0);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_new_passthrough_layoutget_keeps_runway_result)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res = &ctx->compound->c_res->resarray.resarray_val[0]
				      .nfs_resop4_u.oplayoutget;

	fixed_dm->dm_ds->ds_prototype_config.fixed_inventory = false;
	test_sb->sb_default_coding.cs_encoding_type =
		REFFS_ENCODING_PASSTHROUGH;
	test_sb->sb_default_coding.cs_k = 1;
	test_sb->sb_default_coding.cs_m = 0;
	/* The mock has no runway: this path reaches the existing refusal. */
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTUNAVAILABLE);
	ck_assert_ptr_null(inode_a->i_layout_segments);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_refuses_loose_selected_ds_before_grant)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res = &ctx->compound->c_res->resarray.resarray_val[0]
				      .nfs_resop4_u.oplayoutget;

	fixed_dm->dm_ds->ds_tight_coupled = false;
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTUNAVAILABLE);
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert_uint_eq(
		res->LAYOUTGET4res_u.logr_resok4.logr_layout.logr_layout_len,
		0);
	ck_assert_uint_eq(dstore_mock_trust_calls(fixed_dm), 0);

	fixed_dm->dm_ds->ds_tight_coupled = true;
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	ck_assert(inode_has_write_layout(inode_a));
	/* The fixed snapshot's data grants are independent of this layout
	 * stateid; the old trust fanout must not register it as another. */
	ck_assert_uint_eq(dstore_mock_trust_calls(fixed_dm), 0);
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_checkpoint_failure_retries_before_grant)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res = &ctx->compound->c_res->resarray.resarray_val[0]
				      .nfs_resop4_u.oplayoutget;

	fixed_test_checkpoint_error = -EIO;
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4ERR_IO);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->state,
			 FFV2_INVENTORY_CLAIMED);
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);
	ck_assert_uint_eq(inode_a->i_layout_segments->lss_disk_version, 0);

	fixed_test_checkpoint_error = 0;
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->state,
			 FFV2_INVENTORY_ASSIGNED);
	ck_assert(inode_has_write_layout(inode_a));
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

struct recall_thread_arg {
	struct inode *inode;
	stateid4 stateid;
	bool advanced;
};

static void *fixed_recall_thread(void *opaque)
{
	struct recall_thread_arg *arg = opaque;

	pthread_mutex_lock(&arg->inode->i_layout_sync_mutex);
	arg->advanced = nfs4_fixed_layout_recall_advance_locked(arg->inode,
								&arg->stateid);
	pthread_mutex_unlock(&arg->inode->i_layout_sync_mutex);
	return NULL;
}

START_TEST(test_fixed_recall_uses_authoritative_layout_seqid)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res;
	stateid4 grant;
	uint32_t seqid, id, type, cookie;
	struct recall_thread_arg first = { .inode = inode_a };
	struct recall_thread_arg second = { .inode = inode_a };
	pthread_t first_thread, second_thread;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	res = &ctx->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	grant = res->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	ck_assert_uint_eq(grant.seqid, 1);
	ck_assert_uint_eq(inode_a->i_layout_barrier.stateid_seqid, 1);

	unpack_stateid4(&grant, &seqid, &id, &type, &cookie);
	struct stateid *stid = stateid_find(inode_a, id);

	ck_assert_ptr_nonnull(stid);
	ck_assert_int_eq(pthread_create(&first_thread, NULL,
					fixed_recall_thread, &first),
			 0);
	ck_assert_int_eq(pthread_create(&second_thread, NULL,
					fixed_recall_thread, &second),
			 0);
	ck_assert_int_eq(pthread_join(first_thread, NULL), 0);
	ck_assert_int_eq(pthread_join(second_thread, NULL), 0);
	ck_assert(first.advanced);
	ck_assert(second.advanced);
	ck_assert_uint_eq(first.stateid.seqid, 2);
	ck_assert_uint_eq(second.stateid.seqid, first.stateid.seqid);
	ck_assert_int_eq(memcmp(first.stateid.other, grant.other,
				sizeof(grant.other)),
			 0);
	ck_assert_uint_eq(stid->s_seqid, first.stateid.seqid);
	ck_assert_uint_eq(inode_a->i_layout_barrier.stateid_seqid, 1);
	ck_assert_uint_eq(inode_a->i_layout_barrier.recall_seqid, 2);
	stateid_put(stid);
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_skips_zero_after_wrap)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res;
	stateid4 grant, recall;
	uint32_t seqid, id, type, cookie;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	res = &ctx->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	grant = res->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	unpack_stateid4(&grant, &seqid, &id, &type, &cookie);
	struct stateid *stid = stateid_find(inode_a, id);

	ck_assert_ptr_nonnull(stid);
	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	stid->s_seqid = UINT32_MAX;
	ck_assert(nfs4_fixed_layout_recall_advance_locked(inode_a, &recall));
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	ck_assert_uint_eq(recall.seqid, 1);
	ck_assert_uint_eq(stid->s_seqid, 1);
	stateid_put(stid);
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_advances_after_intervening_read_grant)
{
	struct rg_ctx *write_ctx = fixed_layoutget_context(65536);
	struct rg_ctx *read_ctx;
	LAYOUTGET4res *write_res, *read_res;
	stateid4 grant, recall;

	ck_assert_uint_eq(nfs4_op_layoutget(write_ctx->compound), 0);
	write_res = &write_ctx->compound->c_res->resarray.resarray_val[0]
			     .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(write_res->logr_status, NFS4_OK);
	grant = write_res->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	read_ctx = fixed_layoutget_context(65536);
	LAYOUTGET4args *read_args =
		&read_ctx->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oplayoutget;

	read_args->loga_iomode = LAYOUTIOMODE4_READ;
	read_args->loga_stateid = grant;
	ck_assert_uint_eq(nfs4_op_layoutget(read_ctx->compound), 0);
	read_res = &read_ctx->compound->c_res->resarray.resarray_val[0]
			    .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(read_res->logr_status, NFS4_OK);
	ck_assert_uint_eq(
		read_res->LAYOUTGET4res_u.logr_resok4.logr_stateid.seqid,
		grant.seqid + 1);
	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	ck_assert(nfs4_fixed_layout_recall_advance_locked(inode_a, &recall));
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	ck_assert_uint_eq(recall.seqid, grant.seqid + 2);
	ck_assert_uint_eq(inode_a->i_layout_barrier.stateid_seqid, grant.seqid);
	ck_assert_uint_eq(inode_a->i_layout_barrier.latest_grant_seqid,
			  grant.seqid + 1);
	fixed_layoutget_response_free(read_res);
	fixed_layoutget_response_free(write_res);
	free_rg_ctx(read_ctx);
	free_rg_ctx(write_ctx);
}
END_TEST

START_TEST(test_fixed_read_grants_publish_in_serial_order)
{
	struct ffv2_layout_barrier *barrier = &inode_a->i_layout_barrier;

	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	barrier->latest_grant_seqid = 11;
	nfs4_fixed_layout_grant_publish_locked(inode_a, 13);
	nfs4_fixed_layout_grant_publish_locked(inode_a, 12);
	ck_assert_uint_eq(barrier->latest_grant_seqid, 13);
	barrier->latest_grant_seqid = UINT32_MAX - 1;
	nfs4_fixed_layout_grant_publish_locked(inode_a, 1);
	nfs4_fixed_layout_grant_publish_locked(inode_a, UINT32_MAX);
	ck_assert_uint_eq(barrier->latest_grant_seqid, 1);
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
}
END_TEST

static unsigned fixed_recall_resume_count;

static uint32_t fixed_recall_test_resume(struct compound *compound
					 __attribute__((unused)))
{
	fixed_recall_resume_count++;
	return 0;
}

static void fixed_recall_test_identity(struct cb_pending *cp)
{
	struct ffv2_layout_barrier *barrier = &inode_a->i_layout_barrier;

	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	cp->cp_dirty_epoch = barrier->dirty_epoch;
	cp->cp_recall_clientid = barrier->clientid;
	cp->cp_recall_stateid.seqid = barrier->recall_seqid;
	memcpy(cp->cp_recall_stateid.other, barrier->stateid_other,
	       sizeof(barrier->stateid_other));
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
}

START_TEST(test_fixed_old_stateid_reply_fences_metadata)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	LAYOUTGET4res *res;
	stateid4 recall;
	char packet[256] = { 0 };
	uint32_t *header = (uint32_t *)packet;
	CB_COMPOUND4res old_reply = { .status = NFS4ERR_OLD_STATEID };
	XDR xdr;
	struct task task = { 0 };
	struct cb_pending *cp;
	struct rpc_trans *out;
	struct rpc_trans resume = { 0 };
	nfsstat4 status = NFS4_OK;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	res = &ctx->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	ck_assert(nfs4_fixed_layout_recall_advance_locked(inode_a, &recall));
	inode_a->i_layout_barrier.recall_in_flight = true;
	inode_a->i_layout_barrier.deadline_ns =
		reffs_now_ns() + 30ULL * 1000000000ULL;
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);

	cp = cb_pending_alloc(&task, ctx->compound, OP_CB_LAYOUTRECALL);
	out = rpc_trans_create();
	ck_assert_ptr_nonnull(cp);
	ck_assert_ptr_nonnull(out);
	cp->cp_barrier_inode = inode_a;
	fixed_recall_test_identity(cp);
	cp->cp_resume_action = fixed_recall_test_resume;
	cp->cp_xid = 0x10000001;
	inode_active_get(inode_a);
	free(out->rt_context);
	out->rt_context = cp;
	cb_pending_get(cp);
	out->rt_raw_reply = true;
	out->rt_cb = cb_reply_handler;
	out->rt_info.ri_xid = cp->cp_xid;
	ck_assert_int_eq(io_register_request(out), 0);
	header[0] = htonl(cp->cp_xid);
	header[1] = htonl(1);
	header[2] = htonl(0);
	header[3] = htonl(0);
	header[4] = htonl(0);
	header[5] = htonl(0);
	xdrmem_create(&xdr, packet + 24, sizeof(packet) - 24, XDR_ENCODE);
	ck_assert(xdr_CB_COMPOUND4res(&xdr, &old_reply));
	task.t_buffer = packet;
	task.t_bytes_read = (int)(24 + xdr_getpos(&xdr));
	xdr_destroy(&xdr);
	ck_assert_int_eq(rpc_process_task(&task), 0);
	ck_assert_int_eq(atomic_load(&cp->cp_status), 0);
	ck_assert_int_eq(cp->cp_res.status, NFS4ERR_OLD_STATEID);
	resume.rt_compound = ctx->compound;
	resume.rt_async_data = cp;
	ck_assert_uint_eq(nfs4_layout_barrier_resume(&resume), 0);
	ck_assert(inode_a->i_layout_barrier.fenced);
	ck_assert(!inode_a->i_layout_barrier.recall_in_flight);
	ck_assert_uint_eq(nfs4_layout_metadata_barrier(ctx->compound, &status,
						       nfs4_op_getattr),
			  0);
	ck_assert_int_eq(status, NFS4ERR_IO);
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

struct retry_capture {
	uint32_t calls;
	uint32_t xid;
	stateid4 recall;
	int result;
};

static struct retry_capture retry_capture;

static int fixed_retry_capture_send(struct rpc_trans *out)
{
	CB_COMPOUND4args args = { 0 };
	struct cb_pending *cp = out->rt_context;
	XDR xdr;

	ck_assert_ptr_nonnull(cp);
	ck_assert_ptr_eq(cp->cp_compound->c_rt->rt_async_data, cp);
	ck_assert(cp->cp_compound->c_rt->rt_next_action ==
		  nfs4_layout_barrier_resume);
	ck_assert(task_is_paused(cp->cp_task));
	ck_assert_uint_ge(out->rt_reply_len, 44);
	xdrmem_create(&xdr, out->rt_reply + 44, out->rt_reply_len - 44,
		      XDR_DECODE);
	ck_assert(xdr_CB_COMPOUND4args(&xdr, &args));
	xdr_destroy(&xdr);
	ck_assert_uint_eq(args.argarray.argarray_len, 2);
	ck_assert_int_eq(args.argarray.argarray_val[1].argop,
			 OP_CB_LAYOUTRECALL);
	retry_capture.calls++;
	retry_capture.xid = out->rt_info.ri_xid;
	retry_capture.recall =
		args.argarray.argarray_val[1]
			.nfs_cb_argop4_u.opcblayoutrecall.clora_recall
			.layoutrecall4_u.lor_layout.lor_stateid;
	xdr_free((xdrproc_t)xdr_CB_COMPOUND4args, (caddr_t)&args);
	return retry_capture.result;
}

static int fixed_retry_timeout_during_submit(struct rpc_trans *out)
{
	struct cb_pending *cp = out->rt_context;

	ck_assert_int_eq(fixed_retry_capture_send(out), 0);
	ck_assert(cb_timeout_expire(cp));
	ck_assert_ptr_null(cp->cp_next);
	ck_assert_ptr_null(io_take_request_by_xid(out->rt_info.ri_xid));
	ck_assert_int_eq(atomic_load(&cp->cp_status), -ETIMEDOUT);
	ck_assert_int_eq(atomic_load(&cp->cp_submit_state), 2);
	ck_assert(task_is_paused(cp->cp_task));
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 1);
	return EIO;
}

static struct nfs4_session *fixed_retry_session(struct rg_ctx *ctx)
{
	channel_attrs4 channel = { .ca_maxoperations = 4, .ca_maxrequests = 1 };
	struct nfs4_session *session = nfs4_session_alloc(
		ctx->compound->c_server_state, g_nc, &channel, 0);

	ck_assert_ptr_nonnull(session);
	session->ns_cb_fd = 42; /* intercepted before network submission */
	memcpy(inode_a->i_layout_barrier.sessionid, session->ns_sessionid,
	       sizeof(sessionid4));
	return session;
}

static struct cb_pending *fixed_retry_pending(struct rg_ctx *ctx,
					      stateid4 *recall)
{
	struct cb_pending *cp;

	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	ck_assert(nfs4_fixed_layout_recall_advance_locked(inode_a, recall));
	inode_a->i_layout_barrier.recall_in_flight = true;
	inode_a->i_layout_barrier.deadline_ns =
		reffs_now_ns() + 30ULL * 1000000000ULL;
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	cp = cb_pending_alloc(&ctx->task, ctx->compound, OP_CB_LAYOUTRECALL);
	ck_assert_ptr_nonnull(cp);
	cp->cp_barrier_inode = inode_a;
	fixed_recall_test_identity(cp);
	cp->cp_resume_action = fixed_recall_test_resume;
	cp->cp_hard_deadline_ns = inode_a->i_layout_barrier.deadline_ns;
	cp->cp_submit = fixed_retry_capture_send;
	cp->cp_xid = 0xdeadbeef;
	cp->cp_res.status = NFS4ERR_DELAY;
	atomic_store(&cp->cp_status, 0);
	inode_active_get(inode_a);
	ctx->rt.rt_async_data = cp;
	ctx->rt.rt_next_action = nfs4_layout_barrier_resume;
	ctx->compound->c_res->resarray.resarray_val[0].resop = OP_GETATTR;
	return cp;
}

static void fixed_retry_ready(struct rg_ctx *ctx, struct cb_pending *cp)
{
	cb_timeout_unregister(cp);
	atomic_store(&cp->cp_status, CB_PENDING_RETRY_READY);
	atomic_store(&ctx->task.t_state, TASK_RUNNING);
}

static struct nfs4_session *retry_lookup_old_session;
static struct rg_ctx *retry_lookup_new_ctx;
static stateid4 retry_lookup_old_grant;
static stateid4 retry_lookup_old_recall;
static unsigned retry_lookup_calls;
static bool retry_lookup_expect_retry;

void nfs4_layout_lookup_test_hook(bool retry)
{
	struct rg_ctx *commit_ctx, *return_ctx;
	LAYOUTCOMMIT4args *commit_args;
	LAYOUTRETURN4args *return_args;
	LAYOUTGET4res *new_res;
	uint32_t empty_body[2] = { 0, 0 };

	if (!retry_lookup_old_session)
		return;
	ck_assert_int_eq(retry, retry_lookup_expect_retry);
	if (!retry) {
		pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
		retry_lookup_old_recall.seqid =
			inode_a->i_layout_barrier.recall_seqid;
		memcpy(retry_lookup_old_recall.other,
		       inode_a->i_layout_barrier.stateid_other,
		       sizeof(retry_lookup_old_recall.other));
		pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	}
	retry_lookup_calls++;
	commit_ctx = make_op_ctx(inode_a, 1);
	commit_ctx->compound->c_nfs4_client = g_nc;
	commit_ctx->compound->c_args->argarray.argarray_val[0].argop =
		OP_LAYOUTCOMMIT;
	commit_args = &commit_ctx->compound->c_args->argarray.argarray_val[0]
			       .nfs_argop4_u.oplayoutcommit;
	commit_args->loca_stateid = retry_lookup_old_grant;
	commit_args->loca_last_write_offset.no_newoffset = true;
	ck_assert_uint_eq(nfs4_op_layoutcommit(commit_ctx->compound), 0);
	ck_assert_int_eq(commit_ctx->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oplayoutcommit.locr_status,
			 NFS4_OK);
	return_ctx = make_op_ctx(inode_a, 1);
	return_ctx->compound->c_nfs4_client = g_nc;
	return_ctx->compound->c_args->argarray.argarray_val[0].argop =
		OP_LAYOUTRETURN;
	return_args = &return_ctx->compound->c_args->argarray.argarray_val[0]
			       .nfs_argop4_u.oplayoutreturn;
	return_args->lora_layout_type = LAYOUT4_FLEX_FILES_V2;
	return_args->lora_iomode = LAYOUTIOMODE4_RW;
	return_args->lora_layoutreturn.lr_returntype = LAYOUTRETURN4_FILE;
	layoutreturn_file4 *file =
		&return_args->lora_layoutreturn.layoutreturn4_u.lr_layout;

	file->lrf_stateid = retry_lookup_old_recall;
	file->lrf_body.lrf_body_len = sizeof(empty_body);
	file->lrf_body.lrf_body_val = (char *)empty_body;
	ck_assert_uint_eq(nfs4_op_layoutreturn(return_ctx->compound), 0);
	ck_assert_int_eq(return_ctx->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oplayoutreturn.lorr_status,
			 NFS4_OK);
	nfs4_session_unhash(commit_ctx->compound->c_server_state,
			    retry_lookup_old_session);
	retry_lookup_old_session = NULL;
	retry_lookup_new_ctx = fixed_layoutget_context(65536);
	ck_assert_uint_eq(nfs4_op_layoutget(retry_lookup_new_ctx->compound), 0);
	new_res =
		&retry_lookup_new_ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(new_res->logr_status, NFS4_OK);
	free_rg_ctx(return_ctx);
	free_rg_ctx(commit_ctx);
}

START_TEST(test_fixed_missing_session_retry_preserves_new_grant)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	struct cb_pending *cp;
	LAYOUTGET4res *grant, *new_grant;
	stateid4 recall;
	uint64_t old_epoch, new_epoch;
	int64_t active;
	unsigned resumes = fixed_recall_resume_count;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	cp = fixed_retry_pending(ctx, &recall);
	old_epoch = cp->cp_dirty_epoch;
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	retry_lookup_old_grant =
		grant->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	retry_lookup_old_recall = recall;
	retry_lookup_old_session = session;
	retry_lookup_calls = 0;
	retry_lookup_expect_retry = true;
	memset(&retry_capture, 0, sizeof(retry_capture));
	ck_assert(dispatch_compound(ctx->compound));
	fixed_retry_ready(ctx, cp);
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_uint_eq(retry_lookup_calls, 1);
	ck_assert_ptr_null(retry_lookup_old_session);
	ck_assert_ptr_nonnull(retry_lookup_new_ctx);
	new_grant =
		&retry_lookup_new_ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	new_epoch = inode_a->i_layout_barrier.dirty_epoch;
	ck_assert_uint_ne(new_epoch, old_epoch);
	ck_assert_uint_eq(fixed_recall_resume_count, resumes + 1);
	ck_assert_uint_eq(retry_capture.calls, 0);
	ck_assert_ptr_null(ctx->rt.rt_async_data);
	ck_assert(ctx->rt.rt_next_action == NULL);
	ck_assert(inode_a->i_layout_barrier.active);
	ck_assert(inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.fenced);
	ck_assert(!inode_a->i_layout_barrier.recall_acked);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->metadata_state,
			 FFV2_METADATA_DIRTY);
	ck_assert(fixed_dm->dm_ds->ds_prototype_config.enabled);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active);
	fixed_layoutget_response_free(new_grant);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(retry_lookup_new_ctx);
	retry_lookup_new_ctx = NULL;
	free_rg_ctx(ctx);
	nfs4_session_put(session);
}
END_TEST

START_TEST(test_fixed_missing_first_session_preserves_new_grant)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	LAYOUTGET4res *grant, *new_grant;
	uint64_t old_epoch, new_epoch;
	nfsstat4 status = NFS4_OK;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	old_epoch = inode_a->i_layout_barrier.dirty_epoch;
	retry_lookup_old_grant =
		grant->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	retry_lookup_old_session = session;
	retry_lookup_calls = 0;
	retry_lookup_expect_retry = false;
	retry_lookup_new_ctx = NULL;
	ck_assert_uint_eq(nfs4_layout_metadata_barrier_inode(
				  ctx->compound, inode_a, &status,
				  fixed_recall_test_resume),
			  0);
	ck_assert_int_eq(status, NFS4ERR_DELAY);
	ck_assert_uint_eq(retry_lookup_calls, 1);
	ck_assert_ptr_nonnull(retry_lookup_new_ctx);
	new_grant =
		&retry_lookup_new_ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	new_epoch = inode_a->i_layout_barrier.dirty_epoch;
	ck_assert_uint_ne(new_epoch, old_epoch);
	ck_assert(inode_a->i_layout_barrier.active);
	ck_assert(inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.fenced);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->metadata_state,
			 FFV2_METADATA_DIRTY);
	ck_assert(fixed_dm->dm_ds->ds_prototype_config.enabled);
	fixed_layoutget_response_free(new_grant);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(retry_lookup_new_ctx);
	retry_lookup_new_ctx = NULL;
	free_rg_ctx(ctx);
	nfs4_session_put(session);
}
END_TEST

START_TEST(test_fixed_production_recall_captures_identity)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	struct cb_pending *cp;
	LAYOUTGET4res *grant;
	stateid4 recall;
	uint64_t epoch;
	clientid4 clientid;
	int64_t active;
	nfsstat4 status = NFS4_OK;
	unsigned resumes = fixed_recall_resume_count;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	ck_assert_uint_eq(nfs4_layout_metadata_barrier_inode(
				  ctx->compound, inode_a, &status,
				  fixed_recall_test_resume),
			  NFS4_OP_FLAG_ASYNC);
	ck_assert_int_eq(status, NFS4_OK);
	cp = ctx->rt.rt_async_data;
	ck_assert_ptr_nonnull(cp);
	ck_assert_ptr_eq(cp->cp_barrier_inode, inode_a);
	ck_assert(ctx->rt.rt_next_action == nfs4_layout_barrier_resume);
	ck_assert_int_eq(atomic_load(&cp->cp_status), -ENOTCONN);
	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	epoch = inode_a->i_layout_barrier.dirty_epoch;
	clientid = inode_a->i_layout_barrier.clientid;
	recall.seqid = inode_a->i_layout_barrier.recall_seqid;
	memcpy(recall.other, inode_a->i_layout_barrier.stateid_other,
	       sizeof(recall.other));
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	ck_assert_uint_eq(cp->cp_dirty_epoch, epoch);
	ck_assert_uint_eq(cp->cp_recall_clientid, clientid);
	ck_assert_mem_eq(&cp->cp_recall_stateid, &recall, sizeof(recall));
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active + 1);
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_uint_eq(fixed_recall_resume_count, resumes + 1);
	ck_assert_ptr_null(ctx->rt.rt_async_data);
	ck_assert(inode_a->i_layout_barrier.fenced);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active);
	nfs4_session_unhash(ctx->compound->c_server_state, session);
	nfs4_session_put(session);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_delay_resends_through_dispatch)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	struct cb_pending *cp;
	LAYOUTGET4res *grant;
	stateid4 recall;
	struct rpc_trans *out;
	CB_COMPOUND4res ack = { .status = NFS4_OK };
	char body[64] = { 0 };
	XDR xdr;
	int64_t active;
	nfsstat4 status = NFS4_OK;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	memset(&retry_capture, 0, sizeof(retry_capture));
	cp = fixed_retry_pending(ctx, &recall);
	ck_assert(dispatch_compound(ctx->compound));
	ck_assert(ctx->rt.rt_next_action == nfs4_layout_barrier_resume);
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 1);
	ck_assert_uint_eq(retry_capture.calls, 0);
	fixed_retry_ready(ctx, cp);
	ck_assert(dispatch_compound(ctx->compound));
	ck_assert_uint_eq(retry_capture.calls, 1);
	ck_assert_uint_ne(retry_capture.xid, 0xdeadbeef);
	ck_assert_uint_eq(cp->cp_xid, retry_capture.xid);
	ck_assert_mem_eq(&retry_capture.recall, &recall, sizeof(recall));
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 2);
	ck_assert(ctx->rt.rt_next_action == nfs4_layout_barrier_resume);
	out = io_take_request_by_xid(cp->cp_xid);
	ck_assert_ptr_nonnull(out);
	/* The test drives the dequeued task; no worker owns this fixture. */
	atomic_store(&ctx->task.t_state, TASK_RUNNING);
	xdrmem_create(&xdr, body, sizeof(body), XDR_ENCODE);
	ck_assert(xdr_CB_COMPOUND4res(&xdr, &ack));
	out->rt_body = body;
	out->rt_body_len = xdr_getpos(&xdr);
	out->rt_offset = 0;
	xdr_destroy(&xdr);
	ck_assert_int_eq(cb_reply_handler(out), 0);
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 1);
	ck_assert_int_eq(atomic_load(&cp->cp_status), 0);
	rpc_protocol_free(out);
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_ptr_null(ctx->rt.rt_async_data);
	ck_assert(ctx->rt.rt_next_action == NULL);
	ck_assert(!inode_a->i_layout_barrier.fenced);
	ck_assert(inode_a->i_layout_barrier.uncertain);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active);
	ck_assert_uint_eq(nfs4_layout_metadata_barrier(ctx->compound, &status,
						       nfs4_op_getattr),
			  0);
	ck_assert_int_eq(status, NFS4ERR_DELAY);
	nfs4_session_unhash(ctx->compound->c_server_state, session);
	nfs4_session_put(session);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_resend_failure_fences_through_dispatch)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	struct cb_pending *cp;
	LAYOUTGET4res *grant;
	stateid4 recall;
	int64_t active;
	nfsstat4 status = NFS4_OK;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	memset(&retry_capture, 0, sizeof(retry_capture));
	retry_capture.result = EIO;
	cp = fixed_retry_pending(ctx, &recall);
	ck_assert(dispatch_compound(ctx->compound));
	fixed_retry_ready(ctx, cp);
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_uint_eq(retry_capture.calls, 1);
	ck_assert_mem_eq(&retry_capture.recall, &recall, sizeof(recall));
	ck_assert_ptr_null(io_take_request_by_xid(retry_capture.xid));
	ck_assert_ptr_null(ctx->rt.rt_async_data);
	ck_assert(ctx->rt.rt_next_action == NULL);
	ck_assert(inode_a->i_layout_barrier.fenced);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active);
	ck_assert_uint_eq(nfs4_layout_metadata_barrier(ctx->compound, &status,
						       nfs4_op_getattr),
			  0);
	ck_assert_int_eq(status, NFS4ERR_IO);
	nfs4_session_unhash(ctx->compound->c_server_state, session);
	nfs4_session_put(session);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_timeout_owns_submit_failure)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	struct cb_pending *cp;
	LAYOUTGET4res *grant;
	stateid4 recall;
	int64_t active;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	memset(&retry_capture, 0, sizeof(retry_capture));
	cp = fixed_retry_pending(ctx, &recall);
	cp->cp_submit = fixed_retry_timeout_during_submit;
	ck_assert(dispatch_compound(ctx->compound));
	fixed_retry_ready(ctx, cp);
	ck_assert(dispatch_compound(ctx->compound));
	ck_assert_uint_eq(retry_capture.calls, 1);
	ck_assert_ptr_null(io_take_request_by_xid(retry_capture.xid));
	ck_assert_int_eq(atomic_load(&cp->cp_status), -ETIMEDOUT);
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 1);
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_ptr_null(ctx->rt.rt_async_data);
	ck_assert(inode_a->i_layout_barrier.fenced);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active);
	nfs4_session_unhash(ctx->compound->c_server_state, session);
	nfs4_session_put(session);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_submit_error_owns_timeout_cleanup)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct nfs4_session *session;
	struct cb_pending *cp;
	LAYOUTGET4res *grant;
	stateid4 recall;
	struct network_file_handle callback_handle;
	nfs_fh4 callback_fh;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	session = fixed_retry_session(ctx);
	memset(&retry_capture, 0, sizeof(retry_capture));
	retry_capture.result = EIO;
	cp = fixed_retry_pending(ctx, &recall);
	callback_handle.nfh_ino = inode_a->i_ino;
	callback_handle.nfh_sb = inode_a->i_sb->sb_id;
	callback_fh.nfs_fh4_len = sizeof(callback_handle);
	callback_fh.nfs_fh4_val = (char *)&callback_handle;
	task_pause(&ctx->task);
	ck_assert_int_eq(
		nfs4_cb_layoutrecall_send(session, LAYOUT4_FLEX_FILES_V2,
					  LAYOUTIOMODE4_RW, true, &callback_fh,
					  0, NFS4_UINT64_MAX, &recall, cp),
		EIO);
	ck_assert_uint_eq(retry_capture.calls, 1);
	ck_assert_ptr_null(io_take_request_by_xid(retry_capture.xid));
	ck_assert(!cb_timeout_expire(cp));
	ck_assert_ptr_null(cp->cp_next);
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 1);
	ck_assert(task_is_paused(&ctx->task));
	ck_assert(task_unpause(&ctx->task));
	ctx->rt.rt_async_data = NULL;
	ctx->rt.rt_next_action = NULL;
	cp->cp_barrier_inode = NULL;
	cb_pending_free(cp);
	inode_active_put(inode_a);
	nfs4_session_unhash(ctx->compound->c_server_state, session);
	nfs4_session_put(session);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_deadline_fences_without_resend)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct cb_pending *cp;
	LAYOUTGET4res *grant;
	stateid4 recall;
	int64_t active;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant = &ctx->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant->logr_status, NFS4_OK);
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	memset(&retry_capture, 0, sizeof(retry_capture));
	cp = fixed_retry_pending(ctx, &recall);
	ck_assert_uint_eq(atomic_load(&cp->cp_refs), 1);
	inode_a->i_layout_barrier.deadline_ns = reffs_now_ns() - 1;
	if (_i)
		atomic_store(&cp->cp_status, CB_PENDING_RETRY_READY);
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_uint_eq(retry_capture.calls, 0);
	ck_assert_ptr_null(ctx->rt.rt_async_data);
	ck_assert(inode_a->i_layout_barrier.fenced);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active);
	fixed_layoutget_response_free(grant);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_recall_accepts_inflight_commit_and_matching_return)
{
	struct rg_ctx *grant_ctx = fixed_layoutget_context(65536);
	struct rg_ctx *commit_ctx, *return_ctx;
	LAYOUTGET4res *grant_res;
	LAYOUTCOMMIT4args *commit_args;
	LAYOUTCOMMIT4res *commit_res;
	LAYOUTRETURN4args *return_args;
	LAYOUTRETURN4res *return_res;
	stateid4 grant, recall;
	uint32_t empty_body[2] = { 0, 0 };
	struct cb_pending *pending;

	ck_assert_uint_eq(nfs4_op_layoutget(grant_ctx->compound), 0);
	grant_res = &grant_ctx->compound->c_res->resarray.resarray_val[0]
			     .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant_res->logr_status, NFS4_OK);
	grant = grant_res->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
	ck_assert(nfs4_fixed_layout_recall_advance_locked(inode_a, &recall));
	inode_a->i_layout_barrier.recall_in_flight = true;
	inode_a->i_layout_barrier.deadline_ns =
		reffs_now_ns() + 30ULL * 1000000000ULL;
	pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	pending = cb_pending_alloc(&grant_ctx->task, grant_ctx->compound,
				   OP_CB_LAYOUTRECALL);
	ck_assert_ptr_nonnull(pending);
	pending->cp_barrier_inode = inode_a;
	fixed_recall_test_identity(pending);
	pending->cp_resume_action = fixed_recall_test_resume;
	pending->cp_res.status = NFS4ERR_DELAY;
	pending->cp_retry_count = 3;
	atomic_store(&pending->cp_status, 0);
	inode_active_get(inode_a);
	grant_ctx->rt.rt_async_data = pending;
	grant_ctx->rt.rt_next_action = nfs4_layout_barrier_resume;
	ck_assert(dispatch_compound(grant_ctx->compound));
	ck_assert_uint_eq(pending->cp_retry_count, 4);
	ck_assert(pending->cp_retry_wait);
	ck_assert_uint_eq(atomic_load(&grant_ctx->task.t_state), TASK_PAUSED);

	commit_ctx = make_op_ctx(inode_a, 1);
	commit_ctx->compound->c_nfs4_client = g_nc;
	commit_ctx->compound->c_args->argarray.argarray_val[0].argop =
		OP_LAYOUTCOMMIT;
	commit_args = &commit_ctx->compound->c_args->argarray.argarray_val[0]
			       .nfs_argop4_u.oplayoutcommit;
	commit_res = &commit_ctx->compound->c_res->resarray.resarray_val[0]
			      .nfs_resop4_u.oplayoutcommit;
	commit_args->loca_stateid = recall;
	commit_args->loca_stateid.seqid++;
	commit_args->loca_last_write_offset.no_newoffset = true;
	commit_args->loca_last_write_offset.newoffset4_u.no_offset = 4095;
	ck_assert_uint_eq(nfs4_op_layoutcommit(commit_ctx->compound), 0);
	ck_assert_int_eq(commit_res->locr_status, NFS4ERR_BAD_STATEID);
	ck_assert(!inode_a->i_layout_barrier.commit_seen);
	commit_args->loca_stateid = grant;
	commit_res->locr_status = NFS4_OK;
	ck_assert_uint_eq(nfs4_op_layoutcommit(commit_ctx->compound), 0);
	ck_assert_int_eq(commit_res->locr_status, NFS4_OK);
	ck_assert_uint_eq(inode_a->i_size, 4096);
	ck_assert(inode_a->i_layout_barrier.commit_seen);
	ck_assert(inode_a->i_layout_barrier.uncertain);

	return_ctx = make_op_ctx(inode_a, 1);
	return_ctx->compound->c_nfs4_client = g_nc;
	return_ctx->compound->c_args->argarray.argarray_val[0].argop =
		OP_LAYOUTRETURN;
	return_args = &return_ctx->compound->c_args->argarray.argarray_val[0]
			       .nfs_argop4_u.oplayoutreturn;
	return_res = &return_ctx->compound->c_res->resarray.resarray_val[0]
			      .nfs_resop4_u.oplayoutreturn;
	return_args->lora_layout_type = LAYOUT4_FLEX_FILES_V2;
	return_args->lora_iomode = LAYOUTIOMODE4_RW;
	return_args->lora_layoutreturn.lr_returntype = LAYOUTRETURN4_FILE;
	layoutreturn_file4 *file =
		&return_args->lora_layoutreturn.layoutreturn4_u.lr_layout;

	file->lrf_stateid = grant;
	file->lrf_body.lrf_body_len = sizeof(empty_body);
	file->lrf_body.lrf_body_val = (char *)empty_body;
	ck_assert_uint_eq(nfs4_op_layoutreturn(return_ctx->compound), 0);
	ck_assert_int_eq(return_res->lorr_status, NFS4ERR_BAD_STATEID);
	ck_assert(!inode_a->i_layout_barrier.return_seen);
	file->lrf_stateid = recall;
	return_res->lorr_status = NFS4_OK;
	ck_assert_uint_eq(nfs4_op_layoutreturn(return_ctx->compound), 0);
	ck_assert_int_eq(return_res->lorr_status, NFS4_OK);
	ck_assert(inode_a->i_layout_barrier.return_seen);
	ck_assert(!inode_a->i_layout_barrier.uncertain);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->metadata_state,
			 FFV2_METADATA_CLEAN);
	/* The return wins while retry is scheduled; no second CB is sent. */
	cb_timeout_unregister(pending);
	atomic_store(&pending->cp_status, CB_PENDING_RETRY_READY);
	atomic_store(&grant_ctx->task.t_state, TASK_RUNNING);
	ck_assert(!dispatch_compound(grant_ctx->compound));
	ck_assert_ptr_null(grant_ctx->rt.rt_async_data);
	ck_assert(!inode_a->i_layout_barrier.fenced);
	fixed_layoutget_response_free(grant_res);
	free_rg_ctx(return_ctx);
	free_rg_ctx(commit_ctx);
	free_rg_ctx(grant_ctx);
}
END_TEST

START_TEST(test_fixed_old_completion_does_not_change_new_grant)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct rg_ctx *commit_ctx, *return_ctx, *new_ctx;
	LAYOUTGET4res *grant_res, *new_res;
	LAYOUTCOMMIT4args *commit_args;
	LAYOUTRETURN4args *return_args;
	stateid4 grant, recall, new_recall;
	struct cb_pending *pending;
	uint32_t empty_body[2] = { 0, 0 };
	uint64_t new_epoch;
	int64_t active;
	unsigned resumes = fixed_recall_resume_count;

	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	grant_res = &ctx->compound->c_res->resarray.resarray_val[0]
			     .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(grant_res->logr_status, NFS4_OK);
	grant = grant_res->LAYOUTGET4res_u.logr_resok4.logr_stateid;
	pending = fixed_retry_pending(ctx, &recall);
	if (_i < 2) {
		ck_assert(dispatch_compound(ctx->compound));
		ck_assert(pending->cp_retry_wait);
	}

	commit_ctx = make_op_ctx(inode_a, 1);
	commit_ctx->compound->c_nfs4_client = g_nc;
	commit_ctx->compound->c_args->argarray.argarray_val[0].argop =
		OP_LAYOUTCOMMIT;
	commit_args = &commit_ctx->compound->c_args->argarray.argarray_val[0]
			       .nfs_argop4_u.oplayoutcommit;
	commit_args->loca_stateid = grant;
	commit_args->loca_last_write_offset.no_newoffset = true;
	ck_assert_uint_eq(nfs4_op_layoutcommit(commit_ctx->compound), 0);
	ck_assert_int_eq(commit_ctx->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oplayoutcommit.locr_status,
			 NFS4_OK);

	return_ctx = make_op_ctx(inode_a, 1);
	return_ctx->compound->c_nfs4_client = g_nc;
	return_ctx->compound->c_args->argarray.argarray_val[0].argop =
		OP_LAYOUTRETURN;
	return_args = &return_ctx->compound->c_args->argarray.argarray_val[0]
			       .nfs_argop4_u.oplayoutreturn;
	return_args->lora_layout_type = LAYOUT4_FLEX_FILES_V2;
	return_args->lora_iomode = LAYOUTIOMODE4_RW;
	return_args->lora_layoutreturn.lr_returntype = LAYOUTRETURN4_FILE;
	layoutreturn_file4 *file =
		&return_args->lora_layoutreturn.layoutreturn4_u.lr_layout;

	file->lrf_stateid = recall;
	file->lrf_body.lrf_body_len = sizeof(empty_body);
	file->lrf_body.lrf_body_val = (char *)empty_body;
	ck_assert_uint_eq(nfs4_op_layoutreturn(return_ctx->compound), 0);
	ck_assert_int_eq(return_ctx->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oplayoutreturn.lorr_status,
			 NFS4_OK);
	ck_assert(!inode_a->i_layout_barrier.uncertain);

	new_ctx = fixed_layoutget_context(65536);
	ck_assert_uint_eq(nfs4_op_layoutget(new_ctx->compound), 0);
	new_res = &new_ctx->compound->c_res->resarray.resarray_val[0]
			   .nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(new_res->logr_status, NFS4_OK);
	new_epoch = inode_a->i_layout_barrier.dirty_epoch;
	ck_assert_uint_ne(new_epoch, pending->cp_dirty_epoch);
	if (_i) {
		pthread_mutex_lock(&inode_a->i_layout_sync_mutex);
		ck_assert(nfs4_fixed_layout_recall_advance_locked(inode_a,
								  &new_recall));
		inode_a->i_layout_barrier.recall_in_flight = true;
		inode_a->i_layout_barrier.deadline_ns =
			reffs_now_ns() + 30ULL * 1000000000ULL;
		pthread_mutex_unlock(&inode_a->i_layout_sync_mutex);
	} else {
		ck_assert_uint_eq(inode_a->i_layout_barrier.deadline_ns, 0);
	}
	active = __atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED);
	memset(&retry_capture, 0, sizeof(retry_capture));
	if (_i < 2) {
		fixed_retry_ready(ctx, pending);
	} else {
		pending->cp_res.status = _i == 2 ? NFS4_OK : NFS4ERR_IO;
		atomic_store(&ctx->task.t_state, TASK_RUNNING);
	}
	ck_assert(!dispatch_compound(ctx->compound));
	ck_assert_uint_eq(fixed_recall_resume_count, resumes + 1);
	ck_assert_uint_eq(retry_capture.calls, 0);
	ck_assert_uint_eq(inode_a->i_layout_barrier.dirty_epoch, new_epoch);
	ck_assert(inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.fenced);
	if (_i) {
		ck_assert(inode_a->i_layout_barrier.recall_in_flight);
		ck_assert_uint_eq(inode_a->i_layout_barrier.recall_seqid,
				  new_recall.seqid);
		ck_assert(!inode_a->i_layout_barrier.recall_acked);
	}
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->metadata_state,
			 FFV2_METADATA_DIRTY);
	ck_assert_int_eq(__atomic_load_n(&inode_a->i_active, __ATOMIC_RELAXED),
			 active - 1);
	fixed_layoutget_response_free(new_res);
	fixed_layoutget_response_free(grant_res);
	free_rg_ctx(new_ctx);
	free_rg_ctx(return_ctx);
	free_rg_ctx(commit_ctx);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_separates_clientid_namespaces)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct compound *c = ctx->compound;
	LAYOUTGET4res *res;
	ffv2_layout4 layout = { 0 };
	XDR xdr;

	ck_assert_uint_eq(nfs4_op_layoutget(c), 0);
	res = &c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	ck_assert_uint_ne((uint64_t)nfs4_client_to_client(g_nc)->c_id,
			  fixed_dm->dm_ds->ds_prototype_config.pnfs_clientid);
	LAYOUTGET4resok *ok = &res->LAYOUTGET4res_u.logr_resok4;
	layout4 *wire = &ok->logr_layout.logr_layout_val[0];

	xdrmem_create(&xdr, wire->lo_content.loc_body.loc_body_val,
		      wire->lo_content.loc_body.loc_body_len, XDR_DECODE);
	ck_assert(xdr_ffv2_layout4(&xdr, &layout));
	xdr_destroy(&xdr);
	ffv2_mirror4 *mirror = &layout.ffv2l_mirrors.ffv2l_mirrors_val[0];
	ffv2_data_server4 *servers =
		mirror->ffv2m_stripes.ffv2m_stripes_val[0]
			.ffv2s_data_servers.ffv2s_data_servers_val;

	ck_assert_uint_eq(mirror->ffv2m_client_id,
			  fixed_dm->dm_ds->ds_prototype_config.writer_id);
	for (uint32_t i = 0; i < 2; i++) {
		ffv2_file_info4 *info =
			&servers[i].ffv2ds_file_info.ffv2ds_file_info_val[0];

		ck_assert_uint_eq(info->ffv2fi_fh_vers.nfs_fh4_len, 8);
		ck_assert_uint_eq((uint8_t)info->ffv2fi_fh_vers.nfs_fh4_val[0],
				  0x60 + i);
		ck_assert_uint_eq(((uint8_t *)&info->ffv2fi_stateid)[0],
				  0x70 + i);
	}
	ck_assert(inode_has_write_layout(inode_a));
	ck_assert(inode_a->i_layout_barrier.uncertain);
	xdr_free((xdrproc_t)xdr_ffv2_layout4, (char *)&layout);
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_wrong_writer_mutates_nothing)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct compound *c = ctx->compound;
	struct nfs4_client wrong = { 0 };
	uint32_t writer = fixed_dm->dm_ds->ds_prototype_config.writer_id;

	wrong.nc_client.c_id = clientid_make(writer + 1, 0, 0);
	c->c_nfs4_client = &wrong;
	ck_assert_uint_eq(nfs4_op_layoutget(c), 0);
	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;

	ck_assert_int_eq(res->logr_status, NFS4ERR_LAYOUTUNAVAILABLE);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->state,
			 FFV2_INVENTORY_FREE);
	ck_assert_ptr_null(inode_a->i_layout_segments);
	ck_assert(!inode_a->i_layout_barrier.active);
	ck_assert(!inode_has_write_layout(inode_a));
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_missing_writer_mutates_nothing)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct compound *c = ctx->compound;
	struct nfs4_client invalid = { 0 };

	/* Neither an absent client nor slot zero can own a CHUNK guard. */
	if (_i == 0)
		c->c_nfs4_client = NULL;
	else {
		invalid.nc_client.c_id = clientid_make(0, 0, 0);
		c->c_nfs4_client = &invalid;
	}
	ck_assert_uint_eq(nfs4_op_layoutget(c), 0);
	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;

	ck_assert_int_eq(res->logr_status, NFS4ERR_BAD_STATEID);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->state,
			 FFV2_INVENTORY_FREE);
	ck_assert_ptr_null(inode_a->i_layout_segments);
	ck_assert(!inode_a->i_layout_barrier.active);
	ck_assert(!inode_has_write_layout(inode_a));
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_failures_publish_no_rw_state)
{
	struct rg_ctx *ctx = fixed_layoutget_context(1);
	struct compound *c = ctx->compound;

	ck_assert_uint_eq(nfs4_op_layoutget(c), 0);
	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;

	ck_assert_int_eq(res->logr_status, NFS4ERR_TOOSMALL);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->state,
			 FFV2_INVENTORY_ASSIGNED);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert(!inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.recall_in_flight);

	/* GETATTR can finish, so a following CLOSE is not masked by DELAY. */
	struct rg_ctx *getattr = make_rg_ctx(1);

	set_compound_current_inode(getattr, inode_a);
	getattr->compound->c_nfs4_client = g_nc;
	getattr->compound->c_curr_op = 0;
	getattr->compound->c_args->argarray.argarray_val[0].argop = OP_GETATTR;
	ck_assert_uint_eq(nfs4_op_getattr(getattr->compound), 0);
	GETATTR4res *getattr_res =
		&getattr->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opgetattr;

	ck_assert_int_eq(getattr_res->status, NFS4_OK);
	free_rg_ctx(getattr);

	/* The retained claim is idempotently reusable by its intended writer. */
	c->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.oplayoutget.loga_maxcount = 65536;
	ck_assert_uint_eq(nfs4_op_layoutget(c), 0);
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	ck_assert(inode_has_write_layout(inode_a));
	fixed_layoutget_response_free(res);
	free_rg_ctx(ctx);
}
END_TEST

START_TEST(test_fixed_layoutget_stateid_failure_publishes_no_mode)
{
	struct rg_ctx *ctx = fixed_layoutget_context(65536);
	struct cds_lfht *stateids = inode_a->i_stateids;

	inode_a->i_stateids = NULL;
	ck_assert_uint_eq(nfs4_op_layoutget(ctx->compound), 0);
	LAYOUTGET4res *res = &ctx->compound->c_res->resarray.resarray_val[0]
				      .nfs_resop4_u.oplayoutget;

	ck_assert_int_eq(res->logr_status, NFS4ERR_DELAY);
	inode_a->i_stateids = stateids;
	ck_assert(!inode_has_write_layout(inode_a));
	ck_assert(!inode_a->i_layout_barrier.uncertain);
	ck_assert(!inode_a->i_layout_barrier.recall_in_flight);
	ck_assert_int_eq(fixed_dm->dm_ds->ds_fixed_inventory->state,
			 FFV2_INVENTORY_ASSIGNED);
	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUTGET on an ffv1 export with stripe_width = W > 1 must return
 * an ff_layout4 with M mirrors, each containing W ff_data_server4
 * entries -- the RFC 8435 sect. 5.1 flat M x W grid layoutget_build_v1
 * emits.  With N = M*W data files in the segment, the builder maps
 * seg->ls_files[m*W + w] to mirror m, stripe w.  Test uses W = 3,
 * N = 6 -> M = 2, decodes the response body as ff_layout4, and
 * asserts the grid geometry.  Also verifies the RFC 8435 sect. 5.1
 * invariant that W > 1 forces ffl_stripe_unit != 0.
 */
START_TEST(test_layoutget_build_v1_grid)
{
	struct dstore_mock *dm0 = dstore_mock_alloc(30);
	struct dstore_mock *dm1 = dstore_mock_alloc(31);
	struct dstore_mock *dm2 = dstore_mock_alloc(32);

	ck_assert_ptr_nonnull(dm0);
	ck_assert_ptr_nonnull(dm1);
	ck_assert_ptr_nonnull(dm2);

	struct layout_segments *lss = layout_segments_alloc();

	ck_assert_ptr_nonnull(lss);

	uint32_t dstore_ids[6] = { 30, 31, 32, 30, 31, 32 };
	struct layout_data_file *files = calloc(6, sizeof(*files));

	ck_assert_ptr_nonnull(files);
	for (int i = 0; i < 6; i++) {
		files[i].ldf_dstore_id = dstore_ids[i];
		files[i].ldf_fh_len = 4;
		files[i].ldf_fh[0] = (uint8_t)i;
	}

	struct layout_segment seg = {
		.ls_nfiles = 6,
		.ls_files = files,
		.ls_stripe_unit = 4096,
		.ls_layout_type = LAYOUT4_FLEX_FILES,
	};
	ck_assert_int_eq(layout_segments_add(lss, &seg), 0);
	inode_a->i_layout_segments = lss;

	test_sb->sb_layout_types |= SB_LAYOUT_FLEX_FILES;

	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	unsigned int saved_stripe_width = c->c_server_state->ss_stripe_width;

	c->c_server_state->ss_stripe_width = 3;

	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_curr_op = 0;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTGET;

	LAYOUTGET4args *la =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutget;
	la->loga_layout_type = LAYOUT4_FLEX_FILES;
	la->loga_minlength = 0;
	la->loga_length = UINT64_MAX;
	la->loga_iomode = LAYOUTIOMODE4_RW;
	la->loga_maxcount = 65536;

	uint32_t ret = nfs4_op_layoutget(c);

	c->c_server_state->ss_stripe_width = saved_stripe_width;
	test_sb->sb_layout_types &= ~SB_LAYOUT_FLEX_FILES;

	ck_assert_uint_eq(ret, 0);

	LAYOUTGET4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutget;
	ck_assert_int_eq(res->logr_status, NFS4_OK);
	LAYOUTGET4resok *resok = &res->LAYOUTGET4res_u.logr_resok4;

	ck_assert_uint_eq(resok->logr_layout.logr_layout_len, 1);

	layout4 *lo = &resok->logr_layout.logr_layout_val[0];

	ck_assert_int_eq(lo->lo_content.loc_type, LAYOUT4_FLEX_FILES);

	ff_layout4 ffl;

	memset(&ffl, 0, sizeof(ffl));
	XDR xdrs;

	xdrmem_create(&xdrs, lo->lo_content.loc_body.loc_body_val,
		      lo->lo_content.loc_body.loc_body_len, XDR_DECODE);
	ck_assert(xdr_ff_layout4(&xdrs, &ffl));
	xdr_destroy(&xdrs);

	/* M mirrors x W = 3 data servers per mirror, N = M*W = 6 -> M = 2. */
	ck_assert_uint_eq(ffl.ffl_mirrors.ffl_mirrors_len, 2);
	for (uint32_t m = 0; m < ffl.ffl_mirrors.ffl_mirrors_len; m++) {
		ff_mirror4 *mirror = &ffl.ffl_mirrors.ffl_mirrors_val[m];

		ck_assert_uint_eq(mirror->ffm_data_servers.ffm_data_servers_len,
				  3);
	}
	/* RFC 8435 sect. 5.1: W > 1 requires ffl_stripe_unit != 0. */
	ck_assert_uint_ne(ffl.ffl_stripe_unit, 0);

	xdr_free((xdrproc_t)xdr_ff_layout4, (char *)&ffl);

	/*
	 * make_rg_ctx / free_rg_ctx do not walk the resarray to free
	 * the nested op result -- fine for error-return tests but this
	 * one reaches the success path.  Release the LAYOUTGET reply's
	 * heap allocations before free_rg_ctx: the body buffer that
	 * layoutget_build_v1 malloc'd and handed off to loc_body_val
	 * (layout.c:1938), and the single-element logr_layout_val
	 * calloc (layout.c:1923).  logr_stateid is a stateid4 embedded
	 * in resok -- no free -- and the layout stateid itself is
	 * dropped by free_rg_ctx via stateid_put(c_curr_stid).
	 */
	free(lo->lo_content.loc_body.loc_body_val);
	free(resok->logr_layout.logr_layout_val);
	resok->logr_layout.logr_layout_val = NULL;
	resok->logr_layout.logr_layout_len = 0;

	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;
	free_rg_ctx(ctx);
	dstore_mock_free(dm2);
	dstore_mock_free(dm1);
	dstore_mock_free(dm0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group I: LAYOUT_WCC (RFC 9766)                                     */
/* ------------------------------------------------------------------ */

/*
 * Build a deviceid4 matching dstore_id (last 4 bytes big-endian, same
 * encoding as deviceid_to_dstore() in layout.c).
 */
static void make_deviceid(deviceid4 devid, uint32_t dstore_id)
{
	memset(devid, 0, sizeof(deviceid4));
	uint32_t net_id = htonl(dstore_id);
	memcpy(devid + 12, &net_id, sizeof(net_id));
}

/*
 * Build an XDR-encoded ff_layout_wcc4 body with one mirror, one DS,
 * deviceid matching dstore_id, and FATTR4_SIZE == reported_size.
 *
 * Caller owns the returned buffer (free() it).  *len_out is set to the
 * buffer length.
 */
static char *build_ff_wcc_body(uint32_t dstore_id, uint64_t reported_size,
			       u_int *len_out)
{
	/* Allocate a generous fixed-size buffer for the XDR encoding. */
	u_int bufsz = 512;
	char *buf = calloc(1, bufsz);

	if (!buf)
		return NULL;

	/* Build the fattr4 containing FATTR4_SIZE.
	 * bm_word is a native uint32 passed to the XDR encoder; do NOT
	 * apply htonl here -- the encoder handles byte order. */
	uint32_t bm_word = 1u << FATTR4_SIZE;
	uint32_t size_words[2] = { htonl((uint32_t)(reported_size >> 32)),
				   htonl((uint32_t)(reported_size &
						    0xFFFFFFFFu)) };

	fattr4 fa = {
		.attrmask = {
			.bitmap4_len = 1,
			.bitmap4_val = &bm_word,
		},
		.attr_vals = {
			.attrlist4_len = (u_int)(2 * sizeof(uint32_t)),
			.attrlist4_val = (char *)size_words,
		},
	};

	/* Build the ff_data_server_wcc4. */
	deviceid4 devid;
	make_deviceid(devid, dstore_id);

	nfs_fh4 empty_fh = { .nfs_fh4_len = 0, .nfs_fh4_val = NULL };

	ff_data_server_wcc4 ds_wcc = {
		.ffdsw_stateid = { 0 },
		.ffdsw_fh_vers = {
			.ffdsw_fh_vers_len = 1,
			.ffdsw_fh_vers_val = &empty_fh,
		},
		.ffdsw_attributes = fa,
	};
	memcpy(ds_wcc.ffdsw_deviceid, devid, sizeof(deviceid4));

	/* Build ff_mirror_wcc4. */
	ff_mirror_wcc4 mirror_wcc = {
		.ffmw_data_servers = {
			.ffmw_data_servers_len = 1,
			.ffmw_data_servers_val = &ds_wcc,
		},
	};

	/* Build ff_layout_wcc4. */
	ff_layout_wcc4 wcc = {
		.fflw_mirrors = {
			.fflw_mirrors_len = 1,
			.fflw_mirrors_val = &mirror_wcc,
		},
	};

	XDR xdrs;
	xdrmem_create(&xdrs, buf, bufsz, XDR_ENCODE);
	bool_t ok = xdr_ff_layout_wcc4(&xdrs, &wcc);
	u_int used = (u_int)xdr_getpos(&xdrs);
	xdr_destroy(&xdrs);

	if (!ok) {
		free(buf);
		return NULL;
	}

	*len_out = used;
	return buf;
}

/*
 * LAYOUT_WCC with an empty current filehandle must return
 * NFS4ERR_NOFILEHANDLE.
 */
START_TEST(test_layout_wcc_no_fh)
{
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;

	/* Leave c_curr_nfh zeroed (empty) and c_inode NULL. */
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUT_WCC;
	LAYOUT_WCC4args *args =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayout_wcc;
	args->lowa_type = LAYOUT4_FLEX_FILES;
	args->lowa_body.lowa_body_len = 0;
	args->lowa_body.lowa_body_val = NULL;

	uint32_t ret = nfs4_op_layout_wcc(c);

	LAYOUT_WCC4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayout_wcc;
	ck_assert_uint_eq(ret, 0);
	ck_assert_int_eq(res->lowr_status, NFS4ERR_NOFILEHANDLE);
	/* Flag must NOT be set (we returned before setting it). */
	ck_assert(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED));

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUT_WCC with a valid FH and empty body still sets the
 * COMPOUND_DS_ATTRS_REFRESHED flag (client has "spoken for" DS state
 * even without attr payload).
 */
START_TEST(test_layout_wcc_empty_body_sets_flag)
{
	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUT_WCC;
	LAYOUT_WCC4args *args =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayout_wcc;
	args->lowa_type = LAYOUT4_FLEX_FILES;
	args->lowa_body.lowa_body_len = 0;
	args->lowa_body.lowa_body_val = NULL;

	uint32_t ret = nfs4_op_layout_wcc(c);

	LAYOUT_WCC4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayout_wcc;
	ck_assert_uint_eq(ret, 0);
	ck_assert_int_eq(res->lowr_status, NFS4_OK);
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);

	free_rg_ctx(ctx);
}
END_TEST

/*
 * LAYOUT_WCC with a valid ff_layout_wcc4 body reports size 8192 for
 * dstore 20.  The cached ldf_size on the matching ldf must be updated
 * to 8192 and the flag must be set.
 */
START_TEST(test_layout_wcc_updates_cached_attrs)
{
	inode_a->i_layout_segments = mock_layout_segments_alloc(20, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);

	u_int body_len = 0;
	char *body = build_ff_wcc_body(20, 8192, &body_len);

	ck_assert_ptr_nonnull(body);

	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUT_WCC;
	LAYOUT_WCC4args *args =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayout_wcc;
	args->lowa_type = LAYOUT4_FLEX_FILES;
	args->lowa_body.lowa_body_len = body_len;
	args->lowa_body.lowa_body_val = body;

	uint32_t ret = nfs4_op_layout_wcc(c);

	LAYOUT_WCC4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayout_wcc;
	ck_assert_uint_eq(ret, 0);
	ck_assert_int_eq(res->lowr_status, NFS4_OK);
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);

	/* The ldf_size for dstore 20 must be updated to the reported value. */
	struct layout_segment *seg = &inode_a->i_layout_segments->lss_segs[0];
	ck_assert_int_eq(seg->ls_files[0].ldf_size, 8192);

	/* Inode size must reflect the DS report. */
	pthread_mutex_lock(&inode_a->i_attr_mutex);
	ck_assert_int_eq(inode_a->i_size, 8192);
	pthread_mutex_unlock(&inode_a->i_attr_mutex);

	free(body);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;

	free_rg_ctx(ctx);
}
END_TEST

/*
 * SEQUENCE PUTFH LAYOUT_WCC GETATTR: the GETATTR must NOT initiate a
 * reflected GETATTR fan-out.  COMPOUND_DS_ATTRS_REFRESHED is set by
 * LAYOUT_WCC so the fan-out condition in nfs4_op_getattr is suppressed.
 *
 * This test calls nfs4_op_layout_wcc directly (simulating the LAYOUT_WCC
 * op) then verifies the flag is set so a subsequent T1 GETATTR is a no-op
 * (same check the GETATTR handler uses).
 */
START_TEST(test_layout_wcc_getattr_no_fanout)
{
	/*
	 * Attach a write layout stateid so inode_has_write_layout() returns
	 * true.  Without LAYOUT_WCC the GETATTR T1 path would fan out.
	 */
	struct layout_stateid ls;

	insert_layout_stateid(inode_a, &ls, LAYOUT_STATEID_IOMODE_RW);
	ck_assert(inode_has_write_layout(inode_a));

	inode_a->i_layout_segments = mock_layout_segments_alloc(20, 0, NULL);
	ck_assert_ptr_nonnull(inode_a->i_layout_segments);

	u_int body_len = 0;
	char *body = build_ff_wcc_body(20, 4096, &body_len);

	ck_assert_ptr_nonnull(body);

	struct rg_ctx *ctx = make_op_ctx(inode_a, 1);
	struct compound *c = ctx->compound;

	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUT_WCC;
	LAYOUT_WCC4args *args =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayout_wcc;
	args->lowa_type = LAYOUT4_FLEX_FILES;
	args->lowa_body.lowa_body_len = body_len;
	args->lowa_body.lowa_body_val = body;

	uint32_t ret = nfs4_op_layout_wcc(c);

	ck_assert_uint_eq(ret, 0);

	/*
	 * After LAYOUT_WCC, the refreshed flag is set.  The GETATTR handler
	 * gates its reflected fan-out on:
	 *
	 *   !(c_flags & COMPOUND_DS_ATTRS_REFRESHED) && inode_has_write_layout()
	 *
	 * With the flag set, the fan-out condition evaluates to false regardless
	 * of the write-layout state.  Verify directly.
	 */
	ck_assert(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED);
	ck_assert(!(!(c->c_flags & COMPOUND_DS_ATTRS_REFRESHED) &&
		    inode_has_write_layout(inode_a)));

	remove_layout_stateid(&ls);
	free(body);
	layout_segments_free(inode_a->i_layout_segments);
	inode_a->i_layout_segments = NULL;

	free_rg_ctx(ctx);
}
END_TEST

/* A local FFv2 MDS cannot release layout state for an unhandled error. */
static void exercise_ffv2_layoutreturn(bool with_error, bool trailing,
				       bool truncated)
{
	struct client *client = nfs4_client_to_client(g_nc);
	struct layout_stateid *ls = layout_stateid_alloc(inode_a, client);
	struct rg_ctx *ctx = make_rg_ctx(1);
	struct compound *c = ctx->compound;
	LAYOUTRETURN4args *args =
		&c->c_args->argarray.argarray_val[0].nfs_argop4_u.oplayoutreturn;
	LAYOUTRETURN4res *res =
		&c->c_res->resarray.resarray_val[0].nfs_resop4_u.oplayoutreturn;
	device_error4 device_error = { .de_status = NFS4ERR_IO,
				       .de_opnum = OP_WRITE };
	ffv2_ioerr4 ioerr = { .ffv2ie_length = 4096,
			      .ffv2ie_errors = { .ffv2ie_errors_len = 1,
						 .ffv2ie_errors_val =
							 &device_error } };
	ffv2_layoutreturn4 body = { 0 };
	char encoded[256] = { 0 };
	XDR xdrs;
	u_int encoded_len;
	uint32_t id;
	struct stateid *found;

	ck_assert_ptr_nonnull(ls);
	__atomic_or_fetch(&ls->ls_state, LAYOUT_STATEID_IOMODE_RW,
			  __ATOMIC_RELEASE);
	id = ls->ls_stid.s_id;
	set_compound_current_inode(ctx, inode_a);
	c->c_nfs4_client = g_nc;
	c->c_args->argarray.argarray_val[0].argop = OP_LAYOUTRETURN;

	args->lora_layout_type = LAYOUT4_FLEX_FILES_V2;
	args->lora_iomode = LAYOUTIOMODE4_RW;
	args->lora_layoutreturn.lr_returntype = LAYOUTRETURN4_FILE;
	layoutreturn_file4 *lrf =
		&args->lora_layoutreturn.layoutreturn4_u.lr_layout;
	pack_stateid4(&lrf->lrf_stateid, &ls->ls_stid);
	ioerr.ffv2ie_stateid = lrf->lrf_stateid;
	if (with_error) {
		body.ffv2lr_ioerr_report.ffv2lr_ioerr_report_len = 1;
		body.ffv2lr_ioerr_report.ffv2lr_ioerr_report_val = &ioerr;
	}
	xdrmem_create(&xdrs, encoded, sizeof(encoded), XDR_ENCODE);
	ck_assert(xdr_ffv2_layoutreturn4(&xdrs, &body));
	encoded_len = xdr_getpos(&xdrs);
	xdr_destroy(&xdrs);
	lrf->lrf_body.lrf_body_val = encoded;
	lrf->lrf_body.lrf_body_len =
		encoded_len + (trailing ? 4 : 0) - (truncated ? 4 : 0);

	ck_assert_int_eq(nfs4_op_layoutreturn(c), 0);
	found = stateid_find(inode_a, id);
	if (with_error || trailing || truncated) {
		ck_assert_int_eq(res->lorr_status, trailing || truncated ?
							   NFS4ERR_BADXDR :
							   NFS4ERR_NOTSUPP);
		ck_assert_ptr_nonnull(found);
		ck_assert(__atomic_load_n(&ls->ls_state, __ATOMIC_ACQUIRE) &
			  LAYOUT_STATEID_IOMODE_RW);
		stateid_put(found);
		stateid_inode_unhash(&ls->ls_stid);
		stateid_client_unhash(&ls->ls_stid);
		stateid_put(&ls->ls_stid);
	} else {
		ck_assert_int_eq(res->lorr_status, NFS4_OK);
		ck_assert_ptr_null(found);
	}
	free_rg_ctx(ctx);
	synchronize_rcu();
}

START_TEST(test_ffv2_layoutreturn_error_keeps_state)
{
	exercise_ffv2_layoutreturn(true, false, false);
}
END_TEST

START_TEST(test_ffv2_layoutreturn_empty_releases_state)
{
	exercise_ffv2_layoutreturn(false, false, false);
}
END_TEST

START_TEST(test_ffv2_layoutreturn_trailing_body_keeps_state)
{
	exercise_ffv2_layoutreturn(false, true, false);
	exercise_ffv2_layoutreturn(true, true, false);
}
END_TEST

START_TEST(test_ffv2_layoutreturn_partial_decode_keeps_state)
{
	/* The first array decodes; the trailing count is absent. */
	exercise_ffv2_layoutreturn(true, false, true);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite assembly                                                      */
/* ------------------------------------------------------------------ */

Suite *reflected_getattr_suite(void)
{
	Suite *s = suite_create("Reflected GETATTR");

	/* Group A: inode_has_write_layout() baseline. */
	TCase *tc_a = tcase_create("A: inode_has_write_layout");

	tcase_add_checked_fixture(tc_a, rg_setup, rg_teardown);
	tcase_add_test(tc_a, test_inode_has_no_layout);
	tcase_add_test(tc_a, test_inode_has_read_only_layout);
	tcase_add_test(tc_a, test_inode_has_write_layout_rw);
	tcase_add_test(tc_a, test_inode_has_write_layout_both_bits);
	tcase_add_test(tc_a, test_inode_write_layout_cleared);
	tcase_add_test(tc_a, test_write_layout_per_inode);
	tcase_add_test(tc_a, test_has_write_layout_null_inode);
	suite_add_tcase(s, tc_a);

	/* Group B: PUTFH clears COMPOUND_DS_ATTRS_REFRESHED on ino switch. */
	TCase *tc_b = tcase_create("B: PUTFH flag clearing");

	tcase_add_checked_fixture(tc_b, rg_setup, rg_teardown);
	tcase_add_test(tc_b, test_putfh_clears_flag_on_ino_switch);
	tcase_add_test(tc_b, test_putfh_rejects_non_v1_before_inode_switch);
	tcase_add_test(tc_b, test_putfh_rejects_null_v1_payload);
	tcase_add_test(tc_b, test_putfh_preserves_flag_same_ino);
	tcase_add_test(tc_b, test_putfh_clears_flag_no_layout);
	tcase_add_test(tc_b, test_putfh_clears_flag_on_each_switch);
	tcase_add_test(tc_b, test_getfh_emits_v1_after_putrootfh);
	tcase_add_test(tc_b, test_getfh_emits_v1_after_putfh);
	suite_add_tcase(s, tc_b);

	/* Group D: nfs4_layout_implicit_return_rw() direct tests (G3/G4). */
	TCase *tc_d = tcase_create("D: implicit layout return");

	tcase_add_checked_fixture(tc_d, rg_client_setup, rg_client_teardown);
	tcase_add_test(tc_d, test_implicit_lr_null_client);
	tcase_add_test(tc_d, test_implicit_lr_no_layout_stateids);
	tcase_add_test(tc_d, test_implicit_lr_read_only);
	tcase_add_test(tc_d, test_implicit_lr_rw_no_segments);
	tcase_add_test(tc_d, test_implicit_lr_flag_already_set_no_layout);
	suite_add_tcase(s, tc_d);

	/* Group F: LAYOUTERROR and LAYOUTSTATS (no-fencing path). */
	TCase *tc_f = tcase_create("F: LAYOUTERROR and LAYOUTSTATS");

	tcase_add_checked_fixture(tc_f, rg_setup, rg_teardown);
	tcase_add_test(tc_f, test_layoutstats_notsupp);
	tcase_add_test(tc_f, test_layouterror_no_filehandle);
	tcase_add_test(tc_f, test_layouterror_empty_errors);
	suite_add_tcase(s, tc_f);

	/* Group C: SETATTR(size) fan-out sets COMPOUND_DS_ATTRS_REFRESHED. */
	TCase *tc_c = tcase_create("C: SETATTR size fan-out");

	tcase_add_checked_fixture(tc_c, rg_dstore_setup, rg_dstore_teardown);
	tcase_add_test(tc_c, test_setattr_size_fanout_sets_flag);
	tcase_add_test(tc_c, test_ffv2_nonzero_size_refuses_before_fanout);
	tcase_add_test(tc_c, test_ffv2_zero_size_multiple_segments_refuses);
	tcase_add_test(tc_c, test_ffv2_zero_size_multiple_files_refuses);
	tcase_add_test(tc_c, test_ffv2_zero_size_still_fans_out);
	tcase_add_test(tc_c, test_setattr_size_no_segs_no_fanout);
	tcase_add_test(tc_c, test_setattr_size_rejects_fixed_owner);
	suite_add_tcase(s, tc_c);

	/* Group E: DELEGRETURN implicit layout return with deleg stateid. */
	TCase *tc_e = tcase_create("E: DELEGRETURN implicit layout return");

	tcase_add_checked_fixture(tc_e, rg_client_dstore_setup,
				  rg_client_dstore_teardown);
	tcase_add_test(tc_e, test_delegreturn_no_fh);
	tcase_add_test(tc_e, test_delegreturn_special_stateid);
	tcase_add_test(tc_e, test_delegreturn_valid_no_layout);
	tcase_add_test(tc_e, test_delegreturn_write_layout_fires_fanout);
	suite_add_tcase(s, tc_e);

	/* Group G: LAYOUTGET standalone. */
	TCase *tc_g = tcase_create("G: LAYOUTGET standalone");

	tcase_add_checked_fixture(tc_g, rg_client_dstore_setup,
				  rg_client_dstore_teardown);
	tcase_add_test(tc_g, test_layoutget_no_fh);
	tcase_add_test(tc_g, test_layoutget_layout_unavailable);
	tcase_add_test(tc_g, test_layoutget_no_dstores);
	tcase_add_test(tc_g,
		       test_layoutget_settlement_refuses_each_failed_step);
	tcase_add_test(tc_g,
		       test_layoutget_settlement_failure_publishes_no_layout);
	tcase_add_test(tc_g, test_layoutget_toosmall);
	tcase_add_test(tc_g, test_layoutget_build_v1_grid);
	suite_add_tcase(s, tc_g);

	TCase *tc_g_fixed = tcase_create("G: fixed LAYOUTGET publication");

	tcase_add_checked_fixture(tc_g_fixed, rg_fixed_layout_setup,
				  rg_fixed_layout_teardown);
	tcase_add_test(tc_g_fixed,
		       test_fixed_layoutget_separates_clientid_namespaces);
	tcase_add_test(
		tc_g_fixed,
		test_fixed_layoutget_refuses_loose_selected_ds_before_grant);
	tcase_add_test(
		tc_g_fixed,
		test_ordinary_chunk_layoutget_waits_for_registered_grants);
	tcase_add_test(
		tc_g_fixed,
		test_new_ordinary_chunk_layoutget_does_not_create_segment);
	tcase_add_test(tc_g_fixed,
		       test_new_passthrough_layoutget_keeps_runway_result);
	tcase_add_test(
		tc_g_fixed,
		test_fixed_layoutget_checkpoint_failure_retries_before_grant);
	tcase_add_test(tc_g_fixed,
		       test_fixed_layoutget_wrong_writer_mutates_nothing);
	tcase_add_loop_test(tc_g_fixed,
			    test_fixed_layoutget_missing_writer_mutates_nothing,
			    0, 2);
	tcase_add_test(tc_g_fixed,
		       test_fixed_layoutget_failures_publish_no_rw_state);
	tcase_add_test(tc_g_fixed,
		       test_fixed_layoutget_stateid_failure_publishes_no_mode);
	tcase_add_test(tc_g_fixed,
		       test_fixed_recall_uses_authoritative_layout_seqid);
	tcase_add_test(tc_g_fixed, test_fixed_recall_skips_zero_after_wrap);
	tcase_add_test(tc_g_fixed,
		       test_fixed_recall_advances_after_intervening_read_grant);
	tcase_add_test(tc_g_fixed,
		       test_fixed_read_grants_publish_in_serial_order);
	tcase_add_test(tc_g_fixed,
		       test_fixed_old_stateid_reply_fences_metadata);
	tcase_add_test(tc_g_fixed,
		       test_fixed_recall_delay_resends_through_dispatch);
	tcase_add_test(
		tc_g_fixed,
		test_fixed_recall_resend_failure_fences_through_dispatch);
	tcase_add_test(tc_g_fixed,
		       test_fixed_recall_timeout_owns_submit_failure);
	tcase_add_test(tc_g_fixed,
		       test_fixed_recall_submit_error_owns_timeout_cleanup);
	tcase_add_test(tc_g_fixed,
		       test_fixed_missing_session_retry_preserves_new_grant);
	tcase_add_test(tc_g_fixed,
		       test_fixed_missing_first_session_preserves_new_grant);
	tcase_add_test(tc_g_fixed,
		       test_fixed_production_recall_captures_identity);
	tcase_add_loop_test(tc_g_fixed,
			    test_fixed_recall_deadline_fences_without_resend, 0,
			    2);
	tcase_add_test(
		tc_g_fixed,
		test_fixed_recall_accepts_inflight_commit_and_matching_return);
	tcase_add_loop_test(tc_g_fixed,
			    test_fixed_old_completion_does_not_change_new_grant,
			    0, 4);
	suite_add_tcase(s, tc_g_fixed);

	/* Group H: LAYOUTCOMMIT (Option B). */
	TCase *tc_h = tcase_create("H: LAYOUTCOMMIT Option B");

	tcase_add_checked_fixture(tc_h, rg_setup, rg_teardown);
	tcase_add_test(tc_h, test_layoutcommit_no_newoffset);
	tcase_add_test(tc_h, test_layoutcommit_updates_size);
	tcase_add_test(tc_h, test_layoutcommit_no_shrink);
	tcase_add_test(tc_h, test_layoutcommit_mtime_stale);
	tcase_add_test(tc_h, test_fixed_barrier_delays_after_callback_ack);
	tcase_add_test(tc_h, test_fixed_barrier_requires_commit_and_return);
	suite_add_tcase(s, tc_h);

	/*
	 * Group I: LAYOUT_WCC (RFC 9766).
	 *
	 * Tests that LAYOUT_WCC sets COMPOUND_DS_ATTRS_REFRESHED, updates
	 * cached DS attributes from the WCC body, and suppresses the
	 * reflected GETATTR fan-out on a subsequent GETATTR.
	 *
	 * test_layout_wcc_updates_cached_attrs requires a dstore mock for
	 * dstore 20 (deviceid_to_dstore decodes the wcc body's deviceid).
	 */
	TCase *tc_i_no_ds = tcase_create("I: LAYOUT_WCC basic");

	tcase_add_checked_fixture(tc_i_no_ds, rg_setup, rg_teardown);
	tcase_add_test(tc_i_no_ds, test_layout_wcc_no_fh);
	tcase_add_test(tc_i_no_ds, test_layout_wcc_empty_body_sets_flag);
	tcase_add_test(tc_i_no_ds, test_layout_wcc_getattr_no_fanout);
	suite_add_tcase(s, tc_i_no_ds);

	TCase *tc_i_ds = tcase_create("I: LAYOUT_WCC with dstore");

	tcase_add_checked_fixture(tc_i_ds, rg_dstore_setup, rg_dstore_teardown);
	tcase_add_test(tc_i_ds, test_layout_wcc_updates_cached_attrs);
	suite_add_tcase(s, tc_i_ds);

	TCase *tc_inband = tcase_create("J: in-band layout safety");

	tcase_add_checked_fixture(tc_inband, rg_dstore_setup,
				  rg_dstore_teardown);
	tcase_add_test(tc_inband, test_inband_refuses_two_data_files);
	tcase_add_test(tc_inband, test_inband_refuses_missing_single_dstore);
	tcase_add_test(tc_inband, test_inband_refuses_dstore_without_io_ops);
	tcase_add_test(tc_inband, test_inband_refuses_multiple_segments);
	tcase_add_test(tc_inband, test_inband_single_file_uses_remote_dstore);
	tcase_add_test(tc_inband, test_inband_ffv2_single_file_refuses_mds_io);
	tcase_add_test(tc_inband, test_ffv2_refuses_other_local_data_ops);
	tcase_add_test(tc_inband,
		       test_ffv2_refuses_copy_and_clone_in_both_roles);
	tcase_add_test(
		tc_inband,
		test_quarantined_saved_source_refuses_two_file_operations);
	tcase_add_test(tc_inband,
		       test_ffv2_refuses_exchange_range_in_both_roles);
	suite_add_tcase(s, tc_inband);
	TCase *tc_j = tcase_create("K: FFv2 layout return error gate");

	tcase_add_checked_fixture(tc_j, rg_client_setup, rg_client_teardown);
	tcase_add_test(tc_j, test_ffv2_layoutreturn_error_keeps_state);
	tcase_add_test(tc_j, test_ffv2_layoutreturn_empty_releases_state);
	tcase_add_test(tc_j, test_ffv2_layoutreturn_trailing_body_keeps_state);
	tcase_add_test(tc_j, test_ffv2_layoutreturn_partial_decode_keeps_state);
	suite_add_tcase(s, tc_j);

	return s;
}

int main(void)
{
	return nfs4_test_run(reflected_getattr_suite());
}
