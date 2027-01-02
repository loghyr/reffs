/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Unit tests for the CHUNK operation state machine (chunk.c).
 *
 * Tests cover the PENDING -> FINALIZED -> COMMITTED lifecycle and
 * the associated validation logic in CHUNK_WRITE, CHUNK_FINALIZE,
 * CHUNK_COMMIT, and CHUNK_READ.
 *
 * Trust table validation (stateid auth) is covered by Group I in
 * trust_stateid_test.c.  Successful operations here use a registered
 * per-test stateid so the chunk-store tests exercise the same authorization
 * boundary as the wire path.
 *
 * Groups:
 *   A. Input validation -- missing FH, zero chunk_size, CRC mismatch.
 *   B. CHUNK_WRITE happy path -- single block, multi-block, inode size.
 *   C. CHUNK_FINALIZE -- missing store, state transition.
 *   D. CHUNK_COMMIT   -- missing store, state transition.
 *   E. CHUNK_READ     -- missing store, zero count, read finalized data.
 *   F. Full state machine roundtrip: WRITE -> FINALIZE -> COMMIT -> READ.
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <check.h>
#include <urcu.h>
#include <zlib.h>

#include "nfsv42_xdr.h"
#include "reffs/backend.h"
#include "reffs/data_block.h"
#include "reffs/darwin_rpc_compat.h" /* xdr_sizeof shim on __APPLE__ */
#include "reffs/dstore.h"
#include "reffs/dstore_ops.h"
#include "reffs/filehandle.h"
#include "reffs/inode.h"
#include "reffs/server.h"
#include "reffs/super_block.h"
#include "reffs/time.h"
#include "nfs4/attr.h"
#include "nfs4/chunk_checksum.h"
#include "nfs4/chunk_epoch.h"
#include "nfs4/chunk_store.h"
#include "nfs4/client.h"
#include "nfs4/compound.h"
#include "nfs4/ops.h"

#include "nfs4/trust_stateid.h"

#include "nfs4_test_harness.h"

/* RFC 8881 counts accepted-RPC words but excludes TCP record marking. */
#define CHUNK_RPC_HEADER_BYTES (6 * sizeof(uint32_t))

/* ------------------------------------------------------------------ */
/* Compound mock helpers (adapted from trust_stateid_test.c)           */
/* ------------------------------------------------------------------ */

struct cm_ctx {
	struct rpc_trans rt;
	struct task task;
	struct compound *compound;
	struct nfs4_client *nc;
	stateid4 chunk_stateid;
	bool chunk_stateid_registered;
};

static uint8_t next_chunk_stateid = 1;

static struct cm_ctx *cm_alloc(unsigned int nops)
{
	struct cm_ctx *cm = calloc(1, sizeof(*cm));

	ck_assert_ptr_nonnull(cm);

	atomic_store_explicit(&cm->task.t_state, TASK_RUNNING,
			      memory_order_relaxed);
	cm->rt.rt_task = &cm->task;
	cm->rt.rt_fd = -1;

	struct compound *c = calloc(1, sizeof(*c));

	ck_assert_ptr_nonnull(c);
	c->c_rt = &cm->rt;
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

	verifier4 v;
	struct sockaddr_in sin;

	memset(&v, 0x11, sizeof(v));
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(0x7f000003);
	sin.sin_port = htons(2049);

	cm->nc = nfs4_client_alloc(&v, &sin, 1, 0xC0DE0001, 0);
	ck_assert_ptr_nonnull(cm->nc);
	c->c_nfs4_client = nfs4_client_get(cm->nc);

	cm->rt.rt_compound = c;
	cm->compound = c;
	return cm;
}

static void cm_set_inode(struct cm_ctx *cm, struct inode *inode)
{
	struct compound *c = cm->compound;

	super_block_put(c->c_curr_sb);
	c->c_curr_sb = super_block_get(inode->i_sb);

	inode_active_put(c->c_inode);
	c->c_inode = inode;
	inode_active_get(inode);

	c->c_curr_nfh.nfh_sb = inode->i_sb->sb_id;
	c->c_curr_nfh.nfh_ino = inode->i_ino;

	/* CHUNK tests use a real registered layout stateid, not a probe id. */
	memset(&cm->chunk_stateid, next_chunk_stateid++,
	       sizeof(cm->chunk_stateid));
	cm->chunk_stateid.seqid = 1;
	ck_assert_int_eq(trust_stateid_register_fh(
				 &cm->chunk_stateid, inode->i_sb->sb_id,
				 inode->i_ino, cm->nc->nc_client.c_id,
				 cm->nc->nc_client.c_id, 0xBEEF,
				 LAYOUTIOMODE4_RW, UINT64_MAX, ""),
			 0);
	cm->chunk_stateid_registered = true;
}

static stateid4 cm_register_read_stateid(struct cm_ctx *cm)
{
	stateid4 read_stateid;
	struct inode *inode = cm->compound->c_inode;
	memset(&read_stateid, next_chunk_stateid++, sizeof(read_stateid));
	read_stateid.seqid = 1;
	ck_assert_int_eq(
		trust_stateid_register_fh(&read_stateid, inode->i_sb->sb_id,
					  inode->i_ino, cm->nc->nc_client.c_id,
					  cm->nc->nc_client.c_id, 0xBEEF,
					  LAYOUTIOMODE4_READ, UINT64_MAX, ""),
		0);
	return read_stateid;
}

static void cm_set_op(struct cm_ctx *cm, unsigned int idx, nfs_opnum4 opnum)
{
	nfs_argop4 *arg;

	ck_assert_uint_lt(idx, cm->compound->c_args->argarray.argarray_len);
	arg = &cm->compound->c_args->argarray.argarray_val[idx];
	arg->argop = opnum;
	cm->compound->c_res->resarray.resarray_val[idx].resop = opnum;
	cm->compound->c_curr_op = (int)idx;

	if (!cm->chunk_stateid_registered)
		return;

	switch (opnum) {
	case OP_CHUNK_FINALIZE:
		arg->nfs_argop4_u.opchunk_finalize.cfa_stateid =
			cm->chunk_stateid;
		break;
	case OP_CHUNK_COMMIT:
		arg->nfs_argop4_u.opchunk_commit.cca_stateid =
			cm->chunk_stateid;
		break;
	case OP_CHUNK_ROLLBACK:
		arg->nfs_argop4_u.opchunk_rollback.cra_stateid =
			cm->chunk_stateid;
		break;
	default:
		break;
	}
}

static void cm_free(struct cm_ctx *cm)
{
	if (!cm)
		return;
	struct compound *c = cm->compound;

	if (c) {
		server_state_put(c->c_server_state);
		inode_active_put(c->c_inode);
		super_block_put(c->c_curr_sb);
		super_block_put(c->c_saved_sb);
		stateid_put(c->c_curr_stid);
		stateid_put(c->c_saved_stid);
		nfs4_client_put(c->c_nfs4_client);
		free(c->c_args->argarray.argarray_val);
		free(c->c_args);
		free(c->c_res->resarray.resarray_val);
		free(c->c_res);
		free(c);
	}
	nfs4_client_put(cm->nc);
	free(cm);
}

/* ------------------------------------------------------------------ */
/* Fixtures                                                            */
/* ------------------------------------------------------------------ */

static struct super_block *g_sb;
static struct inode *g_inode;

static void chunk_setup(void)
{
	nfs4_test_setup();
	g_sb = super_block_find(SUPER_BLOCK_ROOT_ID);
	ck_assert_ptr_nonnull(g_sb);

	uint64_t ino =
		__atomic_add_fetch(&g_sb->sb_next_ino, 1, __ATOMIC_RELAXED);
	g_inode = inode_alloc(g_sb, ino);
	ck_assert_ptr_nonnull(g_inode);
	g_inode->i_mode = S_IFREG | 0640;
}

static void chunk_teardown(void)
{
	if (g_inode) {
		inode_active_put(g_inode);
		g_inode = NULL;
	}
	if (g_sb) {
		super_block_put(g_sb);
		g_sb = NULL;
	}
	nfs4_test_teardown();
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

#define CHUNK_SZ 512

/*
 * Build CHUNK_WRITE args in slot 0.  Uses the per-test registered stateid
 * when a current filehandle is present.  Caller provides the data buffer and a
 * uint32_t CRC array (pass NULL/0 for no checksum validation).  The
 * function wraps each CRC into a checksum4 (CHECKSUM_ALG_CRC32, 4 bytes
 * big-endian) -- the cs_value buffers and the checksum4 array are heap-
 * allocated here and released by free_write_args.
 */
static void set_write_args(struct cm_ctx *cm, char *buf, uint32_t buf_len,
			   uint32_t chunk_size, uint64_t offset, uint32_t *crcs,
			   uint32_t ncrc)
{
	static uint32_t co_ids[64];
	cm_set_op(cm, 0, OP_CHUNK_WRITE);
	CHUNK_WRITE4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					  .nfs_argop4_u.opchunk_write;

	if (cm->chunk_stateid_registered)
		args->cwa_stateid = cm->chunk_stateid;
	else
		memset(&args->cwa_stateid, 0, sizeof(args->cwa_stateid));
	args->cwa_offset = offset;
	args->cwa_stable = UNSTABLE4;
	args->cwa_chunk_size = chunk_size;
	args->cwa_chunks.cwa_chunks_val = buf;
	args->cwa_chunks.cwa_chunks_len = buf_len;

	if (ncrc > 0 && crcs != NULL) {
		args->cwa_checksums.cwa_checksums_val =
			calloc(ncrc, sizeof(checksum4));
		args->cwa_checksums.cwa_checksums_len = ncrc;
		for (uint32_t i = 0; i < ncrc; i++) {
			(void)chunk_checksum_pack_crc32(
				&args->cwa_checksums.cwa_checksums_val[i],
				crcs[i]);
		}
	} else {
		args->cwa_checksums.cwa_checksums_val = NULL;
		args->cwa_checksums.cwa_checksums_len = 0;
	}

	args->cwa_payload_id = 0x4242;
	args->cwa_cohort_id = 0;
	args->cwa_client_id = 0xBEEF;
	uint32_t nchunks = chunk_size ? buf_len / chunk_size +
						(buf_len % chunk_size != 0) :
					0;
	ck_assert_uint_le(nchunks, sizeof(co_ids) / sizeof(co_ids[0]));
	args->cwa_co_ids.cwa_co_ids_len = nchunks;
	args->cwa_co_ids.cwa_co_ids_val = co_ids;
	for (uint32_t i = 0; i < nchunks; i++)
		args->cwa_co_ids.cwa_co_ids_val[i] = 99 + (uint32_t)offset + i;
}

/*
 * Release the heap allocations made by set_write_args for the
 * cwa_checksums array.  Safe to call when the array is empty.
 */
static void free_write_args(struct cm_ctx *cm)
{
	CHUNK_WRITE4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					  .nfs_argop4_u.opchunk_write;

	if (args->cwa_checksums.cwa_checksums_val) {
		for (uint32_t i = 0; i < args->cwa_checksums.cwa_checksums_len;
		     i++) {
			free(args->cwa_checksums.cwa_checksums_val[i]
				     .cs_value.cs_value_val);
		}
		free(args->cwa_checksums.cwa_checksums_val);
		args->cwa_checksums.cwa_checksums_val = NULL;
		args->cwa_checksums.cwa_checksums_len = 0;
	}
	args->cwa_co_ids.cwa_co_ids_len = 0;
}

/* Free the three per-chunk arrays from a successful CHUNK_WRITE result:
 * cwr_block_status, cwr_block_activated, cwr_owners.  Each is calloc'd
 * once per op in nfs4_op_chunk_write; without this teardown the LSAN
 * pass on every happy-path test reports direct leaks. */
static void free_write_res_at(struct cm_ctx *cm, unsigned int idx)
{
	CHUNK_WRITE4resok *ok = &cm->compound->c_res->resarray.resarray_val[idx]
					 .nfs_resop4_u.opchunk_write
					 .CHUNK_WRITE4res_u.cwr_resok4;

	free(ok->cwr_block_status.cwr_block_status_val);
	ok->cwr_block_status.cwr_block_status_val = NULL;
	ok->cwr_block_status.cwr_block_status_len = 0;

	free(ok->cwr_block_activated.cwr_block_activated_val);
	ok->cwr_block_activated.cwr_block_activated_val = NULL;
	ok->cwr_block_activated.cwr_block_activated_len = 0;

	free(ok->cwr_owners.cwr_owners_val);
	ok->cwr_owners.cwr_owners_val = NULL;
	ok->cwr_owners.cwr_owners_len = 0;
}

static void free_write_res(struct cm_ctx *cm)
{
	free_write_res_at(cm, 0);
}

/* Free the per-owner status array from a CHUNK_FINALIZE result. */
static void free_finalize_res(struct cm_ctx *cm)
{
	CHUNK_FINALIZE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.opchunk_finalize;

	free(res->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status.cfr_status_val);
	res->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status.cfr_status_val = NULL;
}

/* Free the per-owner status array from a CHUNK_COMMIT result. */
static void free_commit_res(struct cm_ctx *cm)
{
	CHUNK_COMMIT4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					 .nfs_resop4_u.opchunk_commit;

	free(res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val);
	res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val = NULL;
}

static void free_rollback_res(struct cm_ctx *cm)
{
	CHUNK_ROLLBACK4resok *ok =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opchunk_rollback.CHUNK_ROLLBACK4res_u
			 .crr_resok4;

	free(ok->crr_chunk_status.crr_chunk_status_val);
	ok->crr_chunk_status.crr_chunk_status_val = NULL;
	ok->crr_chunk_status.crr_chunk_status_len = 0;
}

/* Free the chunk data buffers from a CHUNK_READ result. */
static void free_read_res_at(struct cm_ctx *cm, unsigned int idx)
{
	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[idx]
				       .nfs_resop4_u.opchunk_read;
	CHUNK_READ4resok *resok = &res->CHUNK_READ4res_u.crr_resok4;

	for (u_int i = 0; i < resok->crr_chunks.crr_chunks_len; i++) {
		read_chunk4 *rc = &resok->crr_chunks.crr_chunks_val[i];

		/*
		 * cr_checksum.cs_value_val is allocated by
		 * chunk_checksum_pack() in nfs4_op_chunk_read; production
		 * releases it via the XDR-free path, tests must release it
		 * here.
		 */
		free(rc->cr_checksum.cs_value.cs_value_val);
		rc->cr_checksum.cs_value.cs_value_val = NULL;
		free(rc->cr_chunk.cr_chunk_val);
		rc->cr_chunk.cr_chunk_val = NULL;
	}
	free(resok->crr_chunks.crr_chunks_val);
	resok->crr_chunks.crr_chunks_val = NULL;
}

static void free_read_res(struct cm_ctx *cm)
{
	free_read_res_at(cm, 0);
}

/*
 * Clear arg/res slot idx so it can be reused for a fresh op within
 * the same compound.  Call after freeing dynamic result allocations
 * (e.g., free_write_res) so no heap pointers are overwritten.
 *
 * Multi-step tests reuse a single cm_ctx to avoid a second
 * nfs4_client_alloc with the same clientid colliding in the hash
 * table (the first cm_free drops the caller refs but the table ref
 * keeps the client hashed until nfs4_test_teardown).
 */
static void cm_reset_slot(struct cm_ctx *cm, unsigned int idx)
{
	memset(&cm->compound->c_args->argarray.argarray_val[idx], 0,
	       sizeof(nfs_argop4));
	memset(&cm->compound->c_res->resarray.resarray_val[idx], 0,
	       sizeof(nfs_resop4));
}

START_TEST(test_chunk_write_preflight_counts_prior_result)
{
	static char buf[CHUNK_SZ];
	static char prior_data[96];
	struct cm_ctx *cm = cm_alloc(2);
	struct nfs4_session session = { 0 };
	nfs_argop4 write_arg;
	COMPOUND4res single;
	u_long full_size, single_size;
	nfs_resop4 *slots;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, NULL, 0);
	write_arg = cm->compound->c_args->argarray.argarray_val[0];
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_PUTFH);
	cm_set_op(cm, 1, OP_CHUNK_WRITE);
	cm->compound->c_args->argarray.argarray_val[1] = write_arg;
	slots = cm->compound->c_res->resarray.resarray_val;

	/* Slot 0 stands for a completed, status-only preceding operation. */
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(slots[1].nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	full_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	/* Compare the preflight's COMPOUND size with the actual accepted-RPC
	 * allocation at both complete-reply boundaries. */
	struct rpc_trans wire = { 0 };

	wire.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	ck_assert_int_eq(rpc_alloc_accepted_reply(&wire, full_size), 0);
	ck_assert_uint_eq(wire.rt_reply_len - sizeof(uint32_t),
			  full_size + CHUNK_RPC_HEADER_BYTES);
	wire.rt_session_reply_limit_valid = true;
	wire.rt_session_reply_limit = full_size + CHUNK_RPC_HEADER_BYTES - 1;
	ck_assert(!rpc_accepted_reply_within_session(&wire));
	wire.rt_session_reply_limit++;
	ck_assert(rpc_accepted_reply_within_session(&wire));
	free(wire.rt_reply);
	single = *cm->compound->c_res;
	single.resarray.resarray_len = 1;
	single.resarray.resarray_val = &slots[1];
	single_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &single);
	ck_assert_uint_gt(full_size, single_size + 1);
	free_write_res_at(cm, 1);

	write_arg.nfs_argop4_u.opchunk_write.cwa_offset = 1;
	write_arg.nfs_argop4_u.opchunk_write.cwa_co_ids.cwa_co_ids_val[0] = 100;
	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_WRITE);
	cm->compound->c_args->argarray.argarray_val[1] = write_arg;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	ck_assert_uint_ge(session.ns_maxresponsesize, single_size);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(slots[1].nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 1));

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_WRITE);
	cm->compound->c_args->argarray.argarray_val[1] = write_arg;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(slots[1].nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  full_size);
	ck_assert_ptr_nonnull(chunk_store_lookup(g_inode->i_chunk_store, 1));
	free_write_res_at(cm, 1);

	/* A variable-length READ result must be measured from its live data. */
	cm->compound->c_session = NULL;
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_READ);
	slots[0].nfs_resop4_u.opread.status = NFS4_OK;
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_len =
		sizeof(prior_data);
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_val =
		prior_data;
	write_arg.nfs_argop4_u.opchunk_write.cwa_offset = 2;
	write_arg.nfs_argop4_u.opchunk_write.cwa_co_ids.cwa_co_ids_val[0] = 101;
	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_WRITE);
	cm->compound->c_args->argarray.argarray_val[1] = write_arg;
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(slots[1].nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	full_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	single = *cm->compound->c_res;
	single.resarray.resarray_len = 1;
	single.resarray.resarray_val = &slots[1];
	single_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &single);
	ck_assert_uint_gt(full_size, single_size + sizeof(prior_data));
	free_write_res_at(cm, 1);

	write_arg.nfs_argop4_u.opchunk_write.cwa_offset = 3;
	write_arg.nfs_argop4_u.opchunk_write.cwa_co_ids.cwa_co_ids_val[0] = 102;
	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_WRITE);
	cm->compound->c_args->argarray.argarray_val[1] = write_arg;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	ck_assert_uint_ge(session.ns_maxresponsesize, single_size);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(slots[1].nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 3));

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_WRITE);
	cm->compound->c_args->argarray.argarray_val[1] = write_arg;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(slots[1].nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  full_size);
	ck_assert_ptr_nonnull(chunk_store_lookup(g_inode->i_chunk_store, 3));
	free_write_res_at(cm, 1);
	cm_free(cm);
}
END_TEST

static void set_single_lifecycle_args(struct cm_ctx *cm, nfs_opnum4 op,
				      uint64_t offset, chunk_owner4 *owner)
{
	nfs_argop4 *arg;

	cm_set_op(cm, 0, op);
	arg = &cm->compound->c_args->argarray.argarray_val[0];
	if (op == OP_CHUNK_FINALIZE) {
		CHUNK_FINALIZE4args *a = &arg->nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = offset;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_len = 1;
		a->cfa_chunks.cfa_chunks_val = owner;
	} else if (op == OP_CHUNK_COMMIT) {
		CHUNK_COMMIT4args *a = &arg->nfs_argop4_u.opchunk_commit;
		a->cca_offset = offset;
		a->cca_count = 1;
		a->cca_chunks.cca_chunks_len = 1;
		a->cca_chunks.cca_chunks_val = owner;
	} else {
		CHUNK_ROLLBACK4args *a = &arg->nfs_argop4_u.opchunk_rollback;
		a->cra_offset = offset;
		a->cra_count = 1;
		a->cra_chunks.cra_chunks_len = 1;
		a->cra_chunks.cra_chunks_val = owner;
	}
}

START_TEST(test_read_grant_refuses_mutations_before_store_progress)
{
	static char payload[CHUNK_SZ] = { 1 };
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	cm_set_inode(cm, g_inode);
	stateid4 read_stateid = cm_register_read_stateid(cm);
	set_write_args(cm, payload, sizeof(payload), CHUNK_SZ, 0, NULL, 0);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.opchunk_write.cwa_stateid = read_stateid;
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_ACCESS);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_ptr_null(g_inode->i_db);
	free_write_args(cm);
	cm_reset_slot(cm, 0);

	/* The same request under its RW grant establishes a PENDING block. */
	set_write_args(cm, payload, sizeof(payload), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	struct chunk_block *blk = chunk_store_lookup(g_inode->i_chunk_store, 0);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	free_write_res(cm);
	free_write_args(cm);
	cm_reset_slot(cm, 0);

	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.opchunk_rollback.cra_stateid = read_stateid;
	nfs4_op_chunk_rollback(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_rollback.crr_status,
			 NFS4ERR_ACCESS);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	cm_reset_slot(cm, 0);

	set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, 0, &owner);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.opchunk_finalize.cfa_stateid = read_stateid;
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4ERR_ACCESS);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	cm_reset_slot(cm, 0);

	set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, 0, &owner);
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);
	free_finalize_res(cm);
	cm_reset_slot(cm, 0);

	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 0, &owner);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.opchunk_commit.cca_stateid = read_stateid;
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4ERR_ACCESS);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);
	cm_reset_slot(cm, 0);

	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 0, &owner);
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_COMMITTED);
	free_commit_res(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_lifecycle_preflights_encoded_response)
{
	static char buf[6 * CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	chunk_owner4 owner = { .co_client_id = 0xBEEF };
	struct chunk_block *blk;
	u_long encoded_size;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);
	free_write_args(cm);

	/* FINALIZE: one successful result establishes the XDR threshold. */
	cm_reset_slot(cm, 0);
	owner.co_id = 99;
	set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, 0, &owner);
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);
	free_finalize_res(cm);
	cm_reset_slot(cm, 0);
	owner.co_id = 100;
	set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, 1, &owner);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4ERR_REP_TOO_BIG);
	blk = chunk_store_lookup(g_inode->i_chunk_store, 1);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, 1, &owner);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);
	free_finalize_res(cm);
	cm->compound->c_session = NULL;

	/* Prepare two finalized blocks for the COMMIT pair. */
	for (uint64_t offset = 2; offset <= 3; offset++) {
		cm_reset_slot(cm, 0);
		owner.co_id = 99 + offset;
		set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, offset,
					  &owner);
		nfs4_op_chunk_finalize(cm->compound);
		ck_assert_int_eq(
			cm->compound->c_res->resarray.resarray_val[0]
				.nfs_resop4_u.opchunk_finalize.cfr_status,
			NFS4_OK);
		free_finalize_res(cm);
	}
	cm_reset_slot(cm, 0);
	owner.co_id = 101;
	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 2, &owner);
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);
	free_commit_res(cm);
	cm_reset_slot(cm, 0);
	owner.co_id = 102;
	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 3, &owner);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4ERR_REP_TOO_BIG);
	blk = chunk_store_lookup(g_inode->i_chunk_store, 3);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);
	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 3, &owner);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_COMMITTED);
	free_commit_res(cm);
	cm->compound->c_session = NULL;

	/* ROLLBACK carries one status for each requested owner. */
	cm_reset_slot(cm, 0);
	owner.co_id = 103;
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 4, &owner);
	nfs4_op_chunk_rollback(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_rollback.crr_status,
			 NFS4_OK);
	ck_assert_uint_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_rollback.CHUNK_ROLLBACK4res_u
			.crr_resok4.crr_chunk_status.crr_chunk_status_len,
		1);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);
	free_rollback_res(cm);
	cm_reset_slot(cm, 0);
	owner.co_id = 104;
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 5, &owner);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_rollback(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_rollback.crr_status,
			 NFS4ERR_REP_TOO_BIG);
	blk = chunk_store_lookup(g_inode->i_chunk_store, 5);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 5, &owner);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_rollback(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_rollback.crr_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 5));
	free_rollback_res(cm);
	cm->compound->c_session = NULL;
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_rollback_reports_each_owner_on_wire)
{
	static char payload[3 * CHUNK_SZ];
	chunk_owner4 owners[4] = {
		{ .co_client_id = 0xBEEF, .co_id = 99 },
		{ .co_client_id = 0xBEEF, .co_id = 777 },
		{ .co_client_id = 0xBEEF, .co_id = 101 },
		{ .co_client_id = 0xBEEF, .co_id = 100 },
	};
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_ROLLBACK4args *args;
	CHUNK_ROLLBACK4res *res, decoded = { 0 };
	CHUNK_ROLLBACK4resok *ok;
	struct chunk_store *old, *reloaded = NULL;
	XDR xdr;
	char encoded[128];
	u_long size;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, payload, sizeof(payload), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);
	free_write_args(cm);
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_ROLLBACK);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_rollback;
	args->cra_offset = 0;
	args->cra_count = 2;
	args->cra_chunks.cra_chunks_len = 4;
	args->cra_chunks.cra_chunks_val = owners;
	nfs4_op_chunk_rollback(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_rollback;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ok = &res->CHUNK_ROLLBACK4res_u.crr_resok4;
	ck_assert_uint_eq(ok->crr_chunk_status.crr_chunk_status_len, 4);
	ck_assert_int_eq(ok->crr_chunk_status.crr_chunk_status_val[0], NFS4_OK);
	ck_assert_int_eq(ok->crr_chunk_status.crr_chunk_status_val[1],
			 NFS4ERR_NO_PREDECESSOR);
	ck_assert_int_eq(ok->crr_chunk_status.crr_chunk_status_val[2],
			 NFS4ERR_INVAL);
	ck_assert_int_eq(ok->crr_chunk_status.crr_chunk_status_val[3], NFS4_OK);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 0));
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 1));
	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 2)->cb_state,
		CHUNK_STATE_PENDING);
	size = xdr_sizeof((xdrproc_t)xdr_CHUNK_ROLLBACK4res, res);
	ck_assert_uint_le(size, sizeof(encoded));
	xdrmem_create(&xdr, encoded, size, XDR_ENCODE);
	ck_assert(xdr_CHUNK_ROLLBACK4res(&xdr, res));
	ck_assert_uint_eq(xdr_getpos(&xdr), size);
	xdr_destroy(&xdr);
	xdrmem_create(&xdr, encoded, size, XDR_DECODE);
	ck_assert(xdr_CHUNK_ROLLBACK4res(&xdr, &decoded));
	ck_assert_uint_eq(decoded.CHUNK_ROLLBACK4res_u.crr_resok4
				  .crr_chunk_status.crr_chunk_status_len,
			  4);
	ck_assert_int_eq(decoded.CHUNK_ROLLBACK4res_u.crr_resok4
				 .crr_chunk_status.crr_chunk_status_val[1],
			 NFS4ERR_NO_PREDECESSOR);
	xdr_destroy(&xdr);
	xdr_free((xdrproc_t)xdr_CHUNK_ROLLBACK4res, (char *)&decoded);
	free_rollback_res(cm);

	old = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);
	ck_assert_int_eq(chunk_store_load_checked(
				 cm->compound->c_server_state->ss_state_dir,
				 g_inode->i_ino, &reloaded),
			 0);
	ck_assert_int_eq(chunk_store_lookup_any(reloaded, 0)->cb_state,
			 CHUNK_STATE_EMPTY);
	ck_assert_int_eq(chunk_store_lookup_any(reloaded, 1)->cb_state,
			 CHUNK_STATE_EMPTY);
	ck_assert_int_eq(chunk_store_lookup(reloaded, 2)->cb_state,
			 CHUNK_STATE_PENDING);
	g_inode->i_chunk_store = reloaded;
	cm_free(cm);
}
END_TEST

static void check_lifecycle_mixed_lock(nfs_opnum4 op)
{
	static char payload[2 * CHUNK_SZ];
	chunk_owner4 owners[2] = {
		{ .co_client_id = 0xBEEF, .co_id = 99 },
		{ .co_client_id = 0xBEEF, .co_id = 100 },
	};
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *old, *reloaded = NULL;
	struct chunk_block *locked;
	enum chunk_state first_state, second_state;
	nfsstat4 *entries;
	nfsstat4 status;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, payload, sizeof(payload), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);
	free_write_args(cm);
	if (op == OP_CHUNK_COMMIT) {
		cm_reset_slot(cm, 0);
		set_single_lifecycle_args(cm, OP_CHUNK_FINALIZE, 0, owners);
		CHUNK_FINALIZE4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;

		args->cfa_count = 2;
		args->cfa_chunks.cfa_chunks_len = 2;
		nfs4_op_chunk_finalize(cm->compound);
		ck_assert_int_eq(
			cm->compound->c_res->resarray.resarray_val[0]
				.nfs_resop4_u.opchunk_finalize.cfr_status,
			NFS4_OK);
		free_finalize_res(cm);
	}
	locked = chunk_store_lookup(g_inode->i_chunk_store, 1);
	ck_assert_ptr_nonnull(locked);
	locked->cb_flags |= CHUNK_BLOCK_LOCKED;
	locked->cb_lock_cohort_id = 7;
	locked->cb_lock_client_id = 0xBEEF;
	locked->cb_lock_owner_id = 777;
	g_inode->i_chunk_store->cs_dirty = true;

	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, op, 0, owners);
	if (op == OP_CHUNK_FINALIZE) {
		CHUNK_FINALIZE4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;

		args->cfa_count = 2;
		args->cfa_chunks.cfa_chunks_len = 2;
		nfs4_op_chunk_finalize(cm->compound);
		CHUNK_FINALIZE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize;

		status = res->cfr_status;
		ck_assert_uint_eq(res->CHUNK_FINALIZE4res_u.cfr_resok4
					  .cfr_status.cfr_status_len,
				  2);
		entries = res->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				  .cfr_status_val;
		first_state = CHUNK_STATE_FINALIZED;
		second_state = CHUNK_STATE_PENDING;
	} else if (op == OP_CHUNK_COMMIT) {
		CHUNK_COMMIT4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;

		args->cca_count = 2;
		args->cca_chunks.cca_chunks_len = 2;
		nfs4_op_chunk_commit(cm->compound);
		CHUNK_COMMIT4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit;

		status = res->ccr_status;
		ck_assert_uint_eq(res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status
					  .ccr_status_len,
				  2);
		entries = res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status
				  .ccr_status_val;
		first_state = CHUNK_STATE_COMMITTED;
		second_state = CHUNK_STATE_FINALIZED;
	} else {
		CHUNK_ROLLBACK4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_rollback;

		args->cra_count = 2;
		args->cra_chunks.cra_chunks_len = 2;
		nfs4_op_chunk_rollback(cm->compound);
		CHUNK_ROLLBACK4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_rollback;

		status = res->crr_status;
		ck_assert_uint_eq(
			res->CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
				.crr_chunk_status_len,
			2);
		entries = res->CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
				  .crr_chunk_status_val;
		first_state = CHUNK_STATE_EMPTY;
		second_state = CHUNK_STATE_PENDING;
	}
	ck_assert_int_eq(status, NFS4_OK);
	ck_assert_int_eq(entries[0], NFS4_OK);
	ck_assert_int_eq(entries[1], NFS4ERR_CHUNK_LOCKED);
	ck_assert_int_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 0)->cb_state,
		first_state);
	ck_assert_int_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 1)->cb_state,
		second_state);
	if (op == OP_CHUNK_FINALIZE)
		free_finalize_res(cm);
	else if (op == OP_CHUNK_COMMIT)
		free_commit_res(cm);
	else
		free_rollback_res(cm);

	old = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);
	ck_assert_int_eq(chunk_store_load_checked(
				 cm->compound->c_server_state->ss_state_dir,
				 g_inode->i_ino, &reloaded),
			 0);
	ck_assert_int_eq(chunk_store_lookup_any(reloaded, 0)->cb_state,
			 first_state);
	ck_assert_int_eq(chunk_store_lookup_any(reloaded, 1)->cb_state,
			 second_state);
	g_inode->i_chunk_store = reloaded;
	cm_free(cm);
}

START_TEST(test_chunk_finalize_mixed_lock_is_per_owner)
{
	check_lifecycle_mixed_lock(OP_CHUNK_FINALIZE);
}
END_TEST

START_TEST(test_chunk_commit_mixed_lock_is_per_owner)
{
	check_lifecycle_mixed_lock(OP_CHUNK_COMMIT);
}
END_TEST

START_TEST(test_chunk_rollback_mixed_lock_is_per_owner)
{
	check_lifecycle_mixed_lock(OP_CHUNK_ROLLBACK);
}
END_TEST

START_TEST(test_chunk_rollback_error_arm_has_no_array)
{
	nfsstat4 entry = NFS4_OK;
	CHUNK_ROLLBACK4res res = { .crr_status = NFS4ERR_INVAL };
	CHUNK_ROLLBACK4res decoded = { 0 };
	char encoded[16];
	XDR xdr;

	res.CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
		.crr_chunk_status_len = 1;
	res.CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
		.crr_chunk_status_val = &entry;
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_ROLLBACK4res, &res),
			  sizeof(nfsstat4));
	xdrmem_create(&xdr, encoded, sizeof(encoded), XDR_ENCODE);
	ck_assert(xdr_CHUNK_ROLLBACK4res(&xdr, &res));
	ck_assert_uint_eq(xdr_getpos(&xdr), sizeof(nfsstat4));
	xdr_destroy(&xdr);
	xdrmem_create(&xdr, encoded, sizeof(nfsstat4), XDR_DECODE);
	ck_assert(xdr_CHUNK_ROLLBACK4res(&xdr, &decoded));
	ck_assert_int_eq(decoded.crr_status, NFS4ERR_INVAL);
	ck_assert_uint_eq(decoded.CHUNK_ROLLBACK4res_u.crr_resok4
				  .crr_chunk_status.crr_chunk_status_len,
			  0);
	xdr_destroy(&xdr);
}
END_TEST

START_TEST(test_chunk_rollback_absent_store_reports_owner)
{
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *loaded = NULL;
	CHUNK_ROLLBACK4res *res;

	cm_set_inode(cm, g_inode);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	nfs4_op_chunk_rollback(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_rollback;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(res->CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
				  .crr_chunk_status_len,
			  1);
	ck_assert_int_eq(res->CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
				 .crr_chunk_status_val[0],
			 NFS4ERR_NO_PREDECESSOR);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_int_eq(chunk_store_load_checked(
				 cm->compound->c_server_state->ss_state_dir,
				 g_inode->i_ino, &loaded),
			 -ENOENT);
	ck_assert_ptr_null(loaded);
	free_rollback_res(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_rollback_absent_store_preflights_reply)
{
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	CHUNK_ROLLBACK4res *res;
	u_long size;

	cm_set_inode(cm, g_inode);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	nfs4_op_chunk_rollback(cm->compound);
	size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	free_rollback_res(cm);

	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	session.ns_maxresponsesize = size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_rollback(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_rollback;
	ck_assert_int_eq(res->crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(res->CHUNK_ROLLBACK4res_u.crr_resok4.crr_chunk_status
				  .crr_chunk_status_len,
			  0);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	session.ns_maxresponsesize = size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_rollback(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_rollback;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  size);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	free_rollback_res(cm);
	cm->compound->c_session = NULL;
	cm_free(cm);
}
END_TEST

static void set_chunk_lock_args(struct cm_ctx *cm, uint64_t offset,
				uint32_t count, uint64_t cohort,
				uint32_t client, uint32_t owner, uint32_t flags,
				bool adopt)
{
	cm_set_op(cm, 0, OP_CHUNK_LOCK);
	CHUNK_LOCK4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_lock;

	args->cla_stateid = cm->chunk_stateid;
	args->cla_offset = offset;
	args->cla_count = count;
	args->cla_flags = flags;
	args->cla_owner = (chunk_owner4){
		.co_cohort_id = cohort,
		.co_client_id = client,
		.co_id = owner,
	};
	args->cla_adopt.cla_adopt = adopt;
}

static void set_chunk_unlock_args(struct cm_ctx *cm, uint64_t offset,
				  uint32_t count, uint64_t cohort,
				  uint32_t client, uint32_t owner)
{
	cm_set_op(cm, 0, OP_CHUNK_UNLOCK);
	CHUNK_UNLOCK4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_unlock;

	args->cua_stateid = cm->chunk_stateid;
	args->cua_offset = offset;
	args->cua_count = count;
	args->cua_owner = (chunk_owner4){
		.co_cohort_id = cohort,
		.co_client_id = client,
		.co_id = owner,
	};
}

static void set_chunk_escrow_install_args(struct cm_ctx *cm, uint64_t epoch,
					  uint64_t offset, uint32_t count,
					  const escrow_id4 id)
{
	cm_set_op(cm, 0, OP_CHUNK_ESCROW_INSTALL);
	CHUNK_ESCROW_INSTALL4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_escrow_install;

	args->ceia_mds_epoch = epoch;
	args->ceia_offset = offset;
	args->ceia_count = count;
	memcpy(args->ceia_escrow_id, id, sizeof(args->ceia_escrow_id));
}

static void set_chunk_escrow_release_args(struct cm_ctx *cm, uint64_t epoch,
					  uint64_t offset, uint32_t count,
					  const escrow_id4 id)
{
	cm_set_op(cm, 0, OP_CHUNK_ESCROW_RELEASE);
	CHUNK_ESCROW_RELEASE4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_escrow_release;

	args->cera_mds_epoch = epoch;
	args->cera_offset = offset;
	args->cera_count = count;
	memcpy(args->cera_escrow_id, id, sizeof(args->cera_escrow_id));
}

static void set_chunk_escrow_enumerate_args(struct cm_ctx *cm, uint64_t epoch,
					    uint64_t offset, uint32_t count,
					    uint32_t maxcount)
{
	cm_set_op(cm, 0, OP_CHUNK_ESCROW_ENUMERATE);
	CHUNK_ESCROW_ENUMERATE4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_escrow_enumerate;

	args->ceea_mds_epoch = epoch;
	args->ceea_offset = offset;
	args->ceea_count = count;
	args->ceea_maxcount = maxcount;
}

/* ------------------------------------------------------------------ */
/* Group A: Input validation                                           */
/* ------------------------------------------------------------------ */

/*
 * No current filehandle must return NFS4ERR_NOFILEHANDLE.  Applies
 * to all four chunk ops; we test WRITE as the representative.
 */
START_TEST(test_chunk_write_no_fh)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	/* Deliberately no cm_set_inode -- FH remains empty. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_NOFILEHANDLE);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_special_stateid_rejected)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	memset(&cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_write.cwa_stateid,
	       0, sizeof(stateid4));

	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_BAD_STATEID);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_stateid_file_mismatch_rejected)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	cm->compound->c_curr_nfh.nfh_ino++;

	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_BAD_STATEID);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_stateid_principal_mismatch_rejected)
{
	static char buf[CHUNK_SZ];
	static const char registered_principal[] = "client@example.com";
	stateid4 stid;
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	memset(&stid, 0xA5, sizeof(stid));
	stid.seqid = 1;
	ck_assert_int_eq(trust_stateid_register_fh(
				 &stid, g_inode->i_sb->sb_id, g_inode->i_ino,
				 cm->nc->nc_client.c_id, cm->nc->nc_client.c_id,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 UINT64_MAX, registered_principal),
			 0);
	cm->compound->c_gss_principal = "other@example.com";
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.opchunk_write.cwa_stateid = stid;

	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_ACCESS);
	cm_free(cm);
}
END_TEST

/*
 * chunk_size == 0 must return NFS4ERR_INVAL.
 */
START_TEST(test_chunk_write_zero_chunk_size)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, 0 /* chunk_size=0 */, 0, NULL, 0);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_rejects_oversized_nominal_stride)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_WRITE4res *res;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, sizeof(buf), CHUNK_MAX_PAYLOAD_BYTES + 1, 0,
		       NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	free_write_args(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_zero_payload_no_store)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	CHUNK_WRITE4args *args;
	CHUNK_WRITE4res *res;
	CHUNK_WRITE4resok *ok;
	u_long success_size;
	uint32_t bogus_crc = 0;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, NULL, 0, CHUNK_SZ, 0, NULL, 0);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_write;
	args->cwa_co_ids.cwa_co_ids_val = NULL;
	args->cwa_stable = DATA_SYNC4;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ok = &res->CHUNK_WRITE4res_u.cwr_resok4;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_uint_eq(ok->cwr_count, 0);
	ck_assert_int_eq(ok->cwr_committed, FILE_SYNC4);
	ck_assert_uint_eq(ok->cwr_block_status.cwr_block_status_len, 0);
	ck_assert_uint_eq(ok->cwr_block_activated.cwr_block_activated_len, 0);
	ck_assert_uint_eq(ok->cwr_owners.cwr_owners_len, 0);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	success_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(success_size, 1);

	cm_reset_slot(cm, 0);
	set_write_args(cm, NULL, 0, CHUNK_SZ, 0, NULL, 0);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_write;
	args->cwa_co_ids.cwa_co_ids_len = 1;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	set_write_args(cm, NULL, 0, CHUNK_SZ, 0, &bogus_crc, 1);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	free_write_args(cm);

	cm_reset_slot(cm, 0);
	set_write_args(cm, NULL, 0, CHUNK_SZ, 0, NULL, 0);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_write;
	memset(&args->cwa_stateid, 0, sizeof(args->cwa_stateid));
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_BAD_STATEID);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	set_write_args(cm, NULL, 0, CHUNK_SZ, 0, NULL, 0);
	session.ns_maxresponsesize = success_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_ptr_null(g_inode->i_db);

	cm_reset_slot(cm, 0);
	set_write_args(cm, NULL, 0, CHUNK_SZ, 0, NULL, 0);
	session.ns_maxresponsesize = success_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_refuses_unrepresentable_extent)
{
	static char buf[CHUNK_SZ * 2];
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_WRITE4res *res;
	uint64_t beyond_signed_end =
		((uint64_t)INT64_MAX - CHUNK_SZ) / CHUNK_SZ + 1;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, beyond_signed_end, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	free_write_args(cm);

	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, UINT64_MAX, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	free_write_args(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_refuses_request_over_maxima)
{
	static char too_many[CHUNK_MAX_CHUNKS_PER_OP + 1];
	static char too_large[CHUNK_MAX_PAYLOAD_BYTES + 1];
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_WRITE4args *args;
	CHUNK_WRITE4res *res;
	uint32_t *co_ids;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, too_many, sizeof(too_many), sizeof(too_many), 0,
		       NULL, 0);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_write;
	co_ids = calloc(CHUNK_MAX_CHUNKS_PER_OP + 1, sizeof(*co_ids));
	ck_assert_ptr_nonnull(co_ids);
	for (uint32_t i = 0; i < CHUNK_MAX_CHUNKS_PER_OP + 1; i++)
		co_ids[i] = 99 + i;
	args->cwa_chunk_size = 1;
	args->cwa_co_ids.cwa_co_ids_len = CHUNK_MAX_CHUNKS_PER_OP + 1;
	args->cwa_co_ids.cwa_co_ids_val = co_ids;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	free(co_ids);
	free_write_args(cm);

	cm_reset_slot(cm, 0);
	set_write_args(cm, too_large, sizeof(too_large), sizeof(too_large), 0,
		       NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	free_write_args(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_preflights_encoded_response)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	CHUNK_WRITE4res *res;
	u_long encoded_size;

	cm_set_inode(cm, g_inode);
	session.ns_maxresponsesize = 1;
	cm->compound->c_session = &session;
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	free_write_args(cm);

	cm_reset_slot(cm, 0);
	cm->compound->c_session = NULL;
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);
	free_write_res(cm);
	free_write_args(cm);

	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 1, NULL, 0);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_int_eq(g_inode->i_size, CHUNK_SZ);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 1));
	free_write_args(cm);

	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 1, NULL, 0);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	ck_assert_int_eq(g_inode->i_size, 2 * CHUNK_SZ);
	free_write_res(cm);
	free_write_args(cm);
	cm->compound->c_session = NULL;
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_store_reserve_does_not_publish)
{
	struct chunk_store *cs = chunk_store_get(g_inode, NULL);

	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(chunk_store_reserve(cs, 64), 0);
	ck_assert(cs->cs_nblocks >= 65);
	ck_assert_ptr_nonnull(chunk_store_lookup_any(cs, 64));
	ck_assert_ptr_null(chunk_store_lookup(cs, 64));
	ck_assert_int_eq(cs->cs_high_water, 0);
	ck_assert(!cs->cs_dirty);
	ck_assert_int_eq(chunk_store_reserve(cs, UINT64_MAX), -ENOMEM);
	ck_assert_int_eq(cs->cs_high_water, 0);
	ck_assert(!cs->cs_dirty);
}
END_TEST

START_TEST(test_chunk_write_capacity_refusal_preserves_payload)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs;
	CHUNK_WRITE4res *res;

	cm_set_inode(cm, g_inode);
	/* The store has 1024 * 1024 slots; this index is outside it. */
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 1024 * 1024, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_DELAY);
	ck_assert_ptr_null(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, 0);
	cs = g_inode->i_chunk_store;
	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(cs->cs_high_water, 0);
	ck_assert(!cs->cs_dirty);
	ck_assert_int_eq(cs->cs_chunk_size, 0);
	ck_assert_ptr_null(
		res->CHUNK_WRITE4res_u.cwr_resok4.cwr_owners.cwr_owners_val);
	free_write_args(cm);
	cm_free(cm);
}
END_TEST

static ssize_t short_chunk_db_write(struct data_block *db
				    __attribute__((unused)),
				    const char *buffer __attribute__((unused)),
				    size_t size,
				    off_t offset __attribute__((unused)))
{
	return (ssize_t)(size / 2);
}

static int injected_chunk_alloc_error;

static int failing_chunk_db_alloc(struct data_block *db __attribute__((unused)),
				  struct inode *inode __attribute__((unused)),
				  const char *buffer __attribute__((unused)),
				  size_t size __attribute__((unused)),
				  off_t offset __attribute__((unused)))
{
	return injected_chunk_alloc_error;
}

START_TEST(test_chunk_write_initial_alloc_error_status)
{
	static char buf[CHUNK_SZ];
	uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)buf, sizeof(buf));
	static const struct {
		int error;
		nfsstat4 status;
	} cases[] = {
		{ -ENOSPC, NFS4ERR_NOSPC }, { -EDQUOT, NFS4ERR_NOSPC },
		{ -ENOMEM, NFS4ERR_DELAY }, { -EAGAIN, NFS4ERR_DELAY },
		{ -EIO, NFS4ERR_IO },
	};
	struct cm_ctx *cm = cm_alloc(1);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops fail_ops = *saved_ops;

	cm_set_inode(cm, g_inode);
	fail_ops.db_alloc = failing_chunk_db_alloc;
	g_sb->sb_ops = &fail_ops;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		injected_chunk_alloc_error = cases[i].error;
		cm_reset_slot(cm, 0);
		set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, &crc, 1);
		nfs4_op_chunk_write(cm->compound);
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;

		ck_assert_int_eq(res->cwr_status, cases[i].status);
		ck_assert_ptr_null(g_inode->i_db);
		ck_assert_int_eq(g_inode->i_size, 0);
		ck_assert_ptr_nonnull(g_inode->i_chunk_store);
		ck_assert_uint_eq(g_inode->i_chunk_store->cs_chunk_size, 0);
		ck_assert_uint_eq(g_inode->i_chunk_store->cs_checksum_algorithm,
				  0);
		ck_assert(!g_inode->i_chunk_store->cs_dirty);
		free_write_args(cm);
	}
	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_short_backend_write_is_not_success)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_WRITE4res *res;
	const struct reffs_storage_ops *saved_ops;
	struct reffs_storage_ops short_ops;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	free_write_args(cm);
	free_write_res(cm);
	ck_assert_ptr_nonnull(g_inode->i_db);
	ck_assert_int_eq(g_inode->i_size, CHUNK_SZ);

	saved_ops = g_inode->i_db->db_ops;
	short_ops = *saved_ops;
	short_ops.db_write = short_chunk_db_write;
	g_inode->i_db->db_ops = &short_ops;
	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 1, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_IO);
	g_inode->i_db->db_ops = saved_ops;
	ck_assert_int_eq(g_inode->i_size, CHUNK_SZ);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 1));
	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/*
 * CRC32 mismatch must return NFS4ERR_INVAL.  The payload is zeros so
 * we supply a deliberately wrong CRC value.
 */
START_TEST(test_chunk_write_crc_mismatch)
{
	static char buf[CHUNK_SZ]; /* zero-filled */
	uint32_t bad_crc = 0xDEADBEEF; /* not the real crc32 of zeros */
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &bad_crc, 1);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);

	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/*
 * A non-regular-file inode (directory) must return NFS4ERR_INVAL.
 */
START_TEST(test_chunk_write_not_regular_file)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	/* Temporarily make the test inode a directory. */
	mode_t saved = g_inode->i_mode;
	g_inode->i_mode = S_IFDIR | 0755;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);

	g_inode->i_mode = saved;
	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group B: CHUNK_WRITE happy path                                     */
/* ------------------------------------------------------------------ */

/*
 * Write a single chunk.  Expect NFS4_OK, cwr_count=1, and the
 * inode's chunk store populated with one PENDING block.
 */
START_TEST(test_chunk_write_single_block)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	CHUNK_WRITE4resok *ok = &res->CHUNK_WRITE4res_u.cwr_resok4;

	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_uint_eq(ok->cwr_count, 1);

	/*
	 * Wire-conformance regression guard for the three co-indexed
	 * per-chunk arrays (draft sec-CHUNK_WRITE :9062-9065): all three
	 * MUST be len == n (one entry per payload chunk).  A regression
	 * back to len == 0 for cwr_block_activated or cwr_owners would
	 * break strict decoders (Linux kernel client
	 * fs/nfs/flexfilesv2/flexfilesv2_xdr_chunk.c:547-570 returns
	 * -EPROTO on len mismatch).  cwr_block_activated stays FALSE
	 * for every element because reffs never invokes the
	 * CHUNK_WRITE_FLAGS_ACTIVATE_IF_EMPTY activation shortcut
	 * (:9163-9173); cwr_owners echoes the caller-supplied
	 * the compact cohort/client/co-id carrier.
	 */
	ck_assert_uint_eq(ok->cwr_block_status.cwr_block_status_len, 1);
	ck_assert_uint_eq(ok->cwr_block_activated.cwr_block_activated_len, 1);
	ck_assert_uint_eq(ok->cwr_owners.cwr_owners_len, 1);
	ck_assert_int_eq(ok->cwr_block_status.cwr_block_status_val[0], NFS4_OK);
	ck_assert_int_eq(ok->cwr_block_activated.cwr_block_activated_val[0],
			 false);
	ck_assert_uint_eq(ok->cwr_owners.cwr_owners_val[0].co_id, 99);

	/* Chunk store must exist with one PENDING block at offset 0. */
	struct chunk_store *cs = g_inode->i_chunk_store;

	ck_assert_ptr_nonnull(cs);
	struct chunk_block *blk = chunk_store_lookup(cs, 0);

	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	ck_assert_uint_eq(blk->cb_chunk_size, CHUNK_SZ);
	ck_assert_uint_eq(blk->cb_owner_id, 99);

	free_write_res(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_refuses_changed_file_stride)
{
	char first[CHUNK_SZ], second[CHUNK_SZ / 2], observed[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs;
	struct chunk_block saved;
	int64_t saved_size;

	memset(first, 0x4a, sizeof(first));
	memset(second, 0x5b, sizeof(second));
	cm_set_inode(cm, g_inode);
	set_write_args(cm, first, sizeof(first), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	cs = g_inode->i_chunk_store;
	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(chunk_store_persist(
				 cs, cm->compound->c_server_state->ss_state_dir,
				 g_inode->i_ino),
			 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;
	cs = chunk_store_get(g_inode,
			     cm->compound->c_server_state->ss_state_dir);
	ck_assert_ptr_nonnull(cs);
	ck_assert_uint_eq(cs->cs_chunk_size, CHUNK_SZ);
	saved = cs->cs_blocks[0];
	saved_size = g_inode->i_size;
	free_write_res(cm);
	free_write_args(cm);
	cm_reset_slot(cm, 0);

	set_write_args(cm, second, sizeof(second), CHUNK_SZ / 2, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(cs->cs_chunk_size, CHUNK_SZ);
	ck_assert_int_eq(g_inode->i_size, saved_size);
	ck_assert_int_eq(memcmp(&cs->cs_blocks[0], &saved, sizeof(saved)), 0);
	ck_assert_int_eq(data_block_read(g_inode->i_db, observed,
					 sizeof(observed), 0),
			 sizeof(observed));
	ck_assert_int_eq(memcmp(observed, first, sizeof(first)), 0);
	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/*
 * Write three chunks in a single call.  The opaque payload is 3 *
 * chunk_size bytes so nchunks == 3.  Expect three PENDING blocks.
 */
START_TEST(test_chunk_write_multi_block)
{
	static char buf[3 * CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, 3 * CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	CHUNK_WRITE4resok *ok = &res->CHUNK_WRITE4res_u.cwr_resok4;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_uint_eq(ok->cwr_count, 3);
	ck_assert_uint_eq(ok->cwr_block_status.cwr_block_status_len, 3);
	ck_assert_uint_eq(ok->cwr_block_activated.cwr_block_activated_len, 3);
	ck_assert_uint_eq(ok->cwr_owners.cwr_owners_len, 3);
	for (uint32_t i = 0; i < 3; i++) {
		ck_assert_int_eq(ok->cwr_block_status.cwr_block_status_val[i],
				 NFS4_OK);
		ck_assert_int_eq(
			ok->cwr_block_activated.cwr_block_activated_val[i],
			false);
		ck_assert_uint_eq(ok->cwr_owners.cwr_owners_val[i].co_cohort_id,
				  0);
		ck_assert_uint_eq(ok->cwr_owners.cwr_owners_val[i].co_client_id,
				  0xBEEF);
		ck_assert_uint_eq(ok->cwr_owners.cwr_owners_val[i].co_id,
				  99 + i);
	}

	struct chunk_store *cs = g_inode->i_chunk_store;

	ck_assert_ptr_nonnull(cs);
	for (uint64_t i = 0; i < 3; i++) {
		struct chunk_block *blk = chunk_store_lookup(cs, i);

		ck_assert_ptr_nonnull(blk);
		ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	}

	free_write_res(cm);
	cm_free(cm);
}
END_TEST

/* A later contested block must refuse the entire batch before the first
 * block's payload or metadata changes. The error arm carries no arrays. */
START_TEST(test_chunk_write_later_block_conflict_is_noop)
{
	char original[2 * CHUNK_SZ], replacement[2 * CHUNK_SZ];
	char observed[sizeof(original)];
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs;
	struct chunk_block before[2];
	CHUNK_WRITE4res *res;
	int64_t size_before;

	memset(original, 0x35, sizeof(original));
	memset(replacement, 0x6a, sizeof(replacement));
	cm_set_inode(cm, g_inode);
	set_write_args(cm, original, sizeof(original), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	free_write_res(cm);
	free_write_args(cm);
	cs = g_inode->i_chunk_store;
	ck_assert_ptr_nonnull(cs);
	ck_assert_ptr_nonnull(chunk_store_lookup(cs, 0));
	ck_assert_ptr_nonnull(chunk_store_lookup(cs, 1));
	/* The first position belongs to this request; the second does not. */
	cs->cs_blocks[1].cb_cohort_id = 0x1234;
	memcpy(before, cs->cs_blocks, sizeof(before));
	size_before = g_inode->i_size;
	ck_assert_int_eq(data_block_read(g_inode->i_db, observed,
					 sizeof(observed), 0),
			 (ssize_t)sizeof(observed));
	ck_assert_int_eq(memcmp(observed, original, sizeof(original)), 0);

	cm_reset_slot(cm, 0);
	set_write_args(cm, replacement, sizeof(replacement), CHUNK_SZ, 0, NULL,
		       0);
	nfs4_op_chunk_write(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_DELAY);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_WRITE4res, res),
			  sizeof(nfsstat4));
	ck_assert_ptr_null(res->CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				   .cwr_block_status_val);
	ck_assert_ptr_null(res->CHUNK_WRITE4res_u.cwr_resok4.cwr_block_activated
				   .cwr_block_activated_val);
	ck_assert_ptr_null(
		res->CHUNK_WRITE4res_u.cwr_resok4.cwr_owners.cwr_owners_val);
	ck_assert_int_eq(g_inode->i_size, size_before);
	ck_assert_int_eq(memcmp(cs->cs_blocks, before, sizeof(before)), 0);
	ck_assert_int_eq(data_block_read(g_inode->i_db, observed,
					 sizeof(observed), 0),
			 (ssize_t)sizeof(observed));
	ck_assert_int_eq(memcmp(observed, original, sizeof(original)), 0);
	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/*
 * CHUNK_WRITE must update i_size.  After writing one chunk at offset 0,
 * i_size must equal chunk_size.
 */
START_TEST(test_chunk_write_updates_inode_size)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	g_inode->i_size = 0;

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_int_eq(g_inode->i_size, CHUNK_SZ);

	free_write_res(cm);
	cm_free(cm);
}
END_TEST

/*
 * CHUNK_WRITE with a valid CRC32 must succeed.
 */
START_TEST(test_chunk_write_valid_crc)
{
	static char buf[CHUNK_SZ]; /* zero-filled */
	uint32_t good_crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &good_crc, 1);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);

	/*
	 * Stored checksum must match what we provided: algorithm
	 * CRC32, 4 bytes, big-endian encoding of good_crc.
	 */
	struct chunk_block *blk = chunk_store_lookup(g_inode->i_chunk_store, 0);

	ck_assert_ptr_nonnull(blk);
	ck_assert_uint_eq(blk->cb_checksum_algorithm, CHECKSUM_ALG_CRC32);
	ck_assert_uint_eq(blk->cb_checksum_len, 4);
	uint32_t stored = ((uint32_t)blk->cb_checksum_value[0] << 24) |
			  ((uint32_t)blk->cb_checksum_value[1] << 16) |
			  ((uint32_t)blk->cb_checksum_value[2] << 8) |
			  (uint32_t)blk->cb_checksum_value[3];
	ck_assert_uint_eq(stored, good_crc);

	free_write_args(cm);
	free_write_res(cm);
	cm_free(cm);
}
END_TEST

static void set_write_args_raw_checksum(struct cm_ctx *cm, char *buf,
					uint32_t buf_len, uint32_t chunk_size,
					uint64_t offset, uint32_t algo,
					const uint8_t *value,
					uint32_t value_len);

/*
 * Every data-bearing algorithm registered by Flex Files v2 must pass
 * through the production CHUNK_WRITE validation and storage path.  Clear
 * the store between algorithms so each iteration establishes a fresh
 * per-file checksum policy without repeating the expensive server fixture.
 */
START_TEST(test_chunk_write_registered_algorithm)
{
	static const uint32_t algorithms[] = {
		CHECKSUM_ALG_CRC32,	CHECKSUM_ALG_CRC32C,
		CHECKSUM_ALG_FLETCHER4, CHECKSUM_ALG_SHA256,
		CHECKSUM_ALG_SHA512,	CHECKSUM_ALG_BLAKE3,
	};
	char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = (char)(i * 37U + 11U);
	cm_set_inode(cm, g_inode);
	for (size_t i = 0; i < sizeof(algorithms) / sizeof(algorithms[0]);
	     i++) {
		checksum4 checksum = { 0 };
		checksum4 stored;
		struct chunk_block *blk;
		uint32_t algorithm = algorithms[i];

		cm_reset_slot(cm, 0);
		ck_assert_int_eq(chunk_checksum_pack_data(&checksum, algorithm,
							  (const uint8_t *)buf,
							  sizeof(buf)),
				 0);
		set_write_args_raw_checksum(
			cm, buf, sizeof(buf), sizeof(buf), 0, algorithm,
			(const uint8_t *)checksum.cs_value.cs_value_val,
			checksum.cs_value.cs_value_len);
		nfs4_op_chunk_write(cm->compound);

		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;

		ck_assert_int_eq(res->cwr_status, NFS4_OK);
		blk = chunk_store_lookup(g_inode->i_chunk_store, 0);
		ck_assert_ptr_nonnull(blk);
		ck_assert_uint_eq(blk->cb_checksum_algorithm, algorithm);
		ck_assert_uint_eq(blk->cb_checksum_len,
				  checksum.cs_value.cs_value_len);
		stored.cs_algorithm = blk->cb_checksum_algorithm;
		stored.cs_value.cs_value_len = blk->cb_checksum_len;
		stored.cs_value.cs_value_val = (char *)blk->cb_checksum_value;
		ck_assert_int_eq(chunk_checksum_verify(&stored,
						       (const uint8_t *)buf,
						       sizeof(buf)),
				 0);

		free(checksum.cs_value.cs_value_val);
		free_write_args(cm);
		free_write_res(cm);
		pthread_mutex_lock(&g_inode->i_attr_mutex);
		chunk_store_clear(g_inode->i_chunk_store);
		pthread_mutex_unlock(&g_inode->i_attr_mutex);
	}
	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Server-side algorithm enforcement                                    */
/* ------------------------------------------------------------------ */

/*
 * Build a CHUNK_WRITE args with a single hand-built checksum4 entry.
 * Caller is responsible for free_write_args() since we allocate the
 * checksums array via calloc directly here (set_write_args' shape
 * is uint32_t CRC -> checksum4, which doesn't let us exercise the
 * unknown-algorithm / mismatched-length paths).
 */
static void set_write_args_raw_checksum(struct cm_ctx *cm, char *buf,
					uint32_t buf_len, uint32_t chunk_size,
					uint64_t offset, uint32_t algo,
					const uint8_t *value,
					uint32_t value_len)
{
	static uint32_t co_ids[64];
	cm_set_op(cm, 0, OP_CHUNK_WRITE);
	CHUNK_WRITE4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					  .nfs_argop4_u.opchunk_write;

	if (cm->chunk_stateid_registered)
		args->cwa_stateid = cm->chunk_stateid;
	else
		memset(&args->cwa_stateid, 0, sizeof(args->cwa_stateid));
	args->cwa_offset = offset;
	args->cwa_stable = UNSTABLE4;
	args->cwa_chunk_size = chunk_size;
	args->cwa_chunks.cwa_chunks_val = buf;
	args->cwa_chunks.cwa_chunks_len = buf_len;

	args->cwa_checksums.cwa_checksums_val = calloc(1, sizeof(checksum4));
	args->cwa_checksums.cwa_checksums_len = 1;
	args->cwa_checksums.cwa_checksums_val[0].cs_algorithm = algo;
	args->cwa_checksums.cwa_checksums_val[0].cs_value.cs_value_len =
		value_len;
	if (value_len > 0) {
		uint8_t *v = calloc(1, value_len);

		if (value)
			memcpy(v, value, value_len);
		args->cwa_checksums.cwa_checksums_val[0].cs_value.cs_value_val =
			(char *)v;
	}

	args->cwa_payload_id = 0x4242;
	args->cwa_cohort_id = 0;
	args->cwa_client_id = 0xBEEF;
	uint32_t nchunks =
		chunk_size ? (buf_len + chunk_size - 1) / chunk_size : 0;
	ck_assert_uint_le(nchunks, sizeof(co_ids) / sizeof(co_ids[0]));
	args->cwa_co_ids.cwa_co_ids_len = nchunks;
	args->cwa_co_ids.cwa_co_ids_val = co_ids;
	for (uint32_t i = 0; i < nchunks; i++)
		args->cwa_co_ids.cwa_co_ids_val[i] = 99 + (uint32_t)offset + i;
}

/*
 * An unknown wire algorithm (numerically outside the registered
 * CHECKSUM_ALG_* range) must be rejected before any per-file state
 * is established.  After the rejection the chunk_store must NOT have
 * been created (the test relies on i_chunk_store staying NULL).
 */
START_TEST(test_chunk_write_unknown_algorithm_rejected)
{
	static char buf[CHUNK_SZ];
	uint8_t junk[4] = { 0, 0, 0, 0 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args_raw_checksum(cm, buf, CHUNK_SZ, CHUNK_SZ, 0,
				    /* algo */ 0xDEADBEEF, junk, 4);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/*
 * A wire algorithm we recognise but with the wrong cs_value length
 * is rejected.  CRC32 with 8 bytes is the canonical case: the
 * algorithm is fine, the length is not.
 */
START_TEST(test_chunk_write_wrong_length_rejected)
{
	static char buf[CHUNK_SZ];
	uint8_t junk[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args_raw_checksum(cm, buf, CHUNK_SZ, CHUNK_SZ, 0,
				    CHECKSUM_ALG_CRC32, junk, 8);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);

	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/*
 * First CHUNK_WRITE establishes the per-file algorithm; the
 * chunk_store carries the value forward across subsequent writes,
 * and a second write declaring a different algorithm is rejected
 * with NFS4ERR_INVAL even when that algorithm is otherwise valid
 * (correct length, in the registered set).
 */
START_TEST(test_chunk_write_per_file_algorithm_consistency)
{
	/* Step 1: write with CRC32, expect OK + cs_checksum_algorithm set. */
	static char buf[CHUNK_SZ];
	uint32_t good_crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &good_crc, 1);
	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4_OK);
	ck_assert_ptr_nonnull(g_inode->i_chunk_store);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_checksum_algorithm,
			  CHECKSUM_ALG_CRC32);

	free_write_args(cm);
	free_write_res(cm);

	/*
	 * Step 2: same file, raw CHECKSUM_ALG_CRC32C entry with the
	 * right length (4 bytes) -- pre-validation accepts the wire,
	 * but the per-file consistency check rejects with INVAL
	 * because the file is already locked to CRC32.
	 */
	cm_reset_slot(cm, 0);
	uint8_t four_bytes[4] = { 0xDE, 0xAD, 0xBE, 0xEF };

	set_write_args_raw_checksum(cm, buf, CHUNK_SZ, CHUNK_SZ, 1,
				    CHECKSUM_ALG_CRC32C, four_bytes, 4);
	nfs4_op_chunk_write(cm->compound);

	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_INVAL);

	/* File's algorithm must remain CRC32 -- the second write did
	 * not overwrite the policy. */
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_checksum_algorithm,
			  CHECKSUM_ALG_CRC32);

	free_write_args(cm);
	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group C: CHUNK_FINALIZE                                             */
/* ------------------------------------------------------------------ */

/*
 * An absent store is an evaluated owner failure, not a whole-op NOENT.
 */
START_TEST(test_chunk_finalize_no_store)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);

	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	CHUNK_FINALIZE4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	args->cfa_offset = 0;
	args->cfa_count = 1;
	args->cfa_chunks.cfa_chunks_val = &owner;
	args->cfa_chunks.cfa_chunks_len = 1;

	nfs4_op_chunk_finalize(cm->compound);

	CHUNK_FINALIZE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.opchunk_finalize;
	ck_assert_int_eq(res->cfr_status, NFS4_OK);
	ck_assert_uint_eq(
		res->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status.cfr_status_len,
		1);
	ck_assert_int_eq(res->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				 .cfr_status_val[0],
			 NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	free_finalize_res(cm);

	cm_free(cm);
}
END_TEST

/*
 * CHUNK_FINALIZE must transition PENDING blocks to FINALIZED.
 * Uses a single cm_ctx to avoid clientid hash collision between steps.
 */
START_TEST(test_chunk_finalize_transitions_state)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* Step 1: write one block -- ends up PENDING. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *wres = &cm->compound->c_res->resarray.resarray_val[0]
					 .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(wres->cwr_status, NFS4_OK);
	free_write_res(cm);

	/* Verify PENDING state before finalize. */
	struct chunk_block *blk = chunk_store_lookup(g_inode->i_chunk_store, 0);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);

	/* Step 2: finalize using the same compound context. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);

	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	CHUNK_FINALIZE4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	args->cfa_offset = 0;
	args->cfa_count = 1;
	args->cfa_chunks.cfa_chunks_val = &owner;
	args->cfa_chunks.cfa_chunks_len = 1;

	nfs4_op_chunk_finalize(cm->compound);

	CHUNK_FINALIZE4res *fres =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opchunk_finalize;
	ck_assert_int_eq(fres->cfr_status, NFS4_OK);
	ck_assert_int_eq(fres->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				 .cfr_status_val[0],
			 NFS4_OK);

	/* Block must now be FINALIZED. */
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);

	free_finalize_res(cm);
	cm_free(cm);
}
END_TEST

/*
 * Lifecycle identity includes the cohort and client fields, not just
 * co_id.  A mismatched triple must not be able to finalize another
 * writer's pending block.
 */
START_TEST(test_chunk_finalize_requires_full_owner_triple)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	CHUNK_WRITE4args *wargs =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_write;
	wargs->cwa_cohort_id = 0x1111;
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	struct chunk_block *blk = chunk_store_lookup(g_inode->i_chunk_store, 0);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	chunk_owner4 owner = {
		.co_cohort_id = 0x2222,
		.co_client_id = 0xBEEF,
		.co_id = 99,
	};
	CHUNK_FINALIZE4args *fargs =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	fargs->cfa_offset = 0;
	fargs->cfa_count = 1;
	fargs->cfa_chunks.cfa_chunks_val = &owner;
	fargs->cfa_chunks.cfa_chunks_len = 1;

	nfs4_op_chunk_finalize(cm->compound);
	CHUNK_FINALIZE4res *fres =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opchunk_finalize;
	ck_assert_int_eq(fres->cfr_status, NFS4_OK);
	ck_assert_int_eq(fres->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				 .cfr_status_val[0],
			 NFS4ERR_INVAL);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);
	free_finalize_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	owner.co_cohort_id = 0x1111;
	fargs = &cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	fargs->cfa_offset = 0;
	fargs->cfa_count = 1;
	fargs->cfa_chunks.cfa_chunks_val = &owner;
	fargs->cfa_chunks.cfa_chunks_len = 1;

	nfs4_op_chunk_finalize(cm->compound);
	fres = &cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_finalize;
	ck_assert_int_eq(fres->cfr_status, NFS4_OK);
	ck_assert_int_eq(fres->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				 .cfr_status_val[0],
			 NFS4_OK);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);
	free_finalize_res(cm);

	cm_free(cm);
}
END_TEST

/*
 * Sparse FINALIZE: encodings with variable-size shards (Mojette
 * systematic; any future projection encoding) write blocks at a
 * stride wider than they actually fill -- a data shard may write
 * one chunk per stripe while the largest parity shard writes
 * four, leaving holes at offsets in between.  FINALIZE / COMMIT
 * span the full nominal range and must tolerate the EMPTY holes
 * rather than aborting at the first one (the latent bug
 * surfaced by experiment 14, see commit history).
 *
 * This test writes blocks at offsets 0 and 4 (leaving offsets 1,
 * 2, 3 as EMPTY holes), then FINALIZEs the contiguous range
 * [0, 5).  The expected behaviour after the chunk_store_transition
 * fix: NFS4_OK, blocks 0 and 4 transition to FINALIZED, blocks
 * 1/2/3 remain EMPTY.
 */
START_TEST(test_chunk_finalize_skips_empty_in_range)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* Write block 0. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	/* Write block 4 (leaves 1, 2, 3 as EMPTY holes). */
	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 4, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	struct chunk_store *cs = g_inode->i_chunk_store;

	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(chunk_store_lookup(cs, 0)->cb_state,
			 CHUNK_STATE_PENDING);
	/* EMPTY blocks are masked by chunk_store_lookup (returns NULL);
	 * read the underlying array directly to verify the holes. */
	ck_assert_int_eq(cs->cs_blocks[1].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(cs->cs_blocks[2].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(cs->cs_blocks[3].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(chunk_store_lookup(cs, 4)->cb_state,
			 CHUNK_STATE_PENDING);

	/* FINALIZE the full nominal stride [0, 5) -- must skip holes. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);

	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owners[2] = {
		{ .co_client_id = 0xBEEF, .co_id = 99 },
		{ .co_client_id = 0xBEEF, .co_id = 103 },
	};
	CHUNK_FINALIZE4args *fargs =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	fargs->cfa_offset = 0;
	fargs->cfa_count = 5;
	fargs->cfa_chunks.cfa_chunks_val = owners;
	fargs->cfa_chunks.cfa_chunks_len = 2;

	nfs4_op_chunk_finalize(cm->compound);

	CHUNK_FINALIZE4res *fres =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opchunk_finalize;
	ck_assert_int_eq(fres->cfr_status, NFS4_OK);
	ck_assert_int_eq(fres->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				 .cfr_status_val[0],
			 NFS4_OK);
	ck_assert_int_eq(fres->CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				 .cfr_status_val[1],
			 NFS4_OK);

	/* Written blocks transitioned; holes still EMPTY (masked by
	 * lookup -- read cs_blocks directly). */
	ck_assert_int_eq(chunk_store_lookup(cs, 0)->cb_state,
			 CHUNK_STATE_FINALIZED);
	ck_assert_int_eq(cs->cs_blocks[1].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(cs->cs_blocks[2].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(cs->cs_blocks[3].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(chunk_store_lookup(cs, 4)->cb_state,
			 CHUNK_STATE_FINALIZED);

	free_finalize_res(cm);
	cm_free(cm);
}
END_TEST

/*
 * NFS4ERR_DELAY from either lifecycle operation must leave the block in
 * its prior state so a retry can complete the same transition.
 */
START_TEST(test_chunk_lifecycle_delay_preserves_state)
{
	static char buf[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_block *blk;

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	blk = chunk_store_lookup(g_inode->i_chunk_store, 0);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);

	atomic_store_explicit(&cm->compound->c_server_state
				       ->ss_test_chunk_finalize_delay_count,
			      1, memory_order_relaxed);
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		args->cfa_offset = 0;
		args->cfa_count = 1;
		args->cfa_chunks.cfa_chunks_val = &owner;
		args->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4ERR_DELAY);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_PENDING);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		args->cfa_offset = 0;
		args->cfa_count = 1;
		args->cfa_chunks.cfa_chunks_val = &owner;
		args->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);

	atomic_store_explicit(
		&cm->compound->c_server_state->ss_test_chunk_commit_delay_count,
		1, memory_order_relaxed);
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		args->cca_offset = 0;
		args->cca_count = 1;
		args->cca_chunks.cca_chunks_val = &owner;
		args->cca_chunks.cca_chunks_len = 1;
	}
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4ERR_DELAY);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *args =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		args->cca_offset = 0;
		args->cca_count = 1;
		args->cca_chunks.cca_chunks_val = &owner;
		args->cca_chunks.cca_chunks_len = 1;
	}
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	free_commit_res(cm);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_COMMITTED);

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group D: CHUNK_COMMIT                                               */
/* ------------------------------------------------------------------ */

/*
 * An absent store is an evaluated owner failure, not a whole-op NOENT.
 */
START_TEST(test_chunk_commit_no_store)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);

	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	CHUNK_COMMIT4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_commit;
	args->cca_offset = 0;
	args->cca_count = 1;
	args->cca_chunks.cca_chunks_val = &owner;
	args->cca_chunks.cca_chunks_len = 1;

	nfs4_op_chunk_commit(cm->compound);

	CHUNK_COMMIT4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					 .nfs_resop4_u.opchunk_commit;
	ck_assert_int_eq(res->ccr_status, NFS4_OK);
	ck_assert_uint_eq(
		res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_len,
		1);
	ck_assert_int_eq(
		res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val[0],
		NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	free_commit_res(cm);

	cm_free(cm);
}
END_TEST

/*
 * CHUNK_COMMIT must transition FINALIZED blocks to COMMITTED.
 * Drives the block through WRITE -> FINALIZE -> COMMIT using a single
 * cm_ctx to avoid clientid hash collision between steps.
 */
START_TEST(test_chunk_commit_transitions_state)
{
	static char buf[CHUNK_SZ];
	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* Step 1: WRITE. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	/* Step 2: FINALIZE. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);

	CHUNK_FINALIZE4args *fargs =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	fargs->cfa_offset = 0;
	fargs->cfa_count = 1;
	fargs->cfa_chunks.cfa_chunks_val = &owner;
	fargs->cfa_chunks.cfa_chunks_len = 1;

	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);

	/* Verify FINALIZED state. */
	struct chunk_block *blk = chunk_store_lookup(g_inode->i_chunk_store, 0);

	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_FINALIZED);

	/* Step 3: COMMIT. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);

	CHUNK_COMMIT4args *cargs =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_commit;
	cargs->cca_offset = 0;
	cargs->cca_count = 1;
	cargs->cca_chunks.cca_chunks_val = &owner;
	cargs->cca_chunks.cca_chunks_len = 1;

	nfs4_op_chunk_commit(cm->compound);

	CHUNK_COMMIT4res *cres = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.opchunk_commit;
	ck_assert_int_eq(cres->ccr_status, NFS4_OK);
	ck_assert_int_eq(
		cres->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val[0],
		NFS4_OK);

	/* Block must now be COMMITTED. */
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_COMMITTED);

	free_commit_res(cm);
	cm_free(cm);
}
END_TEST

/*
 * Sparse COMMIT: same shape as test_chunk_finalize_skips_empty_in_range
 * but exercises the FINALIZED -> COMMITTED transition through
 * chunk_store_transition.  Same EMPTY-skip rule must apply: COMMIT on
 * a range with EMPTY interior holes finalizes only the FINALIZED
 * blocks and leaves the holes EMPTY.
 */
START_TEST(test_chunk_commit_skips_empty_in_range)
{
	static char buf[CHUNK_SZ];
	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owners[2] = {
		{ .co_client_id = 0xBEEF, .co_id = 99 },
		{ .co_client_id = 0xBEEF, .co_id = 103 },
	};
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* Write block 0. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	/* Write block 4 (leaves 1, 2, 3 as EMPTY holes). */
	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 4, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	/* FINALIZE the full nominal range -- covers the holes. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *fargs =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		fargs->cfa_offset = 0;
		fargs->cfa_count = 5;
		fargs->cfa_chunks.cfa_chunks_val = owners;
		fargs->cfa_chunks.cfa_chunks_len = 2;
	}
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);

	/* COMMIT the full nominal range -- must also skip the holes. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *cargs =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		cargs->cca_offset = 0;
		cargs->cca_count = 5;
		cargs->cca_chunks.cca_chunks_val = owners;
		cargs->cca_chunks.cca_chunks_len = 2;
	}
	nfs4_op_chunk_commit(cm->compound);

	CHUNK_COMMIT4res *cres = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.opchunk_commit;
	ck_assert_int_eq(cres->ccr_status, NFS4_OK);
	ck_assert_int_eq(
		cres->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val[0],
		NFS4_OK);
	ck_assert_int_eq(
		cres->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val[1],
		NFS4_OK);

	struct chunk_store *cs = g_inode->i_chunk_store;

	ck_assert_int_eq(chunk_store_lookup(cs, 0)->cb_state,
			 CHUNK_STATE_COMMITTED);
	ck_assert_int_eq(cs->cs_blocks[1].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(cs->cs_blocks[2].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(cs->cs_blocks[3].cb_state, CHUNK_STATE_EMPTY);
	ck_assert_int_eq(chunk_store_lookup(cs, 4)->cb_state,
			 CHUNK_STATE_COMMITTED);

	free_commit_res(cm);
	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group E: CHUNK_READ                                                 */
/* ------------------------------------------------------------------ */

static void mark_chunked(struct inode *inode, enum inode_chunked_state st);

/*
 * CHUNK_READ of an empty file succeeds with an empty result and EOF.
 */
/* Measure the additive CHUNK_READ prefix model against actual XDR output. */
START_TEST(test_chunk_read_prefix_xdr_size_is_additive)
{
	char prior_data[3] = { 1, 2, 3 };
	char stored_data[5] = { 4, 5, 6, 7, 8 };
	char hole_data[7] = { 0 };
	char checksum_a[4] = { 1, 2, 3, 4 };
	char checksum_b[4] = { 5, 6, 7, 8 };
	char encoded[1024];
	read_chunk4 chunks[3] = { 0 };
	nfs_resop4 slots[2] = { 0 }, base_slots[2];
	COMPOUND4res full = { 0 }, base;
	CHUNK_READ4resok *read_ok;
	u_long predicted, full_size, base_size, entry_size;
	XDR xdr;

	slots[0].resop = OP_READ;
	slots[0].nfs_resop4_u.opread.status = NFS4_OK;
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_len =
		sizeof(prior_data);
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_val =
		prior_data;
	slots[1].resop = OP_CHUNK_READ;
	slots[1].nfs_resop4_u.opchunk_read.crr_status = NFS4_OK;
	read_ok =
		&slots[1].nfs_resop4_u.opchunk_read.CHUNK_READ4res_u.crr_resok4;
	read_ok->crr_eof = FALSE;
	read_ok->crr_chunks.crr_chunks_len = 3;
	read_ok->crr_chunks.crr_chunks_val = chunks;

	chunks[0].cr_status = NFS4_OK;
	chunks[0].cr_checksum.cs_algorithm = CHECKSUM_ALG_CRC32;
	chunks[0].cr_checksum.cs_value.cs_value_len = sizeof(checksum_a);
	chunks[0].cr_checksum.cs_value.cs_value_val = checksum_a;
	chunks[0].cr_effective_len = sizeof(stored_data);
	chunks[0].cr_chunk.cr_chunk_len = sizeof(stored_data);
	chunks[0].cr_chunk.cr_chunk_val = stored_data;
	chunks[1].cr_status = NFS4ERR_NOENT;
	chunks[1].cr_checksum.cs_algorithm = CHECKSUM_ALG_CRC32;
	chunks[1].cr_checksum.cs_value.cs_value_len = sizeof(checksum_b);
	chunks[1].cr_checksum.cs_value.cs_value_val = checksum_b;
	chunks[1].cr_effective_len = sizeof(hole_data);
	chunks[1].cr_chunk.cr_chunk_len = sizeof(hole_data);
	chunks[1].cr_chunk.cr_chunk_val = hole_data;
	chunks[2].cr_status = NFS4ERR_IO;
	chunks[2].cr_checksum.cs_algorithm = CHECKSUM_ALG_NONE;

	full.status = NFS4_OK;
	full.tag.utf8string_len = 3;
	full.tag.utf8string_val = "tag";
	full.resarray.resarray_len = 2;
	full.resarray.resarray_val = slots;
	full_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &full);
	ck_assert_uint_gt(full_size, 0);

	base = full;
	memcpy(base_slots, slots, sizeof(slots));
	base.resarray.resarray_val = base_slots;
	read_ok =
		&base_slots[1]
			 .nfs_resop4_u.opchunk_read.CHUNK_READ4res_u.crr_resok4;
	read_ok->crr_chunks.crr_chunks_len = 0;
	read_ok->crr_chunks.crr_chunks_val = NULL;
	base_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &base);
	ck_assert_uint_gt(base_size, 0);
	predicted = base_size;
	for (size_t i = 0; i < 3; i++) {
		read_chunk4 entry = chunks[i];
		nfs_resop4 prefix_slots[2];
		COMPOUND4res prefix = full;
		u_long payload_size = entry.cr_chunk.cr_chunk_len;

		entry.cr_chunk.cr_chunk_len = 0;
		entry.cr_chunk.cr_chunk_val = NULL;
		entry_size = xdr_sizeof((xdrproc_t)xdr_read_chunk4, &entry);
		ck_assert_uint_gt(entry_size, 0);
		predicted += entry_size + ((payload_size + 3) & ~3UL);
		memcpy(prefix_slots, slots, sizeof(slots));
		prefix.resarray.resarray_val = prefix_slots;
		read_ok = &prefix_slots[1]
				   .nfs_resop4_u.opchunk_read.CHUNK_READ4res_u
				   .crr_resok4;
		read_ok->crr_chunks.crr_chunks_len = i + 1;
		ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
					     &prefix),
				  predicted);
	}
	ck_assert_uint_eq(predicted, full_size);
	ck_assert_uint_le(full_size, sizeof(encoded));
	xdrmem_create(&xdr, encoded, full_size - 1, XDR_ENCODE);
	ck_assert(!xdr_COMPOUND4res(&xdr, &full));
	xdr_destroy(&xdr);

	xdrmem_create(&xdr, encoded, full_size, XDR_ENCODE);
	ck_assert(xdr_COMPOUND4res(&xdr, &full));
	ck_assert_uint_eq(xdr_getpos(&xdr), predicted);
	xdr_destroy(&xdr);
	{
		nfs_resop4 error_slots[2], empty_slots[2];
		COMPOUND4res error = full, empty = full;
		u_long error_size;

		memcpy(error_slots, slots, sizeof(slots));
		memcpy(empty_slots, slots, sizeof(slots));
		error.status = NFS4ERR_INVAL;
		empty.status = NFS4ERR_INVAL;
		error.resarray.resarray_val = error_slots;
		empty.resarray.resarray_val = empty_slots;
		error_slots[1].nfs_resop4_u.opchunk_read.crr_status =
			NFS4ERR_INVAL;
		empty_slots[1].nfs_resop4_u.opchunk_read.crr_status =
			NFS4ERR_INVAL;
		memset(&empty_slots[1]
				.nfs_resop4_u.opchunk_read.CHUNK_READ4res_u,
		       0,
		       sizeof(empty_slots[1]
				      .nfs_resop4_u.opchunk_read
				      .CHUNK_READ4res_u));
		error_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &error);
		ck_assert_uint_eq(error_size,
				  xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
					     &empty));
		ck_assert_uint_lt(error_size, full_size);
		xdrmem_create(&xdr, encoded, error_size, XDR_ENCODE);
		ck_assert(xdr_COMPOUND4res(&xdr, &error));
		ck_assert_uint_eq(xdr_getpos(&xdr), error_size);
		xdr_destroy(&xdr);
		{
			COMPOUND4res decoded = { 0 };

			xdrmem_create(&xdr, encoded, error_size, XDR_DECODE);
			ck_assert(xdr_COMPOUND4res(&xdr, &decoded));
			ck_assert_int_eq(decoded.status, NFS4ERR_INVAL);
			ck_assert_uint_eq(decoded.resarray.resarray_len, 2);
			ck_assert_int_eq(
				decoded.resarray.resarray_val[1]
					.nfs_resop4_u.opchunk_read.crr_status,
				NFS4ERR_INVAL);
			xdr_destroy(&xdr);
			xdr_free((xdrproc_t)xdr_COMPOUND4res, (char *)&decoded);
		}
	}
}
END_TEST

START_TEST(test_chunk_read_no_store)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	cm_set_op(cm, 0, OP_CHUNK_READ);

	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 0;
	args->cra_count = 1;

	nfs4_op_chunk_read(cm->compound);

	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(res->CHUNK_READ4res_u.crr_resok4.crr_eof, TRUE);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_unbound_stateid_refused)
{
	struct cm_ctx *cm = cm_alloc(1);
	stateid4 unbound;

	cm_set_inode(cm, g_inode);
	memset(&unbound, next_chunk_stateid++, sizeof(unbound));
	unbound.seqid = 1;
	ck_assert_int_eq(trust_stateid_register_fh(
				 &unbound, g_inode->i_sb->sb_id, g_inode->i_ino,
				 cm->nc->nc_client.c_id, cm->nc->nc_client.c_id,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_READ,
				 UINT64_MAX, ""),
			 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = unbound;
	args->cra_offset = 0;
	args->cra_count = 1;

	nfs4_op_chunk_read(cm->compound);
	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_BAD_STATEID);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_cold_open_refuses_corrupt_metadata)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct chunk_store *cs = NULL;
	struct stat st;
	char path[512], payload[CHUNK_SZ] = { 0 };
	int len;

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &cs),
			 -ENOENT);
	ck_assert_ptr_null(cs);
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	len = snprintf(path, sizeof(path), "%s/chunks/%" PRIu64 ".meta",
		       state_dir, g_inode->i_ino);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(path));
	ck_assert_int_eq(truncate(path, 1), 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;
	cs = NULL;
	ck_assert_int_eq(
		chunk_store_load_checked(state_dir, g_inode->i_ino, &cs), -EIO);
	ck_assert_ptr_null(cs);
	ck_assert_ptr_null(chunk_store_get(g_inode, state_dir));
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *read = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	read->cra_stateid = cm->chunk_stateid;
	read->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read.crr_status,
			 NFS4ERR_IO);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	set_write_args(cm, payload, sizeof(payload), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4ERR_DELAY);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_SETATTR);
	uint32_t size_bit = 1U << FATTR4_SIZE;
	char zero_size[8] = { 0 };
	SETATTR4args *setattr = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opsetattr;
	setattr->obj_attributes.attrmask.bitmap4_len = 1;
	setattr->obj_attributes.attrmask.bitmap4_val = &size_bit;
	setattr->obj_attributes.attr_vals.attrlist4_len = sizeof(zero_size);
	setattr->obj_attributes.attr_vals.attrlist4_val = zero_size;
	g_inode->i_size = 7;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opsetattr.status,
			 NFS4ERR_IO);
	ck_assert_int_eq(g_inode->i_size, 7);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_int_eq(stat(path, &st), 0);
	ck_assert_int_eq(st.st_size, 1);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_cold_open_refuses_unknown_version)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct chunk_store *cs;
	struct chunk_store_header header, after;
	struct stat before, final;
	char path[512];
	int fd, len;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	len = snprintf(path, sizeof(path), "%s/chunks/%" PRIu64 ".meta",
		       state_dir, g_inode->i_ino);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(fstat(fd, &before), 0);
	ck_assert_int_eq(before.st_size, (off_t)sizeof(header));
	ck_assert_int_eq(pread(fd, &header, sizeof(header), 0),
			 (ssize_t)sizeof(header));
	ck_assert_uint_eq(header.csh_version, CHUNK_STORE_VERSION);
	/* A future unknown value, not a format-number assignment. */
	header.csh_version = UINT32_MAX;
	ck_assert_int_eq(pwrite(fd, &header, sizeof(header), 0),
			 (ssize_t)sizeof(header));
	ck_assert_int_eq(fsync(fd), 0);
	ck_assert_int_eq(close(fd), 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;
	cs = NULL;
	ck_assert_int_eq(
		chunk_store_load_checked(state_dir, g_inode->i_ino, &cs), -EIO);
	ck_assert_ptr_null(cs);
	ck_assert_ptr_null(chunk_store_get(g_inode, state_dir));
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_int_eq(stat(path, &final), 0);
	ck_assert_int_eq(final.st_size, before.st_size);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &after, sizeof(after), 0),
			 (ssize_t)sizeof(after));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(memcmp(&header, &after, sizeof(header)), 0);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_cold_open_refuses_trailing_metadata)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct chunk_store *cs, *loaded = NULL;
	struct stat before, after;
	char path[512], last;
	int fd, len;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	len = snprintf(path, sizeof(path), "%s/chunks/%" PRIu64 ".meta",
		       state_dir, g_inode->i_ino);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(path));
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 0);
	ck_assert_ptr_nonnull(loaded);
	chunk_store_destroy(loaded);
	loaded = NULL;
	ck_assert_int_eq(stat(path, &before), 0);
	ck_assert_int_eq(before.st_size,
			 (off_t)sizeof(struct chunk_store_header));
	fd = open(path, O_WRONLY | O_APPEND);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "x", 1), 1);
	ck_assert_int_eq(fsync(fd), 0);
	ck_assert_int_eq(close(fd), 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;

	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 -EIO);
	ck_assert_ptr_null(loaded);
	ck_assert_ptr_null(chunk_store_get(g_inode, state_dir));
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_int_eq(after.st_size, before.st_size + 1);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &last, 1, before.st_size), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(last, 'x');
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_cold_open_refuses_invalid_block_record)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct chunk_store *cs;
	struct chunk_store *loaded = NULL;
	struct stat before, after;
	char path[512];
	int len;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_high_water = 1;
	cs->cs_blocks[0].cb_state =
		(enum chunk_state)(CHUNK_STATE_COMMITTED + 1);
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	len = snprintf(path, sizeof(path), "%s/chunks/%" PRIu64 ".meta",
		       state_dir, g_inode->i_ino);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(path));
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 -EIO);
	ck_assert_ptr_null(loaded);

	cs->cs_blocks[0].cb_state = CHUNK_STATE_PENDING;
	cs->cs_chunk_size = CHUNK_SZ;
	cs->cs_blocks[0].cb_chunk_size = CHUNK_SZ;
	cs->cs_blocks[0].cb_checksum_len = CHUNK_VALUE_MAX + 1;
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 -EIO);
	ck_assert_ptr_null(loaded);

	cs->cs_blocks[0].cb_checksum_len = 0;
	cs->cs_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	cs->cs_blocks[0].cb_chunk_size = CHUNK_MAX_PAYLOAD_BYTES;
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 0);
	ck_assert_ptr_nonnull(loaded);
	chunk_store_destroy(loaded);
	loaded = NULL;

	cs->cs_blocks[0].cb_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	ck_assert_int_eq(stat(path, &before), 0);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 -EIO);
	ck_assert_ptr_null(loaded);

	cs->cs_chunk_size = CHUNK_SZ;
	cs->cs_blocks[0].cb_chunk_size = 0;
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 -EIO);
	ck_assert_ptr_null(loaded);

	cs->cs_blocks[0].cb_chunk_size = CHUNK_SZ + 1;
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &loaded),
			 -EIO);
	ck_assert_ptr_null(loaded);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;
	ck_assert_ptr_null(chunk_store_get(g_inode, state_dir));
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_int_eq(after.st_size, before.st_size);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_request_count_maximum)
{
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_READ4args *args;
	CHUNK_READ4res *res;

	cm_set_inode(cm, g_inode);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = CHUNK_MAX_CHUNKS_PER_OP + 1;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = CHUNK_MAX_CHUNKS_PER_OP;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_beyond_high_water_is_empty_eof)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_high_water, 1);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 1;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(res->CHUNK_READ4res_u.crr_resok4.crr_eof, TRUE);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);
	cm_free(cm);
}
END_TEST

/* A short final projection block is one chunk index, then normal EOF. */
START_TEST(test_chunk_read_short_projection_end_is_not_payload_lost)
{
	static char projection[CHUNK_SZ / 2];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	uint32_t crc;

	memset(projection, 0x5a, sizeof(projection));
	crc = (uint32_t)crc32(0L, (const Bytef *)projection,
			      sizeof(projection));
	cm_set_inode(cm, g_inode);
	set_write_args(cm, projection, sizeof(projection), CHUNK_SZ, 0, &crc,
		       1);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_args(cm);
	free_write_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	CHUNK_FINALIZE4args *fargs =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_finalize;
	fargs->cfa_offset = 0;
	fargs->cfa_count = 1;
	fargs->cfa_chunks.cfa_chunks_val = &owner;
	fargs->cfa_chunks.cfa_chunks_len = 1;
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *rargs = &cm->compound->c_args->argarray.argarray_val[0]
					  .nfs_argop4_u.opchunk_read;
	rargs->cra_stateid = cm->chunk_stateid;
	rargs->cra_offset = 0;
	rargs->cra_count = 3;
	nfs4_op_chunk_read(cm->compound);
	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	CHUNK_READ4resok *ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(ok->crr_eof, TRUE);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
	read_chunk4 *chunk = &ok->crr_chunks.crr_chunks_val[0];
	ck_assert_int_eq(chunk->cr_status, NFS4_OK);
	ck_assert_uint_eq(chunk->cr_effective_len, sizeof(projection));
	ck_assert_uint_eq(chunk->cr_chunk.cr_chunk_len, sizeof(projection));
	ck_assert_mem_eq(chunk->cr_chunk.cr_chunk_val, projection,
			 sizeof(projection));
	ck_assert_int_eq(chunk_checksum_read_entry_verify(chunk, CHUNK_SZ), 0);
	ck_assert_int_ne(chunk_checksum_verify(&chunk->cr_checksum,
					       (const uint8_t *)projection,
					       sizeof(projection)),
			 0);
	chunk->cr_guard.cg_gen_id++;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(chunk, CHUNK_SZ),
			 -EBADMSG);
	chunk->cr_guard.cg_gen_id--;
	chunk->cr_chunk.cr_chunk_val[0] ^= 1;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(chunk, CHUNK_SZ),
			 -EBADMSG);
	chunk->cr_chunk.cr_chunk_val[0] ^= 1;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(chunk, CHUNK_SZ), 0);
	free_read_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	rargs = &cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_read;
	rargs->cra_stateid = cm->chunk_stateid;
	rargs->cra_offset = 1;
	rargs->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(ok->crr_eof, TRUE);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 0);
	free_read_res(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_hole_before_eof_is_synthetic_zero)
{
	static char buf[CHUNK_SZ];
	uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 4, &crc, 1);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_args(cm);
	free_write_res(cm);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_high_water, 5);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 1;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	CHUNK_READ4resok *ok = &res->CHUNK_READ4res_u.crr_resok4;

	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(ok->crr_eof, FALSE);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
	read_chunk4 *hole = &ok->crr_chunks.crr_chunks_val[0];
	ck_assert_int_eq(hole->cr_status, NFS4ERR_NOENT);
	ck_assert_uint_eq(hole->cr_effective_len, CHUNK_SZ);
	ck_assert_uint_eq(hole->cr_owner.co_client_id,
			  CHUNK_GUARD_CLIENT_ID_NONE);
	ck_assert_uint_eq(hole->cr_guard.cg_client_id,
			  CHUNK_GUARD_CLIENT_ID_NONE);
	ck_assert_uint_eq(hole->cr_chunk.cr_chunk_len, CHUNK_SZ);
	ck_assert_int_eq(memcmp(hole->cr_chunk.cr_chunk_val, buf, CHUNK_SZ), 0);
	ck_assert_int_eq(chunk_checksum_read_entry_verify(hole, CHUNK_SZ), 0);
	ck_assert_int_ne(chunk_checksum_verify(&hole->cr_checksum,
					       (const uint8_t *)buf, CHUNK_SZ),
			 0);
	hole->cr_guard.cg_gen_id++;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(hole, CHUNK_SZ),
			 -EBADMSG);
	hole->cr_guard.cg_gen_id--;
	hole->cr_chunk.cr_chunk_val[0] = 1;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(hole, CHUNK_SZ),
			 -EBADMSG);
	hole->cr_chunk.cr_chunk_val[0] = 0;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(hole, CHUNK_SZ), 0);
	free_read_res(cm);
	cm_free(cm);
}
END_TEST

/*
 * CHUNK_READ with count=0 must return NFS4_OK with an empty chunk
 * list and crr_eof=TRUE.  It should not require a chunk store.
 */
START_TEST(test_chunk_read_count_zero)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	cm_set_op(cm, 0, OP_CHUNK_READ);

	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 0;
	args->cra_count = 0;

	nfs4_op_chunk_read(cm->compound);

	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(res->CHUNK_READ4res_u.crr_resok4.crr_eof, TRUE);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_empty_reply_preflights_session)
{
	static char prior_data[5] = { 1, 2, 3, 4, 5 };
	struct cm_ctx *cm = cm_alloc(2);
	struct nfs4_session session = { 0 };
	COMPOUND4res single;
	CHUNK_READ4args *args;
	CHUNK_READ4res *res;
	u_long full_size, single_size;
	nfs_resop4 *slots;

	cm_set_inode(cm, g_inode);
	cm_set_op(cm, 0, OP_READ);
	slots = cm->compound->c_res->resarray.resarray_val;
	slots[0].nfs_resop4_u.opread.status = NFS4_OK;
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_len =
		sizeof(prior_data);
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_val =
		prior_data;
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 0;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	full_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	single = *cm->compound->c_res;
	single.resarray.resarray_len = 1;
	single.resarray.resarray_val = &slots[1];
	single_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &single);
	ck_assert_uint_gt(full_size, single_size + 1);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 0;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 0;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  full_size);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_payload_ceiling_selects_hole_prefix)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs;
	CHUNK_READ4args *args;
	CHUNK_READ4res *res;
	CHUNK_READ4resok *ok;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, NULL);
	ck_assert_ptr_nonnull(cs);
	cs->cs_chunk_size = 3 * 1024 * 1024;
	cs->cs_high_water = 2;
	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 2;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
	ck_assert_int_eq(ok->crr_eof, FALSE);
	ck_assert_int_eq(ok->crr_chunks.crr_chunks_val[0].cr_status,
			 NFS4ERR_NOENT);
	ck_assert_uint_eq(
		ok->crr_chunks.crr_chunks_val[0].cr_chunk.cr_chunk_len,
		cs->cs_chunk_size);
	free_read_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 1;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
	ck_assert_int_eq(ok->crr_eof, TRUE);
	free_read_res(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_session_limit_counts_prior_result)
{
	char prior_data[5] = { 1, 2, 3, 4, 5 };
	struct cm_ctx *cm = cm_alloc(2);
	struct nfs4_session session = { 0 };
	struct chunk_store *cs;
	CHUNK_READ4args *args;
	CHUNK_READ4res *res;
	u_long one_size, two_size;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, NULL);
	ck_assert_ptr_nonnull(cs);
	cs->cs_chunk_size = CHUNK_SZ;
	cs->cs_high_water = 2;
	cm_set_op(cm, 0, OP_READ);
	nfs_resop4 *slots = cm->compound->c_res->resarray.resarray_val;

	slots[0].nfs_resop4_u.opread.status = NFS4_OK;
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_len =
		sizeof(prior_data);
	slots[0].nfs_resop4_u.opread.READ4res_u.resok4.data.data_val =
		prior_data;
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	one_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	free_read_res_at(cm, 1);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 2;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	two_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(two_size, one_size);
	free_read_res_at(cm, 1);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 2;
	session.ns_maxresponsesize = one_size + CHUNK_RPC_HEADER_BYTES;
	cm->compound->c_session = &session;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 1);
	ck_assert_int_eq(res->CHUNK_READ4res_u.crr_resok4.crr_eof, FALSE);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  one_size);
	free_read_res_at(cm, 1);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[1]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 1;
	session.ns_maxresponsesize = one_size + CHUNK_RPC_HEADER_BYTES - 1;
	nfs4_op_chunk_read(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_legacy_oversized_hole_refuses_after_prefix)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs;
	CHUNK_READ4args *args;
	CHUNK_READ4res *res;
	CHUNK_READ4resok *ok;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, NULL);
	ck_assert_ptr_nonnull(cs);
	cs->cs_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	cs->cs_high_water = 2;
	cs->cs_blocks[0].cb_state = CHUNK_STATE_COMMITTED;
	cs->cs_blocks[0].cb_flags = CHUNK_BLOCK_ERROR;
	cs->cs_blocks[0].cb_chunk_size = 512;
	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 2;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
	ck_assert_int_eq(ok->crr_eof, FALSE);
	ck_assert_int_eq(ok->crr_chunks.crr_chunks_val[0].cr_status,
			 NFS4ERR_PAYLOAD_NOT_ATOMIC);
	free_read_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 1;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);
	ck_assert_uint_eq(cs->cs_chunk_size, CHUNK_MAX_PAYLOAD_BYTES + 1);
	ck_assert_uint_eq(cs->cs_high_water, 2);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_cold_oversized_hole_preserves_v3_bytes)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct chunk_store *cs;
	CHUNK_READ4args *args;
	CHUNK_READ4res *res;
	struct stat before, after;
	char path[512];
	char *original, *retained;
	int fd, len;

	cm_set_inode(cm, g_inode);
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	cs->cs_high_water = 1;
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	len = snprintf(path, sizeof(path), "%s/chunks/%" PRIu64 ".meta",
		       state_dir, g_inode->i_ino);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	ck_assert_int_gt(before.st_size, 0);
	ck_assert_int_le(before.st_size, 1024 * 1024);
	original = malloc(before.st_size);
	retained = malloc(before.st_size);
	ck_assert_ptr_nonnull(original);
	ck_assert_ptr_nonnull(retained);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, original, before.st_size, 0),
			 (ssize_t)before.st_size);
	ck_assert_int_eq(close(fd), 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;

	cm_set_op(cm, 0, OP_CHUNK_READ);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_nonnull(g_inode->i_chunk_store);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_chunk_size,
			  CHUNK_MAX_PAYLOAD_BYTES + 1);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_int_eq(after.st_size, before.st_size);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, retained, after.st_size, 0),
			 (ssize_t)after.st_size);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_mem_eq(original, retained, before.st_size);
	free(original);
	free(retained);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_count_zero_before_eof)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 0;
	args->cra_count = 0;
	nfs4_op_chunk_read(cm->compound);
	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_int_eq(res->CHUNK_READ4res_u.crr_resok4.crr_eof, FALSE);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);
	cm_free(cm);
}
END_TEST

/*
 * CHUNK_READ on a PENDING block (not yet FINALIZED) must return
 * NFS4ERR_NOENT because PENDING blocks are not visible to readers.
 */
/*
 * The chunk-collision policy requires CHUNK_READ on a PENDING
 * block returns NFS4ERR_DELAY -- "in-flight write, retry shortly"
 * -- not NFS4ERR_NOENT.  Pre-Option-C this returned NOENT, which
 * the client read as 'no data' and aborted the RMW; the new code
 * lets the client retry until the pending writer finalizes.
 *
 * EMPTY blocks (never written) still return NFS4ERR_NOENT below
 * in a separate test if/when needed; the chunk_store distinguishes
 * "block exists, write in flight" from "block never written."
 */
START_TEST(test_chunk_read_pending_returns_delay)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* Write one block -- it ends up PENDING. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	/* Attempt to read the PENDING block using the same context. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);

	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 0;
	args->cra_count = 1;

	nfs4_op_chunk_read(cm->compound);

	CHUNK_READ4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_DELAY);

	cm_free(cm);
}
END_TEST

/*
 * Attribute-90 SETATTR gate.
 *
 * This is the path that was silently dead for a commit: S1.1's
 * metadata-server settle step reaches a real NFSv4.2 data server as
 * an ordinary SETATTR over the control session, and S1b's original
 * guard rejected it unconditionally.  Combined mode could not catch
 * that -- dstore_ops_local sets the inode bit directly and never
 * crosses the wire -- so nothing exercised the wire path at all.
 *
 * These drive nfs4_op_setattr() the way the wire would.
 */
static void set_chunked_attr_args(struct cm_ctx *cm, bool chunked,
				  uint32_t *bits, char *val)
{
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_SETATTR);

	SETATTR4args *a = &cm->compound->c_args->argarray.argarray_val[0]
				   .nfs_argop4_u.opsetattr;

	memset(&a->stateid, 0, sizeof(a->stateid));

	/* Attribute 90: word 2, bit 26. */
	bits[0] = 0;
	bits[1] = 0;
	bits[2] = 1U << 26;
	val[0] = 0;
	val[1] = 0;
	val[2] = 0;
	val[3] = chunked ? 1 : 0;

	a->obj_attributes.attrmask.bitmap4_len = 3;
	a->obj_attributes.attrmask.bitmap4_val = bits;
	a->obj_attributes.attr_vals.attrlist4_len = 4;
	a->obj_attributes.attr_vals.attrlist4_val = val;
}

static nfsstat4 run_setattr(struct cm_ctx *cm)
{
	SETATTR4res *res = &cm->compound->c_res->resarray.resarray_val[0]
				    .nfs_resop4_u.opsetattr;

	nfs4_op_setattr(cm->compound);

	nfsstat4 status = res->status;

	/*
	 * nattr_to_inode() copies the attrmask into res->attrsset on
	 * the success path, allocating it.  Production releases that
	 * through the XDR free path once the compound is encoded;
	 * calling the handler directly means the test owns it.
	 */
	bitmap4_destroy(&res->attrsset);
	memset(&res->attrsset, 0, sizeof(res->attrsset));
	return status;
}

START_TEST(test_attr90_client_setattr_rejected)
{
	struct cm_ctx *cm = cm_alloc(1);
	uint32_t bits[3];
	char val[4];

	cm_set_inode(cm, g_inode);
	/* A plain client: no control-session flag. */
	cm->compound->c_nfs4_client->nc_exchgid_flags = 0;

	set_chunked_attr_args(cm, true, bits, val);
	ck_assert_int_eq(run_setattr(cm), NFS4ERR_INVAL);

	/* And the inode must be untouched -- still unidentified. */
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);

	cm_free(cm);
}
END_TEST

static int attr90_checkpoint_success(struct inode *inode, bool *renamed)
{
	if (renamed)
		*renamed = false;
	inode_sync_to_disk(inode);
	return 0;
}

static atomic_uint attr90_observed_checkpoints;

static int attr90_checkpoint_observe(struct inode *inode, bool *renamed)
{
	atomic_fetch_add_explicit(&attr90_observed_checkpoints, 1,
				  memory_order_relaxed);
	return attr90_checkpoint_success(inode, renamed);
}

static bool attr90_wait_for_drain_waiter(struct inode *inode)
{
	const struct timespec pause = { .tv_nsec = 1000000 };

	for (unsigned i = 0; i < 1000; i++) {
		bool waiting;

		pthread_mutex_lock(&inode->i_class_admission_mutex);
		waiting = inode->i_class_admission_waiters != 0;
		pthread_mutex_unlock(&inode->i_class_admission_mutex);
		if (waiting)
			return true;
		nanosleep(&pause, NULL);
	}
	return false;
}

struct attr90_wire_thread {
	struct cm_ctx *cm;
	nfsstat4 status;
};

static void *attr90_wire_setter_thread(void *arg)
{
	struct attr90_wire_thread *call = arg;

	call->status = run_setattr(call->cm);
	return NULL;
}

START_TEST(test_attr90_wire_checkpoint_drains_admitted_operation)
{
	struct cm_ctx *cm = cm_alloc(1);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	struct attr90_wire_thread call = { .cm = cm };
	pthread_t thread;
	uint32_t bits[3];
	char val[4];

	checked_ops.inode_sync_checked = attr90_checkpoint_observe;
	g_sb->sb_ops = &checked_ops;
	atomic_store_explicit(&attr90_observed_checkpoints, 0,
			      memory_order_relaxed);
	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunked_attr_args(cm, true, bits, val);
	ck_assert(inode_class_admission_acquire(g_inode));
	ck_assert_int_eq(pthread_create(&thread, NULL,
					attr90_wire_setter_thread, &call),
			 0);
	ck_assert(attr90_wait_for_drain_waiter(g_inode));
	ck_assert(!inode_class_admission_acquire(g_inode));
	ck_assert_uint_eq(atomic_load_explicit(&attr90_observed_checkpoints,
					       memory_order_relaxed),
			  0);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);
	inode_class_admission_release(g_inode);
	ck_assert_int_eq(pthread_join(thread, NULL), 0);
	ck_assert_int_eq(call.status, NFS4_OK);
	ck_assert_uint_eq(atomic_load_explicit(&attr90_observed_checkpoints,
					       memory_order_relaxed),
			  1);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_YES);
	ck_assert(inode_class_admission_acquire(g_inode));
	inode_class_admission_release(g_inode);

	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_mds_setattr_on_empty_accepted)
{
	struct cm_ctx *cm = cm_alloc(1);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	SETATTR4res *res;
	uint32_t bits[3];
	char val[4];

	checked_ops.inode_sync_checked = attr90_checkpoint_success;
	g_sb->sb_ops = &checked_ops;
	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;

	/* Empty file: the metadata server may settle the value. */
	set_chunked_attr_args(cm, true, bits, val);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opsetattr;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4_OK);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 3);
	ck_assert_uint_eq(res->attrsset.bitmap4_val[2], bits[2]);
	bitmap4_destroy(&res->attrsset);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_YES);

	/* FALSE is equally settable while empty, and is not the same
	 * state as never having been told. */
	set_chunked_attr_args(cm, false, bits, val);
	ck_assert_int_eq(run_setattr(cm), NFS4_OK);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);

	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_mds_setattr_reply_budget_before_checkpoint)
{
	struct cm_ctx *cm = cm_alloc(1);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	struct nfs4_session session = { 0 };
	COMPOUND4res trial;
	nfs_resop4 slot = { 0 };
	SETATTR4res *res;
	u_long success_size;
	uint32_t bits[3];
	char val[4];

	checked_ops.inode_sync_checked = attr90_checkpoint_success;
	g_sb->sb_ops = &checked_ops;
	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunked_attr_args(cm, true, bits, val);
	trial = *cm->compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = 1;
	trial.resarray.resarray_val = &slot;
	slot.resop = OP_SETATTR;
	slot.nfs_resop4_u.opsetattr.status = NFS4_OK;
	slot.nfs_resop4_u.opsetattr.attrsset =
		cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opsetattr.obj_attributes.attrmask;
	success_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
	ck_assert_uint_gt(success_size, 0);
	cm->rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	session.ns_maxoperations = 1;
	session.ns_maxresponsesize = success_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opsetattr;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 0);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);

	cm_reset_slot(cm, 0);
	set_chunked_attr_args(cm, true, bits, val);
	session.ns_maxresponsesize = success_size + CHUNK_RPC_HEADER_BYTES;
	cm->rt.rt_info.ri_cred.rc_flavor = RPCSEC_GSS;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 0);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);

	cm_reset_slot(cm, 0);
	set_chunked_attr_args(cm, true, bits, val);
	cm->rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4_OK);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 3);
	ck_assert_uint_eq(res->attrsset.bitmap4_val[2], bits[2]);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  success_size);
	bitmap4_destroy(&res->attrsset);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_YES);

	cm->compound->c_session = NULL;
	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

static int attr90_checkpoint_failure(struct inode *inode
				     __attribute__((unused)),
				     bool *renamed __attribute__((unused)))
{
	return -EIO;
}

static unsigned int attr90_unchecked_sync_calls;

static void attr90_unchecked_sync_spy(struct inode *inode
				      __attribute__((unused)))
{
	attr90_unchecked_sync_calls++;
}

static nfsstat4 dispatch_one(struct cm_ctx *cm, nfs_opnum4 opnum);

START_TEST(test_attr90_mds_checkpoint_failure)
{
	struct cm_ctx *cm = cm_alloc(1);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops fail_ops = *saved_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	SETATTR4res *res;
	uint32_t bits[3];
	char val[4];

	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunked_attr_args(cm, true, bits, val);
	fail_ops.inode_sync_checked = attr90_checkpoint_failure;
	g_sb->sb_ops = &fail_ops;
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opsetattr;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4ERR_IO);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 0);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_QUARANTINED);
	ck_assert(!inode_class_admission_acquire(g_inode));
	checked_ops.inode_sync_checked = attr90_checkpoint_success;
	checked_ops.inode_sync = attr90_unchecked_sync_spy;
	g_sb->sb_ops = &checked_ops;
	attr90_unchecked_sync_calls = 0;
	inode_sync_to_disk(g_inode);
	ck_assert_uint_eq(attr90_unchecked_sync_calls, 0);
	ck_assert_int_eq(inode_sync_to_disk_checked(g_inode, NULL), -EIO);
	cm_reset_slot(cm, 0);
	set_chunked_attr_args(cm, false, bits, val);
	ck_assert_int_eq(run_setattr(cm), NFS4ERR_IO);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_QUARANTINED);
	cm_reset_slot(cm, 0);
	ck_assert_int_eq(dispatch_one(cm, OP_ACCESS), NFS4ERR_IO);
	cm_reset_slot(cm, 0);
	ck_assert_int_eq(dispatch_one(cm, OP_CHUNK_READ), NFS4ERR_IO);
	g_sb->sb_ops = saved_ops;
	bitmap4_destroy(&res->attrsset);
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_quarantine_eviction_skips_unchecked_sync)
{
	struct super_block *sb = super_block_alloc(8990, "/attr90_quarantine",
						   REFFS_STORAGE_RAM, NULL);
	const struct reffs_storage_ops *saved_ops;
	struct reffs_storage_ops *spy_ops;
	struct inode *inode, *reopened;
	uint64_t held_ino;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0640;
	held_ino = inode->i_ino;
	atomic_store_explicit(&inode->i_chunk_class_quarantined, true,
			      memory_order_release);
	saved_ops = sb->sb_ops;
	spy_ops = malloc(sizeof(*spy_ops));
	ck_assert_ptr_nonnull(spy_ops);
	*spy_ops = *saved_ops;
	spy_ops->inode_sync = attr90_unchecked_sync_spy;
	sb->sb_ops = spy_ops;
	attr90_unchecked_sync_calls = 0;
	inode_active_put(inode);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 0);
	super_block_evict_inodes(sb, 1);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 0);
	ck_assert_uint_eq(attr90_unchecked_sync_calls, 0);
	reopened = inode_alloc(sb, held_ino);
	ck_assert_ptr_nonnull(reopened);
	ck_assert_int_eq(inode_chunked_state(reopened),
			 INODE_CHUNKED_QUARANTINED);
	inode_active_put(reopened);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 0);
	/* Control: the same eviction path must call the backend for an
	 * ordinary inode, so a missing eviction call cannot pass above. */
	inode = inode_alloc(sb, 2);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0640;
	inode_active_put(inode);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 1);
	super_block_evict_inodes(sb, 1);
	ck_assert_uint_eq(attr90_unchecked_sync_calls, 1);
	sb->sb_ops = saved_ops;
	free(spy_ops);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_attr90_mds_without_checked_sync_keeps_class)
{
	struct cm_ctx *cm = cm_alloc(1);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops unsupported_ops = *saved_ops;
	SETATTR4res *res;
	uint32_t bits[3];
	char val[4];

	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunked_attr_args(cm, true, bits, val);
	unsupported_ops.inode_sync_checked = NULL;
	g_sb->sb_ops = &unsupported_ops;
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opsetattr;
	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4ERR_IO);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 0);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);
	g_sb->sb_ops = saved_ops;
	bitmap4_destroy(&res->attrsset);
	cm_free(cm);
}
END_TEST

static struct network_file_handle attr90_local_fh(void)
{
	return (struct network_file_handle){
		.nfh_vers = FILEHANDLE_VERSION_CURR,
		.nfh_sb = g_sb->sb_id,
		.nfh_ino = g_inode->i_ino,
	};
}

START_TEST(test_attr90_local_setter_empty_and_retained_store)
{
	struct cm_ctx *cm = cm_alloc(0);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	struct network_file_handle fh = attr90_local_fh();
	struct dstore ds = { 0 };
	struct chunk_store *cs;
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct timespec settled_ctime;
	uint64_t changeid = atomic_load_explicit(&g_inode->i_changeid,
						 memory_order_relaxed);

	checked_ops.inode_sync_checked = attr90_checkpoint_success;
	g_sb->sb_ops = &checked_ops;
	ck_assert_int_lt(snprintf(ds.ds_state_dir, sizeof(ds.ds_state_dir),
				  "%s", state_dir),
			 (int)sizeof(ds.ds_state_dir));
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 0);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_YES);
	ck_assert_uint_eq(atomic_load_explicit(&g_inode->i_changeid,
					       memory_order_relaxed),
			  changeid + 1);
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), false, NULL),
			 0);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);
	ck_assert_uint_eq(atomic_load_explicit(&g_inode->i_changeid,
					       memory_order_relaxed),
			  changeid + 2);
	settled_ctime = g_inode->i_ctime;

	g_inode->i_size = 1;
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EINVAL);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);
	ck_assert_uint_eq(atomic_load_explicit(&g_inode->i_changeid,
					       memory_order_relaxed),
			  changeid + 2);
	ck_assert_int_eq(g_inode->i_ctime.tv_sec, settled_ctime.tv_sec);
	ck_assert_int_eq(g_inode->i_ctime.tv_nsec, settled_ctime.tv_nsec);
	g_inode->i_size = 0;

	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EINVAL);
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EINVAL);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);
	ck_assert_uint_eq(atomic_load_explicit(&g_inode->i_changeid,
					       memory_order_relaxed),
			  changeid + 2);
	ck_assert_int_eq(g_inode->i_ctime.tv_sec, settled_ctime.tv_sec);
	ck_assert_int_eq(g_inode->i_ctime.tv_nsec, settled_ctime.tv_nsec);
	ck_assert(inode_class_admission_acquire(g_inode));
	inode_class_admission_release(g_inode);
	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

struct attr90_local_thread {
	struct dstore *ds;
	struct network_file_handle *fh;
	int ret;
};

static void *attr90_local_setter_thread(void *arg)
{
	struct attr90_local_thread *call = arg;

	call->ret = dstore_ops_local.set_chunked(call->ds,
						 (const uint8_t *)call->fh,
						 sizeof(*call->fh), true, NULL);
	return NULL;
}

START_TEST(test_attr90_local_checkpoint_drains_admitted_operation)
{
	struct cm_ctx *cm = cm_alloc(0);
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	struct network_file_handle fh = attr90_local_fh();
	struct dstore ds = { 0 };
	struct attr90_local_thread call = { .ds = &ds, .fh = &fh };
	pthread_t thread;

	checked_ops.inode_sync_checked = attr90_checkpoint_observe;
	g_sb->sb_ops = &checked_ops;
	atomic_store_explicit(&attr90_observed_checkpoints, 0,
			      memory_order_relaxed);
	ck_assert_int_lt(snprintf(ds.ds_state_dir, sizeof(ds.ds_state_dir),
				  "%s",
				  cm->compound->c_server_state->ss_state_dir),
			 (int)sizeof(ds.ds_state_dir));
	ck_assert(inode_class_admission_acquire(g_inode));
	ck_assert_int_eq(pthread_create(&thread, NULL,
					attr90_local_setter_thread, &call),
			 0);
	ck_assert(attr90_wait_for_drain_waiter(g_inode));
	ck_assert(!inode_class_admission_acquire(g_inode));
	ck_assert_uint_eq(atomic_load_explicit(&attr90_observed_checkpoints,
					       memory_order_relaxed),
			  0);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);
	inode_class_admission_release(g_inode);
	ck_assert_int_eq(pthread_join(thread, NULL), 0);
	ck_assert_int_eq(call.ret, 0);
	ck_assert_uint_eq(atomic_load_explicit(&attr90_observed_checkpoints,
					       memory_order_relaxed),
			  1);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_YES);
	ck_assert(inode_class_admission_acquire(g_inode));
	inode_class_admission_release(g_inode);

	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_local_setter_checkpoint_failure)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct network_file_handle fh = attr90_local_fh();
	struct dstore ds = { 0 };
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops checked_ops = *saved_ops;
	struct reffs_storage_ops fail_ops = *saved_ops;

	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EIO);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);
	ck_assert_int_lt(snprintf(ds.ds_state_dir, sizeof(ds.ds_state_dir),
				  "%s",
				  cm->compound->c_server_state->ss_state_dir),
			 (int)sizeof(ds.ds_state_dir));
	checked_ops.inode_sync_checked = attr90_checkpoint_success;
	fail_ops.inode_sync_checked = attr90_checkpoint_failure;
	g_sb->sb_ops = &fail_ops;
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EIO);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_QUARANTINED);
	ck_assert(!inode_class_admission_acquire(g_inode));
	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(dispatch_one(cm, OP_ACCESS), NFS4ERR_IO);
	cm_reset_slot(cm, 0);
	ck_assert_int_eq(dispatch_one(cm, OP_CHUNK_READ), NFS4ERR_IO);
	g_sb->sb_ops = &checked_ops;
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EIO);
	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_local_without_checked_sync_keeps_class)
{
	struct cm_ctx *cm = cm_alloc(0);
	struct network_file_handle fh = attr90_local_fh();
	struct dstore ds = { 0 };
	const struct reffs_storage_ops *saved_ops = g_sb->sb_ops;
	struct reffs_storage_ops unsupported_ops = *saved_ops;

	ck_assert_int_lt(snprintf(ds.ds_state_dir, sizeof(ds.ds_state_dir),
				  "%s",
				  cm->compound->c_server_state->ss_state_dir),
			 (int)sizeof(ds.ds_state_dir));
	unsupported_ops.inode_sync_checked = NULL;
	g_sb->sb_ops = &unsupported_ops;
	ck_assert_int_eq(dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						      sizeof(fh), true, NULL),
			 -EOPNOTSUPP);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);
	ck_assert(inode_class_admission_acquire(g_inode));
	inode_class_admission_release(g_inode);
	g_sb->sb_ops = saved_ops;
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_mds_setattr_on_nonempty_rejected)
{
	static char buf[CHUNK_SZ];
	uint32_t good_crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	struct cm_ctx *cm = cm_alloc(1);
	uint32_t bits[3];
	char val[4];

	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;

	/* Give the file content: a chunk store is one of the two
	 * signals reffs treats as "not empty". */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &good_crc, 1);
	nfs4_op_chunk_write(cm->compound);
	free_write_args(cm);
	free_write_res(cm);
	ck_assert_ptr_nonnull(g_inode->i_chunk_store);

	/*
	 * Even the metadata server may not change the value now: the
	 * attribute describes the format the content is already in.
	 */
	set_chunked_attr_args(cm, true, bits, val);
	ck_assert_int_eq(run_setattr(cm), NFS4ERR_INVAL);

	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_mds_setattr_refuses_cold_chunk_store)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct chunk_store *cs;
	uint32_t bits[3];
	char val[4];

	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_dirty = true;
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	chunk_store_destroy(cs);
	g_inode->i_chunk_store = NULL;
	ck_assert_int_eq(g_inode->i_size, 0);

	set_chunked_attr_args(cm, true, bits, val);
	ck_assert_int_eq(run_setattr(cm), NFS4ERR_INVAL);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_mds_mixed_setattr_refused_without_change)
{
	struct cm_ctx *cm = cm_alloc(1);
	uint32_t bits[3];
	char val[8];
	mode_t before;
	uint32_t mode;
	SETATTR4res *res;

	cm_set_inode(cm, g_inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	before = g_inode->i_mode;
	set_chunked_attr_args(cm, true, bits, val);
	bits[1] |= 1U << (FATTR4_MODE - 32);
	memmove(val + 4, val, 4);
	mode = htonl(0600);
	memcpy(val, &mode, sizeof(mode));
	SETATTR4args *args = &cm->compound->c_args->argarray.argarray_val[0]
				      .nfs_argop4_u.opsetattr;
	args->obj_attributes.attr_vals.attrlist4_len = sizeof(val);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opsetattr;

	nfs4_op_setattr(cm->compound);
	ck_assert_int_eq(res->status, NFS4ERR_INVAL);
	ck_assert_uint_eq(res->attrsset.bitmap4_len, 0);
	ck_assert_int_eq(g_inode->i_mode, before);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);

	bitmap4_destroy(&res->attrsset);
	cm_free(cm);
}
END_TEST

START_TEST(test_attr90_createattrs_refused_before_other_attrs)
{
	struct cm_ctx *cm = cm_alloc(1);
	uint32_t bits[3];
	char val[8];
	uint32_t mode = htonl(0600);
	mode_t before;
	bitmap4 attrsset = { 0 };
	SETATTR4args *args;

	cm_set_inode(cm, g_inode);
	before = g_inode->i_mode;
	set_chunked_attr_args(cm, true, bits, val);
	bits[1] |= 1U << (FATTR4_MODE - 32);
	memmove(val + 4, val, 4);
	memcpy(val, &mode, sizeof(mode));
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opsetattr;
	args->obj_attributes.attr_vals.attrlist4_len = sizeof(val);

	ck_assert_int_eq(nfs4_apply_createattrs(&args->obj_attributes, g_inode,
						&attrsset, &cm->compound->c_ap),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(attrsset.bitmap4_len, 0);
	ck_assert_int_eq(g_inode->i_mode, before);
	ck_assert_int_eq(inode_chunked_state(g_inode),
			 INODE_CHUNKED_UNIDENTIFIED);

	bitmap4_destroy(&attrsset);
	cm_free(cm);
}
END_TEST

/*
 * S1.5(B): CHUNK operations against an identified non-chunked file.
 *
 * draft-haynes-nfsv4-flexfiles-v2 sec-ops-client makes this a MUST
 * reject with NFS4ERR_NOTSUPP.  The three states are covered
 * separately because the interesting failure is not "does the reject
 * fire" but "does it fire on the wrong state" -- treating
 * UNIDENTIFIED as FALSE would return NFS4ERR_NOTSUPP for every CHUNK
 * operation in combined mode, which is the configuration
 * scripts/test_mirror_local.sh and the v2 benchmark variants run on.
 */

/* Drive the inode to a given identification state. */
static void mark_chunked(struct inode *inode, enum inode_chunked_state st)
{
	switch (st) {
	case INODE_CHUNKED_UNIDENTIFIED:
		inode->i_attr_flags &= ~(uint64_t)(INODE_CHUNKED_ATTR_PRESENT |
						   INODE_IS_CHUNKED_DATA_FILE);
		break;
	case INODE_CHUNKED_NO:
		inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT;
		inode->i_attr_flags &= ~(uint64_t)INODE_IS_CHUNKED_DATA_FILE;
		break;
	case INODE_CHUNKED_YES:
		inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT |
				       INODE_IS_CHUNKED_DATA_FILE;
		break;
	case INODE_CHUNKED_QUARANTINED:
		atomic_store_explicit(&inode->i_chunk_class_quarantined, true,
				      memory_order_release);
		break;
	}
	ck_assert_int_eq(inode_chunked_state(inode), st);
}

/* One CHUNK_WRITE of a single valid chunk; returns the wire status. */
static nfsstat4 run_chunk_write(struct cm_ctx *cm, char *buf)
{
	uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	nfsstat4 st;

	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &crc, 1);
	nfs4_op_chunk_write(cm->compound);
	st = cm->compound->c_res->resarray.resarray_val[0]
		     .nfs_resop4_u.opchunk_write.cwr_status;
	free_write_args(cm);
	free_write_res(cm);
	return st;
}

/* FINALIZE block 0 for one owner; returns the wire status. */
static nfsstat4 run_chunk_finalize(struct cm_ctx *cm, chunk_owner4 *owner)
{
	nfsstat4 st;

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	st = cm->compound->c_res->resarray.resarray_val[0]
		     .nfs_resop4_u.opchunk_finalize.cfr_status;
	free_finalize_res(cm);
	return st;
}

/* One CHUNK_READ of block 0; returns the wire status. */
static nfsstat4 run_chunk_read(struct cm_ctx *cm)
{
	nfsstat4 st;

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	st = cm->compound->c_res->resarray.resarray_val[0]
		     .nfs_resop4_u.opchunk_read.crr_status;
	free_read_res(cm);
	return st;
}

START_TEST(test_chunk_ops_rejected_on_non_chunked)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_NO);

	ck_assert_int_eq(run_chunk_write(cm, buf), NFS4ERR_NOTSUPP);
	ck_assert_int_eq(run_chunk_read(cm), NFS4ERR_NOTSUPP);

	/* The reject must happen before any chunk state is created. */
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_write_rechecks_class_before_store)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	atomic_store(&cm->compound->c_server_state
			      ->ss_test_chunk_class_set_no_after_snapshot,
		     1);
	ck_assert_int_eq(run_chunk_write(cm, buf), NFS4ERR_NOTSUPP);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_rechecks_class_before_store)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	atomic_store(&cm->compound->c_server_state
			      ->ss_test_chunk_class_set_no_after_snapshot,
		     1);
	ck_assert_int_eq(run_chunk_read(cm), NFS4ERR_NOTSUPP);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_finalize_rechecks_class_before_store)
{
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	atomic_store(&cm->compound->c_server_state
			      ->ss_test_chunk_class_set_no_after_snapshot,
		     1);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4ERR_NOTSUPP);
	ck_assert_int_eq(inode_chunked_state(g_inode), INODE_CHUNKED_NO);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_ops_allowed_when_unidentified)
{
	static char buf[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_UNIDENTIFIED);

	/*
	 * This is the combined-mode case: dstore_ops_local never sets
	 * attribute 90, so every file the mirror test touches is
	 * unidentified.  Enforcement keyed on the value bit alone would
	 * turn this red and take the mirror test with it.
	 *
	 * The read is after a FINALIZE because a PENDING block answers
	 * NFS4ERR_DELAY, which would mask the reject this test is
	 * looking for.
	 */
	ck_assert_int_eq(run_chunk_write(cm, buf), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	ck_assert_int_eq(run_chunk_read(cm), NFS4_OK);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_ops_allowed_when_chunked)
{
	static char buf[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);

	ck_assert_int_eq(run_chunk_write(cm, buf), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	ck_assert_int_eq(run_chunk_read(cm), NFS4_OK);

	cm_free(cm);
}
END_TEST

/*
 * The lifecycle ops carry the gate in their own prologues rather than
 * through chunk_write_validate_payload, so they are checked
 * separately -- a gate added to the write path alone would leave
 * FINALIZE, COMMIT and ROLLBACK reachable on a non-chunked file.
 */
START_TEST(test_chunk_lifecycle_ops_rejected_on_non_chunked)
{
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_NO);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = &owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4ERR_NOTSUPP);
	free_finalize_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		a->cca_offset = 0;
		a->cca_count = 1;
		a->cca_chunks.cca_chunks_val = &owner;
		a->cca_chunks.cca_chunks_len = 1;
	}
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4ERR_NOTSUPP);
	free_commit_res(cm);

	cm_free(cm);
}
END_TEST

/*
 * S7: cover the R7c behavioral change.
 *
 * R7c turned read_chunk4's cr_locked from an always-empty array
 * into a populated scalar, and cr_guard into a dual-write of the
 * per-block guard.  Nothing exercised either.  The existing tests
 * only read unlocked blocks, where the calloc'd zero happens to be
 * the right answer -- so a regression that stopped populating
 * cr_locked entirely would still have passed the whole suite.
 */
START_TEST(test_chunk_read_locked_flag_reported)
{
	static char buf[CHUNK_SZ];
	uint32_t good_crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &good_crc, 1);
	nfs4_op_chunk_write(cm->compound);
	free_write_args(cm);
	free_write_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = &owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	free_finalize_res(cm);

	/* Unlocked block: cr_locked must report no state flags. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);

		CHUNK_READ4resok *resok = &res->CHUNK_READ4res_u.crr_resok4;

		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_len, 1);
		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_val[0].cr_locked,
				  0);
	}
	free_read_res(cm);

	/*
	 * Now set the in-memory lock bit and re-read.  This is the
	 * assertion that would have caught a regression: it fails if
	 * cr_locked is left at its calloc'd zero.
	 */
	{
		struct chunk_block *blk =
			chunk_store_lookup(g_inode->i_chunk_store, 0);

		ck_assert_ptr_nonnull(blk);
		blk->cb_flags |= CHUNK_BLOCK_LOCKED;
	}

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);

		CHUNK_READ4resok *resok = &res->CHUNK_READ4res_u.crr_resok4;

		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_len, 1);
		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_val[0].cr_locked,
				  CHUNK_STATE_FLAGS_LOCKED);
		/* cr_status is per-chunk and scalar since R7c. */
		ck_assert_int_eq(resok->crr_chunks.crr_chunks_val[0].cr_status,
				 NFS4_OK);
	}
	free_read_res(cm);

	cm_free(cm);
}
END_TEST

/*
 * cr_owner and cr_guard answer different questions and no longer
 * share a generation.  cr_owner is the {cohort, client, chunk}
 * triple the writer supplied; cr_guard is the server's own CAS
 * state, whose cg_gen_id the server assigns (0 on a first write)
 * and no client can choose.  Assert the split so a change that
 * re-merges them has to face this test.
 */
START_TEST(test_chunk_read_owner_and_guard_are_distinct)
{
	static char buf[CHUNK_SZ];
	uint32_t good_crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &good_crc, 1);
	nfs4_op_chunk_write(cm->compound);
	free_write_args(cm);
	free_write_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = &owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	free_finalize_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);

		read_chunk4 *rc = &res->CHUNK_READ4res_u.crr_resok4.crr_chunks
					   .crr_chunks_val[0];

		/*
		 * First write to a virgin offset -- the fixture is
		 * per-test -- so the server-assigned generation is 0.
		 */
		ck_assert_uint_eq(rc->cr_guard.cg_gen_id, 0);
		/* The owner triple is echoed back as the writer sent it. */
		ck_assert_uint_eq(rc->cr_owner.co_client_id, 0xBEEF);
		ck_assert_uint_eq(rc->cr_owner.co_id, 99);
		/*
		 * cg_client_id is the last writer's id, which for a
		 * single-writer block coincides with the owner's.
		 */
		ck_assert_uint_eq(rc->cr_guard.cg_client_id, 0xBEEF);
	}
	free_read_res(cm);

	cm_free(cm);
}
END_TEST

/*
 * Helpers for the generation-semantics tests below.  Each drives one
 * step of the WRITE -> FINALIZE -> READ cycle on block 0 so the tests
 * read as the sequence of wire ops they are.
 */
static void gen_write(struct cm_ctx *cm, char *buf, uint32_t crc,
		      const chunk_guard4 *guard, nfsstat4 want)
{
	cm_reset_slot(cm, 0);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &crc, 1);
	{
		CHUNK_WRITE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_write;
		if (guard) {
			a->cwa_guard.cwg_check = TRUE;
			a->cwa_guard.write_chunk_guard4_u.cwg_guard = *guard;
		} else {
			a->cwa_guard.cwg_check = FALSE;
		}
	}
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_uint_eq(res->cwr_status, want);
	}
	free_write_args(cm);
	free_write_res(cm);
}

static void gen_finalize(struct cm_ctx *cm, chunk_owner4 *owner)
{
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	free_finalize_res(cm);
}

/* Returns the server's current guard for block 0. */
static chunk_guard4 gen_read_guard(struct cm_ctx *cm)
{
	chunk_guard4 g = { 0 };

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);
		g = res->CHUNK_READ4res_u.crr_resok4.crr_chunks
			    .crr_chunks_val[0]
			    .cr_guard;
	}
	free_read_res(cm);
	return g;
}

/*
 * The generation is the data server's to assign.  A first write to a
 * never-written block starts at 0 no matter what the writer says, and
 * each accepted write advances it by one.  This is what makes the
 * cwa_guard CAS a real check: while the client minted the generation
 * and the server stored it verbatim, the client supplied both sides
 * of the server's comparison and the guard could not fail.
 */
START_TEST(test_chunk_write_gen_id_server_assigned_and_increments)
{
	static char buf[CHUNK_SZ];
	uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* First write to a virgin block -- server assigns generation 0. */
	gen_write(cm, buf, crc, NULL, NFS4_OK);
	gen_finalize(cm, &owner);

	chunk_guard4 g0 = gen_read_guard(cm);

	ck_assert_uint_eq(g0.cg_gen_id, 0);

	/* Re-present exactly what we read: the CAS passes, gen advances. */
	gen_write(cm, buf, crc, &g0, NFS4_OK);
	gen_finalize(cm, &owner);

	chunk_guard4 g1 = gen_read_guard(cm);

	ck_assert_uint_eq(g1.cg_gen_id, 1);

	cm_free(cm);
}
END_TEST

/*
 * A writer that acts on a generation someone else has already
 * superseded must be told to back off.  This is the case the PENDING
 * gate cannot catch -- the earlier writer finished its whole
 * PENDING -> FINALIZED cycle, so the block looks clean.
 */
START_TEST(test_chunk_write_stale_guard_rejected)
{
	static char buf[CHUNK_SZ];
	uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	gen_write(cm, buf, crc, NULL, NFS4_OK);
	gen_finalize(cm, &owner);

	/* Our reader captures the guard here, at generation 0. */
	chunk_guard4 stale = gen_read_guard(cm);

	/* Another writer lands and completes, advancing the block. */
	gen_write(cm, buf, crc, &stale, NFS4_OK);
	gen_finalize(cm, &owner);

	/* Our write, still holding the generation-0 guard, is refused. */
	gen_write(cm, buf, crc, &stale, NFS4ERR_DELAY);

	cm_free(cm);
}
END_TEST

/* A checksum mismatch keeps the stored checksum but exposes no payload. */
START_TEST(test_chunk_read_bit_rot_preserves_stored_checksum)
{
	static char buf[CHUNK_SZ]; /* zero-filled */
	uint32_t good_crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* WRITE with correct CRC over zero payload. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, &good_crc, 1);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_args(cm);
	free_write_res(cm);

	/* FINALIZE so the block is visible to READ. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = &owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);

	/*
	 * Simulate bit rot by mutating stored cb_checksum_value so it
	 * diverges from the actual disk bytes.  From the CHUNK_READ
	 * handler's perspective this is indistinguishable from the
	 * disk bytes rotting under a still-correct stored checksum:
	 * both scenarios yield stored != disk-computed.  The read result
	 * retains the stored checksum but does not expose damaged bytes.
	 */
	struct chunk_block *blk = chunk_store_lookup(g_inode->i_chunk_store, 0);

	ck_assert_ptr_nonnull(blk);
	ck_assert_uint_eq(blk->cb_checksum_algorithm, CHECKSUM_ALG_CRC32);
	ck_assert_uint_eq(blk->cb_checksum_len, 4);
	uint8_t rotted[4] = { 0xDE, 0xAD, 0xBE, 0xEF };

	memcpy(blk->cb_checksum_value, rotted, 4);

	/* READ and verify per-chunk refusal, empty bytes and checksum. */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);

		CHUNK_READ4resok *resok = &res->CHUNK_READ4res_u.crr_resok4;

		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_len, 1);
		ck_assert_int_eq(resok->crr_chunks.crr_chunks_val[0].cr_status,
				 NFS4ERR_PAYLOAD_NOT_ATOMIC);
		ck_assert_uint_eq(
			resok->crr_chunks.crr_chunks_val[0].cr_effective_len,
			0);
		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_val[0]
					  .cr_chunk.cr_chunk_len,
				  0);
		ck_assert_ptr_null(resok->crr_chunks.crr_chunks_val[0]
					   .cr_chunk.cr_chunk_val);
		checksum4 *cs =
			&resok->crr_chunks.crr_chunks_val[0].cr_checksum;
		ck_assert_uint_eq(cs->cs_algorithm, CHECKSUM_ALG_CRC32);
		ck_assert_uint_eq(cs->cs_value.cs_value_len, 4);
		/*
		 * cs_value MUST be the preserved (rotted) stored value.
		 * A regression to the old repack-with-disk-CRC path
		 * would show good_crc big-endian bytes here instead.
		 */
		ck_assert_int_eq(memcmp(cs->cs_value.cs_value_val, rotted, 4),
				 0);
		/* Sanity: it must NOT equal the disk-derived good_crc. */
		uint8_t disk_be[4] = { (uint8_t)(good_crc >> 24),
				       (uint8_t)(good_crc >> 16),
				       (uint8_t)(good_crc >> 8),
				       (uint8_t)good_crc };
		ck_assert_int_ne(memcmp(cs->cs_value.cs_value_val, disk_be, 4),
				 0);
	}
	free_read_res(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_short_backend_payload_returns_io)
{
	static char buf[CHUNK_SZ];
	uint32_t crc = (uint32_t)crc32(0L, (const Bytef *)buf, CHUNK_SZ);
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_READ4res *res;

	cm_set_inode(cm, g_inode);
	gen_write(cm, buf, crc, NULL, NFS4_OK);
	gen_finalize(cm, &owner);
	ck_assert_ptr_nonnull(g_inode->i_db);
	ck_assert_int_eq(data_block_resize(g_inode->i_db, CHUNK_SZ / 2),
			 CHUNK_SZ / 2);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	CHUNK_READ4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					 .nfs_argop4_u.opchunk_read;
	args->cra_stateid = cm->chunk_stateid;
	args->cra_offset = 0;
	args->cra_count = 1;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ck_assert_int_eq(res->crr_status, NFS4ERR_IO);
	ck_assert_uint_eq(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 0);
	ck_assert_ptr_null(
		res->CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_val);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_read_payload_alloc_failure_keeps_prefix_and_cleanup)
{
	static char payload[2 * CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);
	struct server_state *ss = cm->compound->c_server_state;
	chunk_owner4 owners[2];
	CHUNK_FINALIZE4args *finalize;
	CHUNK_READ4args *read;
	CHUNK_READ4res *res;
	CHUNK_READ4resok *ok;

	memset(payload, 0x5a, sizeof(payload));
	cm_set_inode(cm, g_inode);
	set_write_args(cm, payload, sizeof(payload), CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	CHUNK_WRITE4res *write = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(write->cwr_status, NFS4_OK);
	ck_assert_uint_eq(
		write->CHUNK_WRITE4res_u.cwr_resok4.cwr_owners.cwr_owners_len,
		2);
	memcpy(owners,
	       write->CHUNK_WRITE4res_u.cwr_resok4.cwr_owners.cwr_owners_val,
	       sizeof(owners));
	free_write_args(cm);
	free_write_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	finalize = &cm->compound->c_args->argarray.argarray_val[0]
			    .nfs_argop4_u.opchunk_finalize;
	finalize->cfa_offset = 0;
	finalize->cfa_count = 2;
	finalize->cfa_chunks.cfa_chunks_len = 2;
	finalize->cfa_chunks.cfa_chunks_val = owners;
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	read = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	read->cra_stateid = cm->chunk_stateid;
	read->cra_count = 2;
	atomic_store(&ss->ss_test_chunk_read_alloc_fail_after, 1);
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4ERR_DELAY);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 0);
	ck_assert_ptr_null(ok->crr_chunks.crr_chunks_val);
	ck_assert_uint_eq(atomic_load(&ss->ss_test_chunk_read_alloc_fail_after),
			  0);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	read = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	read->cra_stateid = cm->chunk_stateid;
	read->cra_count = 2;
	atomic_store(&ss->ss_test_chunk_read_alloc_fail_after, 2);
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
	ck_assert(!ok->crr_eof);
	ck_assert_mem_eq(ok->crr_chunks.crr_chunks_val[0].cr_chunk.cr_chunk_val,
			 payload, CHUNK_SZ);
	ck_assert_uint_eq(atomic_load(&ss->ss_test_chunk_read_alloc_fail_after),
			  0);
	free_read_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	read = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_read;
	read->cra_stateid = cm->chunk_stateid;
	read->cra_count = 2;
	nfs4_op_chunk_read(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_read;
	ok = &res->CHUNK_READ4res_u.crr_resok4;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 2);
	ck_assert(ok->crr_eof);
	ck_assert_mem_eq(ok->crr_chunks.crr_chunks_val[0].cr_chunk.cr_chunk_val,
			 payload, CHUNK_SZ);
	ck_assert_mem_eq(ok->crr_chunks.crr_chunks_val[1].cr_chunk.cr_chunk_val,
			 payload + CHUNK_SZ, CHUNK_SZ);
	free_read_res(cm);
	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group F: Full state machine roundtrip                               */
/* ------------------------------------------------------------------ */

/*
 * Complete cycle: WRITE -> FINALIZE -> COMMIT -> READ.
 *
 * Verifies that:
 *   - After WRITE:    block is PENDING
 *   - After FINALIZE: block is FINALIZED, read returns data
 *   - After COMMIT:   block is COMMITTED, read still returns data
 *   - Read data matches the written payload
 */
START_TEST(test_chunk_full_cycle)
{
	/* Use a recognisable non-zero payload to verify data integrity. */
	static char wbuf[CHUNK_SZ];

	memset(wbuf, 0xAB, sizeof(wbuf));
	/*
	 * cg_client_id must be a non-reserved value
	 * (CHUNK_GUARD_CLIENT_ID_NONE = 0 and CHUNK_GUARD_CLIENT_ID_MDS
	 * = 0xFFFFFFFF are rejected with NFS4ERR_INVAL per
	 * draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none).  0xBEEF
	 * matches the value set_write_args() uses on the writer side so
	 * owner-id lookups across WRITE / FINALIZE / COMMIT line up.
	 */
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };

	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* -- WRITE -- */
	set_write_args(cm, wbuf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write.cwr_status,
			 NFS4_OK);
	free_write_res(cm);

	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_PENDING);

	/* -- FINALIZE -- */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_FINALIZE);
	{
		CHUNK_FINALIZE4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_finalize;
		a->cfa_offset = 0;
		a->cfa_count = 1;
		a->cfa_chunks.cfa_chunks_val = &owner;
		a->cfa_chunks.cfa_chunks_len = 1;
	}
	nfs4_op_chunk_finalize(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_finalize.cfr_status,
			 NFS4_OK);
	free_finalize_res(cm);

	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_FINALIZED);

	/* -- READ after FINALIZE -- */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);

		CHUNK_READ4resok *resok = &res->CHUNK_READ4res_u.crr_resok4;

		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_len, 1);
		ck_assert_uint_eq(
			resok->crr_chunks.crr_chunks_val[0].cr_effective_len,
			CHUNK_SZ);
		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_val[0]
					  .cr_chunk.cr_chunk_len,
				  CHUNK_SZ);

		/* Data must match what was written. */
		ck_assert_int_eq(memcmp(resok->crr_chunks.crr_chunks_val[0]
						.cr_chunk.cr_chunk_val,
					wbuf, CHUNK_SZ),
				 0);
	}
	free_read_res(cm);

	/* -- COMMIT -- */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		a->cca_offset = 0;
		a->cca_count = 1;
		a->cca_chunks.cca_chunks_val = &owner;
		a->cca_chunks.cca_chunks_len = 1;
	}
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	free_commit_res(cm);

	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_COMMITTED);

	/* -- READ after COMMIT -- data still accessible -- */
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		ck_assert_int_eq(res->crr_status, NFS4_OK);

		CHUNK_READ4resok *resok = &res->CHUNK_READ4res_u.crr_resok4;

		ck_assert_uint_eq(resok->crr_chunks.crr_chunks_len, 1);
		ck_assert_int_eq(memcmp(resok->crr_chunks.crr_chunks_val[0]
						.cr_chunk.cr_chunk_val,
					wbuf, CHUNK_SZ),
				 0);
	}
	free_read_res(cm);

	cm_free(cm);
}
END_TEST

/* A fresh inode view must recover lifecycle metadata before CHUNK_READ. */
START_TEST(test_chunk_read_loads_persisted_store_after_restart)
{
	static char wbuf[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);

	memset(wbuf, 0x5A, sizeof(wbuf));
	cm_set_inode(cm, g_inode);
	ck_assert_ptr_nonnull(cm->compound->c_server_state->ss_state_dir);

	ck_assert_int_eq(run_chunk_write(cm, wbuf), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		a->cca_offset = 0;
		a->cca_count = 1;
		a->cca_chunks.cca_chunks_val = &owner;
		a->cca_chunks.cca_chunks_len = 1;
	}
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	free_commit_res(cm);

	/* Exercise the reserved CHUNK_LOCK metadata fields on disk. */
	pthread_mutex_lock(&g_inode->i_attr_mutex);
	struct chunk_block *lockblk =
		chunk_store_lookup(g_inode->i_chunk_store, 0);
	lockblk->cb_flags |= CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW;
	lockblk->cb_lock_cohort_id = 0x1234;
	lockblk->cb_lock_client_id = 0xBEEF;
	lockblk->cb_lock_owner_id = 99;
	lockblk->cb_lock_offset = 0;
	lockblk->cb_lock_count = 1;
	lockblk->cb_lock_flags = 0x1;
	memset(lockblk->cb_lock_stateid, 0xA5,
	       sizeof(lockblk->cb_lock_stateid));
	memset(lockblk->cb_lock_escrow_id, 0x5A,
	       sizeof(lockblk->cb_lock_escrow_id));
	g_inode->i_chunk_store->cs_dirty = true;
	ck_assert_int_eq(
		chunk_store_persist(g_inode->i_chunk_store,
				    cm->compound->c_server_state->ss_state_dir,
				    g_inode->i_ino),
		0);
	pthread_mutex_unlock(&g_inode->i_attr_mutex);

	/* Drop the in-memory index to model a server restart. */
	pthread_mutex_lock(&g_inode->i_attr_mutex);
	struct chunk_store *old = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);
	pthread_mutex_unlock(&g_inode->i_attr_mutex);

	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_int_eq(run_chunk_read(cm), NFS4_OK);
	ck_assert_ptr_nonnull(g_inode->i_chunk_store);
	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_COMMITTED);
	lockblk = chunk_store_lookup(g_inode->i_chunk_store, 0);
	ck_assert_uint_eq(lockblk->cb_flags & CHUNK_BLOCK_LOCKED,
			  CHUNK_BLOCK_LOCKED);
	ck_assert_uint_eq(lockblk->cb_lock_cohort_id, 0x1234);
	ck_assert_uint_eq(lockblk->cb_lock_client_id, 0xBEEF);
	ck_assert_uint_eq(lockblk->cb_lock_owner_id, 99);
	ck_assert_uint_eq(lockblk->cb_lock_count, 1);
	ck_assert_uint_eq(lockblk->cb_flags & CHUNK_BLOCK_ESCROW,
			  CHUNK_BLOCK_ESCROW);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_nescrows, 1);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_escrows[0].cer_offset, 0);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_escrows[0].cer_count, 1);
	uint8_t expected_escrow[CHUNK_LOCK_ESCROW_ID_SIZE];
	memset(expected_escrow, 0x5A, sizeof(expected_escrow));
	ck_assert_mem_eq(g_inode->i_chunk_store->cs_escrows[0].cer_id,
			 expected_escrow, sizeof(expected_escrow));
	uint8_t expected_stateid[CHUNK_LOCK_STATEID_SIZE];
	memset(expected_stateid, 0xA5, sizeof(expected_stateid));
	ck_assert_mem_eq(lockblk->cb_lock_stateid, expected_stateid,
			 CHUNK_LOCK_STATEID_SIZE);

	cm_free(cm);
}
END_TEST

/* FINALIZE makes metadata durable; a cold inode must still find it. */
START_TEST(test_chunk_commit_loads_finalized_store)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *old;
	CHUNK_COMMIT4res *res;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	old = g_inode->i_chunk_store;
	ck_assert_ptr_nonnull(old);
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);

	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 0, &owner);
	nfs4_op_chunk_commit(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_commit;
	ck_assert_int_eq(res->ccr_status, NFS4_OK);
	ck_assert_uint_eq(
		res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_len,
		1);
	ck_assert_int_eq(
		res->CHUNK_COMMIT4res_u.ccr_resok4.ccr_status.ccr_status_val[0],
		NFS4_OK);
	ck_assert_ptr_nonnull(g_inode->i_chunk_store);
	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_COMMITTED);
	free_commit_res(cm);
	cm_free(cm);
}
END_TEST

/* A failed final directory sync leaves the renamed metadata visible.  The
 * request must fail, but the in-memory state must agree with a cold load. */
START_TEST(test_chunk_finalize_post_rename_error_keeps_visible_state)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *reloaded = NULL;
	const char *state_dir;
	char chunks_dir[512];
	int len;
	nfsstat4 status;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	state_dir = cm->compound->c_server_state->ss_state_dir;
	ck_assert_int_eq(chunk_store_persist(g_inode->i_chunk_store, state_dir,
					     g_inode->i_ino),
			 0);
	len = snprintf(chunks_dir, sizeof(chunks_dir), "%s/chunks", state_dir);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(chunks_dir));
	ck_assert_int_eq(chmod(chunks_dir, 0300), 0);
	status = run_chunk_finalize(cm, &owner);
	ck_assert_int_eq(chmod(chunks_dir, 0700), 0);
	ck_assert_int_eq(status, NFS4ERR_SERVERFAULT);
	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_FINALIZED);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &reloaded),
			 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(chunk_store_lookup(reloaded, 0)->cb_state,
			 CHUNK_STATE_FINALIZED);
	chunk_store_destroy(reloaded);
	cm_free(cm);
}
END_TEST

/* Failure to open the temporary file precedes rename and must retain the
 * pending state in memory and in the prior metadata file. */
START_TEST(test_chunk_finalize_pre_rename_error_restores_state)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *reloaded = NULL;
	const char *state_dir;
	char chunks_dir[512];
	int len;
	nfsstat4 status;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	state_dir = cm->compound->c_server_state->ss_state_dir;
	ck_assert_int_eq(chunk_store_persist(g_inode->i_chunk_store, state_dir,
					     g_inode->i_ino),
			 0);
	len = snprintf(chunks_dir, sizeof(chunks_dir), "%s/chunks", state_dir);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(chunks_dir));
	ck_assert_int_eq(chmod(chunks_dir, 0500), 0);
	status = run_chunk_finalize(cm, &owner);
	ck_assert_int_eq(chmod(chunks_dir, 0700), 0);
	ck_assert_int_eq(status, NFS4ERR_SERVERFAULT);
	ck_assert_int_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_state,
		CHUNK_STATE_PENDING);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &reloaded),
			 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(chunk_store_lookup(reloaded, 0)->cb_state,
			 CHUNK_STATE_PENDING);
	chunk_store_destroy(reloaded);
	cm_free(cm);
}
END_TEST

static void check_chunk_escrow_index_persist_failure(bool removing,
						     mode_t directory_mode,
						     bool renamed)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *reloaded = NULL;
	struct chunk_store *cs;
	struct chunk_block empty = { .cb_state = CHUNK_STATE_EMPTY };
	struct chunk_block escrow = {
		.cb_state = CHUNK_STATE_EMPTY,
		.cb_flags = CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW,
		.cb_lock_client_id = CHUNK_GUARD_CLIENT_ID_MDS,
		.cb_lock_offset = 7,
		.cb_lock_count = 1,
		.cb_lock_escrow_id = { 0xA1 },
	};
	const char *state_dir;
	char chunks_dir[512];
	bool did_rename = false;
	bool expected_escrow = removing ? !renamed : renamed;
	int len, ret;

	cm_set_inode(cm, g_inode);
	state_dir = cm->compound->c_server_state->ss_state_dir;
	cs = chunk_store_get(g_inode, state_dir);
	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(chunk_store_write(cs, 7, removing ? &escrow : &empty),
			 0);
	ck_assert_int_eq(chunk_store_persist(cs, state_dir, g_inode->i_ino), 0);
	ck_assert_uint_eq(cs->cs_nescrows, removing ? 1 : 0);
	*chunk_store_lookup_any(cs, 7) = removing ? empty : escrow;
	cs->cs_dirty = true;
	len = snprintf(chunks_dir, sizeof(chunks_dir), "%s/chunks", state_dir);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(chunks_dir));
	ck_assert_int_eq(chmod(chunks_dir, directory_mode), 0);
	ret = chunk_store_persist_outcome(cs, state_dir, g_inode->i_ino,
					  &did_rename);
	ck_assert_int_eq(chmod(chunks_dir, 0700), 0);
	ck_assert_int_lt(ret, 0);
	ck_assert_int_eq(did_rename, renamed);
	if (!did_rename) {
		*chunk_store_lookup_any(cs, 7) = removing ? escrow : empty;
		cs->cs_dirty = false;
	}
	ck_assert_uint_eq(cs->cs_nescrows, expected_escrow ? 1 : 0);
	ck_assert_int_eq(chunk_store_has_escrow(cs, 7, 1,
						escrow.cb_lock_escrow_id),
			 expected_escrow);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &reloaded),
			 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_uint_eq(reloaded->cs_nescrows, expected_escrow ? 1 : 0);
	ck_assert_int_eq(chunk_store_has_escrow(reloaded, 7, 1,
						escrow.cb_lock_escrow_id),
			 expected_escrow);
	chunk_store_destroy(reloaded);
	cm_free(cm);
}

START_TEST(test_chunk_escrow_index_add_pre_rename_failure)
{
	check_chunk_escrow_index_persist_failure(false, 0500, false);
}
END_TEST

START_TEST(test_chunk_escrow_index_add_post_rename_failure)
{
	check_chunk_escrow_index_persist_failure(false, 0300, true);
}
END_TEST

START_TEST(test_chunk_escrow_index_remove_pre_rename_failure)
{
	check_chunk_escrow_index_persist_failure(true, 0500, false);
}
END_TEST

START_TEST(test_chunk_escrow_index_remove_post_rename_failure)
{
	check_chunk_escrow_index_persist_failure(true, 0300, true);
}
END_TEST

START_TEST(test_chunk_rollback_loads_finalized_store)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *old;
	struct chunk_store *reloaded = NULL;
	CHUNK_ROLLBACK4res *res;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	old = g_inode->i_chunk_store;
	ck_assert_ptr_nonnull(old);
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);

	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	nfs4_op_chunk_rollback(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_rollback;
	ck_assert_int_eq(res->crr_status, NFS4_OK);
	ck_assert_ptr_nonnull(g_inode->i_chunk_store);
	ck_assert_ptr_null(chunk_store_lookup(g_inode->i_chunk_store, 0));
	old = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);
	ck_assert_int_eq(chunk_store_load_checked(
				 cm->compound->c_server_state->ss_state_dir,
				 g_inode->i_ino, &reloaded),
			 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(chunk_store_lookup_any(reloaded, 0)->cb_state,
			 CHUNK_STATE_EMPTY);
	g_inode->i_chunk_store = reloaded;
	free_rollback_res(cm);
	cm_free(cm);
}
END_TEST

static void check_chunk_rollback_persist_failure(bool finalized,
						 mode_t directory_mode,
						 bool renamed)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *reloaded = NULL;
	const char *state_dir;
	char chunks_dir[512];
	enum chunk_state prior = finalized ? CHUNK_STATE_FINALIZED :
					     CHUNK_STATE_PENDING;
	enum chunk_state expected = renamed ? CHUNK_STATE_EMPTY : prior;
	nfsstat4 status;
	int len;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	state_dir = cm->compound->c_server_state->ss_state_dir;
	if (finalized)
		ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	else
		ck_assert_int_eq(chunk_store_persist(g_inode->i_chunk_store,
						     state_dir, g_inode->i_ino),
				 0);
	len = snprintf(chunks_dir, sizeof(chunks_dir), "%s/chunks", state_dir);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(chunks_dir));
	ck_assert_int_eq(chmod(chunks_dir, directory_mode), 0);
	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_ROLLBACK, 0, &owner);
	CHUNK_ROLLBACK4args *rollback =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_rollback;
	rollback->cra_stateid = cm->chunk_stateid;
	nfs4_op_chunk_rollback(cm->compound);
	status = cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opchunk_rollback.crr_status;
	ck_assert_int_eq(chmod(chunks_dir, 0700), 0);
	ck_assert_int_eq(status, NFS4ERR_SERVERFAULT);
	ck_assert_int_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 0)->cb_state,
		expected);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &reloaded),
			 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(chunk_store_lookup_any(reloaded, 0)->cb_state,
			 expected);
	chunk_store_destroy(reloaded);
	cm_free(cm);
}

START_TEST(test_chunk_rollback_pending_pre_rename_restores_state)
{
	check_chunk_rollback_persist_failure(false, 0500, false);
}
END_TEST

START_TEST(test_chunk_rollback_pending_post_rename_keeps_state)
{
	check_chunk_rollback_persist_failure(false, 0300, true);
}
END_TEST

START_TEST(test_chunk_rollback_finalized_pre_rename_restores_state)
{
	check_chunk_rollback_persist_failure(true, 0500, false);
}
END_TEST

START_TEST(test_chunk_rollback_finalized_post_rename_keeps_state)
{
	check_chunk_rollback_persist_failure(true, 0300, true);
}
END_TEST

START_TEST(test_chunk_cold_commit_refuses_unreadable_store)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir;
	struct chunk_store *old;
	struct chunk_store_header header, after;
	char path[512];
	int fd, len;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	state_dir = cm->compound->c_server_state->ss_state_dir;
	len = snprintf(path, sizeof(path), "%s/chunks/%" PRIu64 ".meta",
		       state_dir, g_inode->i_ino);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &header, sizeof(header), 0),
			 (ssize_t)sizeof(header));
	header.csh_version = UINT32_MAX;
	ck_assert_int_eq(pwrite(fd, &header, sizeof(header), 0),
			 (ssize_t)sizeof(header));
	ck_assert_int_eq(fsync(fd), 0);
	ck_assert_int_eq(close(fd), 0);
	old = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);

	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 0, &owner);
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4ERR_IO);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &after, sizeof(after), 0),
			 (ssize_t)sizeof(after));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(memcmp(&header, &after, sizeof(header)), 0);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_error_quarantines_committed_chunk)
{
	static char wbuf[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	u_long encoded_size;

	memset(wbuf, 0xC3, sizeof(wbuf));
	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, wbuf), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_COMMIT);
	{
		CHUNK_COMMIT4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_commit;
		a->cca_stateid = cm->chunk_stateid;
		a->cca_offset = 0;
		a->cca_count = 1;
		a->cca_chunks.cca_chunks_val = &owner;
		a->cca_chunks.cca_chunks_len = 1;
	}
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	free_commit_res(cm);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_ERROR);
	{
		CHUNK_ERROR4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_error;
		a->cea_stateid = cm->chunk_stateid;
		a->cea_offset = 0;
		a->cea_count = CHUNK_MAX_CHUNKS_PER_OP + 1;
		a->cea_error = NFS4ERR_PAYLOAD_NOT_ATOMIC;
		a->cea_owner = owner;
	}
	nfs4_op_chunk_error(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_error.cer_status,
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_flags &
			CHUNK_BLOCK_ERROR,
		0);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_ERROR);
	{
		CHUNK_ERROR4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_error;
		a->cea_stateid = cm->chunk_stateid;
		a->cea_offset = 0;
		a->cea_count = 1;
		a->cea_error = NFS4ERR_PAYLOAD_NOT_ATOMIC;
		a->cea_owner = owner;
	}
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_error(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_error.cer_status,
			 NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_flags &
			CHUNK_BLOCK_ERROR,
		0);

	/* A COMMITTED generation survives without the inode's cache. */
	struct chunk_store *cold = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(cold);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_ERROR);
	{
		CHUNK_ERROR4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_error;
		a->cea_stateid = cm->chunk_stateid;
		a->cea_offset = 0;
		a->cea_count = 1;
		a->cea_error = NFS4ERR_PAYLOAD_NOT_ATOMIC;
		a->cea_owner = owner;
	}
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_error(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_error.cer_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	ck_assert_uint_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_flags &
			CHUNK_BLOCK_ERROR,
		CHUNK_BLOCK_ERROR);
	cm->compound->c_session = NULL;

	/* CHUNK_ERROR must persist across a server restart. */
	pthread_mutex_lock(&g_inode->i_attr_mutex);
	struct chunk_store *old = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old);
	struct chunk_store *reloaded = chunk_store_get(
		g_inode, cm->compound->c_server_state->ss_state_dir);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_uint_eq(chunk_store_lookup(reloaded, 0)->cb_flags &
				  CHUNK_BLOCK_ERROR,
			  CHUNK_BLOCK_ERROR);
	pthread_mutex_unlock(&g_inode->i_attr_mutex);

	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_READ);
	{
		CHUNK_READ4args *a =
			&cm->compound->c_args->argarray.argarray_val[0]
				 .nfs_argop4_u.opchunk_read;
		a->cra_stateid = cm->chunk_stateid;
		a->cra_offset = 0;
		a->cra_count = 1;
	}
	nfs4_op_chunk_read(cm->compound);
	{
		CHUNK_READ4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_read;
		CHUNK_READ4resok *ok = &res->CHUNK_READ4res_u.crr_resok4;

		ck_assert_int_eq(res->crr_status, NFS4_OK);
		ck_assert_uint_eq(ok->crr_chunks.crr_chunks_len, 1);
		ck_assert_int_eq(ok->crr_chunks.crr_chunks_val[0].cr_status,
				 NFS4ERR_PAYLOAD_NOT_ATOMIC);
		ck_assert_uint_eq(
			ok->crr_chunks.crr_chunks_val[0].cr_effective_len, 0);
		ck_assert_uint_eq(
			ok->crr_chunks.crr_chunks_val[0].cr_chunk.cr_chunk_len,
			0);
	}
	free_read_res(cm);
	cm_free(cm);
}
END_TEST

static void check_chunk_error_persist_failure(mode_t directory_mode,
					      bool renamed)
{
	static char payload[CHUNK_SZ];
	chunk_owner4 owner = { .co_client_id = 0xBEEF, .co_id = 99 };
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *reloaded = NULL;
	const char *state_dir;
	char chunks_dir[512];
	uint32_t prior_flags;
	nfsstat4 status;
	int len;

	cm_set_inode(cm, g_inode);
	ck_assert_int_eq(run_chunk_write(cm, payload), NFS4_OK);
	ck_assert_int_eq(run_chunk_finalize(cm, &owner), NFS4_OK);
	cm_reset_slot(cm, 0);
	set_single_lifecycle_args(cm, OP_CHUNK_COMMIT, 0, &owner);
	CHUNK_COMMIT4args *commit =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_commit;
	commit->cca_stateid = cm->chunk_stateid;
	nfs4_op_chunk_commit(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_commit.ccr_status,
			 NFS4_OK);
	free_commit_res(cm);

	/* Retain a pre-existing flag so the refusal checks exact restoration. */
	struct chunk_block *block =
		chunk_store_lookup(g_inode->i_chunk_store, 0);

	block->cb_flags |= CHUNK_BLOCK_REPAIR_PROVENANCE;
	g_inode->i_chunk_store->cs_dirty = true;
	state_dir = cm->compound->c_server_state->ss_state_dir;
	ck_assert_int_eq(chunk_store_persist(g_inode->i_chunk_store, state_dir,
					     g_inode->i_ino),
			 0);
	prior_flags = chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_flags;
	len = snprintf(chunks_dir, sizeof(chunks_dir), "%s/chunks", state_dir);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(chunks_dir));
	ck_assert_int_eq(chmod(chunks_dir, directory_mode), 0);
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_CHUNK_ERROR);
	CHUNK_ERROR4args *error =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_error;
	error->cea_stateid = cm->chunk_stateid;
	error->cea_offset = 0;
	error->cea_count = 1;
	error->cea_error = NFS4ERR_PAYLOAD_NOT_ATOMIC;
	error->cea_owner = owner;
	nfs4_op_chunk_error(cm->compound);
	status = cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opchunk_error.cer_status;
	ck_assert_int_eq(chmod(chunks_dir, 0700), 0);
	ck_assert_int_eq(status, NFS4ERR_SERVERFAULT);
	uint32_t expected = prior_flags | (renamed ? CHUNK_BLOCK_ERROR : 0);

	ck_assert_uint_eq(
		chunk_store_lookup(g_inode->i_chunk_store, 0)->cb_flags,
		expected);
	ck_assert_int_eq(chunk_store_load_checked(state_dir, g_inode->i_ino,
						  &reloaded),
			 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_uint_eq(chunk_store_lookup(reloaded, 0)->cb_flags, expected);
	chunk_store_destroy(reloaded);
	cm_free(cm);
}

START_TEST(test_chunk_error_pre_rename_failure_restores_flags)
{
	check_chunk_error_persist_failure(0500, false);
}
END_TEST

START_TEST(test_chunk_error_post_rename_failure_keeps_flags)
{
	check_chunk_error_persist_failure(0300, true);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group G: chunk-collision counter observability                     */
/*                                                                     */
/* Earlier implementations incremented cs_pending_displaced when a     */
/* landed at an offset whose previous PENDING block came from a        */
/* different writer.  The current CHUNK_WRITE gate rejects that case  */
/* before the displaced-counting code runs;                            */
/* cs_chunk_busy_delay is the new counter that records the same        */
/* contention pattern with reject-semantics instead of                 */
/* observe-then-allow.  The tests in this group still drive the same   */
/* two-distinct-writers scenario, but the assertion target moves to    */
/* cs_chunk_busy_delay and the second writer's CHUNK_WRITE is          */
/* expected to return NFS4ERR_DELAY (not NFS4_OK with a side-effect). */
/* ------------------------------------------------------------------ */

/*
 * Override the owner fields on the CHUNK_WRITE in slot 0 so the
 * test can simulate two distinct writers contending on the same
 * block.  Call AFTER set_write_args.
 *
 * There is no generation parameter: the server assigns cg_gen_id,
 * so a writer cannot choose one.  Tests that need to exercise the
 * CAS set cwa_guard with a generation obtained from a CHUNK_READ.
 */
static void set_owner(struct cm_ctx *cm, uint32_t client_id, uint64_t owner_id)
{
	CHUNK_WRITE4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					  .nfs_argop4_u.opchunk_write;
	stateid4 writer_stateid;

	/* Each simulated writer needs its own layout-grant identity. */
	memset(&writer_stateid, next_chunk_stateid++, sizeof(writer_stateid));
	writer_stateid.seqid = 1;
	ck_assert_int_eq(trust_stateid_register_fh(
				 &writer_stateid,
				 cm->compound->c_inode->i_sb->sb_id,
				 cm->compound->c_inode->i_ino,
				 cm->nc->nc_client.c_id, cm->nc->nc_client.c_id,
				 client_id, LAYOUTIOMODE4_RW, UINT64_MAX, ""),
			 0);
	args->cwa_stateid = writer_stateid;

	args->cwa_client_id = client_id;
	if (args->cwa_co_ids.cwa_co_ids_len > 0)
		args->cwa_co_ids.cwa_co_ids_val[0] = owner_id;
}

START_TEST(test_multi_ps_disjoint_stripes_no_collisions)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/*
	 * PS-A writes to block 0; PS-B writes to block 1.  Disjoint
	 * offsets so the chunk-collision detection in chunk.c never
	 * sees a PENDING block from a different owner.
	 */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	set_owner(cm, /* client_id */ 0xA1, /* owner_id */ 10);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4_OK);
	}
	free_write_res(cm);
	cm_reset_slot(cm, 0);

	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* block index */ 1, NULL,
		       0);
	set_owner(cm, /* client_id */ 0xB2, /* owner_id */ 20);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4_OK);
	}
	free_write_res(cm);

	/*
	 * Disjoint stripes -> no collision counter increment.  Per-
	 * stripe ordering in pNFS-FF v2 keeps writers off each other's
	 * blocks; this is the smoking-gun that the design's "two PS
	 * clientids COMMIT disjoint stripes" pattern does not produce
	 * spurious counter bumps.
	 */
	ck_assert_uint_eq(
		atomic_load_explicit(&g_sb->sb_chunk_stats.cs_pending_displaced,
				     memory_order_relaxed),
		0);

	cm_free(cm);
}
END_TEST

START_TEST(test_multi_ps_overlap_stripe_increments_displaced)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* PS-A writes to block 0 with owner A. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	set_owner(cm, /* client_id */ 0xA1, /* owner_id */ 10);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4_OK);
	}
	free_write_res(cm);
	cm_reset_slot(cm, 0);

	/*
	 * PS-B writes to block 0 with a different owner triple.  Per
	 * collision gate rejects this write with
	 * NFS4ERR_DELAY: PS-B's owner triple does not match the PENDING
	 * block PS-A still holds.  PS-B's client is expected to retry
	 * the whole RMW after PS-A's FINALIZE+COMMIT.  The counter
	 * cs_chunk_busy_delay records
	 * the rejection.
	 */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	set_owner(cm, /* client_id */ 0xB2, /* owner_id */ 20);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4ERR_DELAY);
	}
	free_write_res(cm);

	/*
	 * cs_chunk_busy_delay must have incremented for the rejected
	 * second write.  cs_pending_displaced stays at zero -- the
	 * collision gate fires BEFORE the older displaced-counting code
	 * runs, and the displaced-counting code is dead in the new
	 * path (it counted a state -- "PENDING block overwritten by a
	 * different owner" -- that no longer exists, the gate prevents
	 * the overwrite).
	 */
	ck_assert_uint_ge(
		atomic_load_explicit(&g_sb->sb_chunk_stats.cs_chunk_busy_delay,
				     memory_order_relaxed),
		1);

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Partial-stripe write instrumentation                                 */
/*                                                                     */
/* Quantifies the block and fragmentation shape observed by data servers. */
/* ------------------------------------------------------------------ */

/*
 * Single CHUNK_WRITE with len == chunk_size: counts as a full block,
 * a first-write (empty prior state), and a 1-block batch.
 */
START_TEST(test_inv1_full_block_counted)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4_OK);
	}
	free_write_res(cm);

	struct reffs_chunk_stats *st = &g_sb->sb_chunk_stats;

	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_full,
					       memory_order_relaxed),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_partial,
					       memory_order_relaxed),
			  0);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_writes_1block,
					       memory_order_relaxed),
			  1);

	cm_free(cm);
}
END_TEST

/*
 * Two-block CHUNK_WRITE where total_data is not a multiple of
 * chunk_size.  The chunk.c loop sizes the last block to the
 * remainder; that block is counted as partial.
 */
START_TEST(test_inv1_partial_tail_counted)
{
	const uint32_t total = CHUNK_SZ + (CHUNK_SZ / 2); /* 1.5 chunks */
	static char buf[CHUNK_SZ + CHUNK_SZ / 2];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, total, CHUNK_SZ, /* offset */ 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4_OK);
	}
	free_write_res(cm);

	struct reffs_chunk_stats *st = &g_sb->sb_chunk_stats;

	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_full,
					       memory_order_relaxed),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_partial,
					       memory_order_relaxed),
			  1);
	/* Two blocks in one write -> 2to7 bucket. */
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_writes_2to7,
					       memory_order_relaxed),
			  1);

	cm_free(cm);
}
END_TEST

/*
 * Single CHUNK_WRITE into an empty chunk_store: prior block is EMPTY,
 * counted as first-write.
 */
START_TEST(test_inv1_first_write_counted)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	free_write_res(cm);

	struct reffs_chunk_stats *st = &g_sb->sb_chunk_stats;

	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_first_write,
					       memory_order_relaxed),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_overwrite,
					       memory_order_relaxed),
			  0);

	cm_free(cm);
}
END_TEST

/*
 * Two writes to the same offset: first counts as first-write, second
 * counts as overwrite.  Move in lockstep with cs_pending_displaced --
 * verifies the new counters are wired alongside the existing one
 * without disturbing it.
 */
START_TEST(test_inv1_overwrite_counted)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* PS-A first write -> EMPTY prior state, first-write. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	set_owner(cm, /* client_id */ 0xA1, /* owner_id */ 10);
	nfs4_op_chunk_write(cm->compound);
	free_write_res(cm);
	cm_reset_slot(cm, 0);

	/*
	 * PS-B write to same offset.  The chunk-store
	 * rejects cross-owner overwrite of a PENDING block: PS-B gets
	 * NFS4ERR_DELAY.  The cs_blocks_overwrite counter is therefore
	 * NOT incremented (the metadata-recording loop runs only on
	 * the accept path), and cs_chunk_busy_delay records the
	 * rejection instead.
	 */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	set_owner(cm, /* client_id */ 0xB2, /* owner_id */ 20);
	nfs4_op_chunk_write(cm->compound);
	{
		CHUNK_WRITE4res *res =
			&cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_write;
		ck_assert_int_eq(res->cwr_status, NFS4ERR_DELAY);
	}
	free_write_res(cm);

	struct reffs_chunk_stats *st = &g_sb->sb_chunk_stats;

	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_first_write,
					       memory_order_relaxed),
			  1);
	/* No overwrite happened -- the gate rejected before the
	 * metadata loop ran. */
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_blocks_overwrite,
					       memory_order_relaxed),
			  0);
	/* The collision gate fired; this is the contention signal. */
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_chunk_busy_delay,
					       memory_order_relaxed),
			  1);

	cm_free(cm);
}
END_TEST

/*
 * Three writes with 1, 4, and 16 blocks respectively.  Each lands in
 * a distinct bucket: cs_writes_1block, cs_writes_2to7, cs_writes_8to31.
 * The 32+ bucket stays at zero -- the bucket boundaries are what they
 * are; if they ever move, this test must move with them.
 */
START_TEST(test_inv1_batch_histogram)
{
	static char buf[16 * CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	/* 1-block write at offset 0. */
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL, 0);
	nfs4_op_chunk_write(cm->compound);
	free_write_res(cm);
	cm_reset_slot(cm, 0);

	/* 4-block write at offset 1 (PENDING -> overwrites the first
	 * block once, then writes 3 fresh ones -- bucket counter cares
	 * about nchunks per call, not collisions). */
	set_write_args(cm, buf, 4 * CHUNK_SZ, CHUNK_SZ, /* offset */ 1, NULL,
		       0);
	nfs4_op_chunk_write(cm->compound);
	free_write_res(cm);
	cm_reset_slot(cm, 0);

	/* 16-block write at offset 100 (well past prior blocks). */
	set_write_args(cm, buf, 16 * CHUNK_SZ, CHUNK_SZ, /* offset */ 100, NULL,
		       0);
	nfs4_op_chunk_write(cm->compound);
	free_write_res(cm);

	struct reffs_chunk_stats *st = &g_sb->sb_chunk_stats;

	ck_assert_uint_eq(atomic_load_explicit(&st->cs_writes_1block,
					       memory_order_relaxed),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_writes_2to7,
					       memory_order_relaxed),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_writes_8to31,
					       memory_order_relaxed),
			  1);
	ck_assert_uint_eq(atomic_load_explicit(&st->cs_writes_32plus,
					       memory_order_relaxed),
			  0);

	cm_free(cm);
}
END_TEST

/*
 * Empty chunk_store: count_runs returns 0.
 *
 * NULL-tolerant per the function's doc-comment -- callers that
 * enumerate inodes from a fill_sb_info path may hit inodes whose
 * i_chunk_store has never been allocated.
 */
START_TEST(test_inv1_fragmentation_zero_runs)
{
	ck_assert_uint_eq(chunk_store_count_runs(NULL), 0);
}
END_TEST

/*
 * Dense write fills blocks [0..3] PENDING -- one contiguous run.
 */
START_TEST(test_inv1_fragmentation_one_run)
{
	static char buf[4 * CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, 4 * CHUNK_SZ, CHUNK_SZ, /* offset */ 0, NULL,
		       0);
	nfs4_op_chunk_write(cm->compound);
	free_write_res(cm);

	ck_assert_uint_eq(chunk_store_count_runs(g_inode->i_chunk_store), 1);

	cm_free(cm);
}
END_TEST

/*
 * Three sparse writes at offsets 0, 8, 16 produce three runs separated
 * by EMPTY gaps.  Sweep must count each run exactly once.
 */
START_TEST(test_inv1_fragmentation_three_runs)
{
	static char buf[CHUNK_SZ];
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);

	const uint64_t offsets[] = { 0, 8, 16 };

	for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
		set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, offsets[i], NULL,
			       0);
		nfs4_op_chunk_write(cm->compound);
		free_write_res(cm);
		cm_reset_slot(cm, 0);
	}

	ck_assert_uint_eq(chunk_store_count_runs(g_inode->i_chunk_store), 3);

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* S1.5(A): non-CHUNK operations on a chunked data file                */
/* ------------------------------------------------------------------ */

/*
 * These drive dispatch_compound() rather than an op handler directly,
 * because the gate lives in the dispatch loop and a handler call would
 * walk straight past it.
 *
 * OP_ACCESS is the probe for the three state cases below.  It is not on
 * the draft's list of operations permitted against a data file, so the
 * gate covers it -- and unlike READ or SETATTR its handler is safe to
 * actually run on this mock (it only consults the inode's mode bits),
 * so the "gate stays silent" cases can be told apart from the "gate
 * fires" case by the status alone.
 */
static nfsstat4 dispatch_one(struct cm_ctx *cm, nfs_opnum4 opnum)
{
	cm_set_op(cm, 0, opnum);
	dispatch_compound(cm->compound);
	return cm->compound->c_res->status;
}

/*
 * The rule itself: an operation the draft does not permit against a
 * data file is refused once the file is identified as chunked.
 */
START_TEST(test_non_chunk_op_rejected_on_chunked_file)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);

	ck_assert_int_eq(dispatch_one(cm, OP_ACCESS), NFS4ERR_NOTSUPP);

	cm_free(cm);
}
END_TEST

static void
check_reloaded_chunk_file_rejects_ordinary_op(enum reffs_storage_type type,
					      uint64_t sb_id, char *path)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct super_block *sb = super_block_alloc(
		sb_id, path, type, cm->compound->c_server_state->ss_state_dir);
	struct inode *inode, *loaded;
	uint64_t ino;
	bool renamed = false;

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0640;
	inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT |
			       INODE_IS_CHUNKED_DATA_FILE;
	ino = inode->i_ino;
	ck_assert_int_eq(inode_sync_to_disk_checked(inode, &renamed), 0);
	inode_active_put(inode);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 1);
	super_block_evict_inodes(sb, 1);
	ck_assert_uint_eq(sb->sb_inode_lru_count, 0);
	loaded = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_int_eq(inode_chunked_state(loaded), INODE_CHUNKED_YES);
	cm_set_inode(cm, loaded);
	ck_assert_int_eq(dispatch_one(cm, OP_ACCESS), NFS4ERR_NOTSUPP);

	cm_free(cm);
	inode_active_put(loaded);
	super_block_release_dirents(sb);
	super_block_put(sb);
}

START_TEST(test_reloaded_posix_chunk_file_rejects_ordinary_op)
{
	check_reloaded_chunk_file_rejects_ordinary_op(REFFS_STORAGE_POSIX, 8901,
						      "/chunk_cold_posix");
}
END_TEST

START_TEST(test_reloaded_rocksdb_chunk_file_rejects_ordinary_op)
{
	check_reloaded_chunk_file_rejects_ordinary_op(
		REFFS_STORAGE_ROCKSDB, 8902, "/chunk_cold_rocksdb");
}
END_TEST

static void check_attr90_checkpoint_survives_cold_reopen(
	enum reffs_storage_type type, uint64_t sb_id, char *path, bool wire)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;
	struct super_block *sb =
		super_block_alloc(sb_id, path, type, state_dir);
	struct inode *inode;
	struct network_file_handle fh;
	struct dstore ds = { 0 };
	struct timespec committed_ctime;
	uint64_t ino;
	uint32_t bits[3];
	char val[4];

	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, 0);
	ck_assert_ptr_nonnull(inode);
	inode->i_mode = S_IFREG | 0640;
	inode->i_ctime = (struct timespec){ .tv_sec = 1, .tv_nsec = 2 };
	atomic_store_explicit(&inode->i_changeid, 1000, memory_order_relaxed);
	ino = inode->i_ino;
	fh = (struct network_file_handle){
		.nfh_vers = FILEHANDLE_VERSION_CURR,
		.nfh_sb = sb_id,
		.nfh_ino = ino,
	};
	ck_assert_int_lt(snprintf(ds.ds_state_dir, sizeof(ds.ds_state_dir),
				  "%s", state_dir),
			 (int)sizeof(ds.ds_state_dir));
	if (wire) {
		cm_set_inode(cm, inode);
		cm->compound->c_nfs4_client->nc_exchgid_flags =
			EXCHGID4_FLAG_USE_PNFS_MDS;
		set_chunked_attr_args(cm, true, bits, val);
		ck_assert_int_eq(run_setattr(cm), NFS4_OK);
		cm_set_inode(cm, g_inode);
	} else {
		ck_assert_int_eq(
			dstore_ops_local.set_chunked(&ds, (const uint8_t *)&fh,
						     sizeof(fh), true, NULL),
			0);
	}
	ck_assert_int_eq(inode_chunked_state(inode), INODE_CHUNKED_YES);
	ck_assert_uint_eq(atomic_load_explicit(&inode->i_changeid,
					       memory_order_relaxed),
			  1001);
	ck_assert_int_gt(inode->i_ctime.tv_sec, 1);
	committed_ctime = inode->i_ctime;
	ck_assert(inode_class_admission_acquire(inode));
	inode_class_admission_release(inode);
	inode_active_put(inode);
	super_block_evict_inodes(sb, 1);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();

	sb = super_block_alloc(sb_id, path, type, state_dir);
	ck_assert_ptr_nonnull(sb);
	ck_assert_int_eq(super_block_dirent_create(sb, NULL,
						   reffs_life_action_birth),
			 0);
	inode = inode_alloc(sb, ino);
	ck_assert_ptr_nonnull(inode);
	ck_assert_int_eq(inode_chunked_state(inode), INODE_CHUNKED_YES);
	ck_assert_uint_eq(atomic_load_explicit(&inode->i_changeid,
					       memory_order_relaxed),
			  1001);
	ck_assert_int_eq(inode->i_ctime.tv_sec, committed_ctime.tv_sec);
	ck_assert_int_eq(inode->i_ctime.tv_nsec, committed_ctime.tv_nsec);
	cm_set_inode(cm, inode);
	cm->compound->c_nfs4_client->nc_exchgid_flags = 0;
	ck_assert_int_eq(dispatch_one(cm, OP_ACCESS), NFS4ERR_NOTSUPP);
	cm_free(cm);
	inode_active_put(inode);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
}

START_TEST(test_attr90_local_posix_checkpoint_survives_cold_reopen)
{
	check_attr90_checkpoint_survives_cold_reopen(
		REFFS_STORAGE_POSIX, 8911, "/attr90_local_cold_posix", false);
}
END_TEST

START_TEST(test_attr90_local_rocksdb_checkpoint_survives_cold_reopen)
{
	check_attr90_checkpoint_survives_cold_reopen(
		REFFS_STORAGE_ROCKSDB, 8912, "/attr90_local_cold_rocksdb",
		false);
}
END_TEST

START_TEST(test_attr90_wire_posix_checkpoint_survives_cold_reopen)
{
	check_attr90_checkpoint_survives_cold_reopen(
		REFFS_STORAGE_POSIX, 8913, "/attr90_wire_cold_posix", true);
}
END_TEST

START_TEST(test_attr90_wire_rocksdb_checkpoint_survives_cold_reopen)
{
	check_attr90_checkpoint_survives_cold_reopen(
		REFFS_STORAGE_ROCKSDB, 8914, "/attr90_wire_cold_rocksdb", true);
}
END_TEST

static int (*attr90_underlying_checked)(struct inode *, bool *);
static bool attr90_publish_before_error;

static int attr90_ambiguous_checked_sync(struct inode *inode, bool *renamed)
{
	if (renamed)
		*renamed = false;
	if (attr90_publish_before_error) {
		int ret = attr90_underlying_checked(inode, renamed);

		if (ret)
			return ret;
	}
	return -EIO;
}

static void check_attr90_ambiguous_backend_error(enum reffs_storage_type type,
						 uint64_t first_id, bool wire)
{
	struct cm_ctx *cm = cm_alloc(1);
	const char *state_dir = cm->compound->c_server_state->ss_state_dir;

	for (unsigned published = 0; published < 2; published++) {
		uint64_t sb_id = first_id + published;
		char path[80];
		struct super_block *sb;
		const struct reffs_storage_ops *saved_ops;
		struct reffs_storage_ops error_ops;
		struct inode *inode;
		struct network_file_handle fh;
		struct dstore ds = { 0 };
		uint32_t bits[3];
		char val[4];
		uint64_t ino;

		ck_assert_int_lt(snprintf(path, sizeof(path),
					  "/attr90_error_%lu",
					  (unsigned long)sb_id),
				 (int)sizeof(path));
		sb = super_block_alloc(sb_id, path, type, state_dir);
		ck_assert_ptr_nonnull(sb);
		ck_assert_int_eq(super_block_dirent_create(
					 sb, NULL, reffs_life_action_birth),
				 0);
		inode = inode_alloc(sb, 0);
		ck_assert_ptr_nonnull(inode);
		inode->i_mode = S_IFREG | 0640;
		inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT;
		inode->i_attr_flags &= ~INODE_IS_CHUNKED_DATA_FILE;
		ino = inode->i_ino;
		ck_assert_int_eq(inode_sync_to_disk_checked(inode, NULL), 0);
		saved_ops = sb->sb_ops;
		error_ops = *saved_ops;
		attr90_underlying_checked = saved_ops->inode_sync_checked;
		attr90_publish_before_error = published != 0;
		error_ops.inode_sync_checked = attr90_ambiguous_checked_sync;
		sb->sb_ops = &error_ops;
		fh = (struct network_file_handle){
			.nfh_vers = FILEHANDLE_VERSION_CURR,
			.nfh_sb = sb_id,
			.nfh_ino = ino,
		};
		ck_assert_int_lt(snprintf(ds.ds_state_dir,
					  sizeof(ds.ds_state_dir), "%s",
					  state_dir),
				 (int)sizeof(ds.ds_state_dir));
		cm_reset_slot(cm, 0);
		cm_set_inode(cm, inode);
		if (wire) {
			cm->compound->c_nfs4_client->nc_exchgid_flags =
				EXCHGID4_FLAG_USE_PNFS_MDS;
			set_chunked_attr_args(cm, true, bits, val);
			ck_assert_int_eq(run_setattr(cm), NFS4ERR_IO);
		} else {
			ck_assert_int_eq(dstore_ops_local.set_chunked(
						 &ds, (const uint8_t *)&fh,
						 sizeof(fh), true, NULL),
					 -EIO);
		}
		ck_assert_int_eq(inode_chunked_state(inode),
				 INODE_CHUNKED_QUARANTINED);
		ck_assert(!inode_class_admission_acquire(inode));
		cm->compound->c_nfs4_client->nc_exchgid_flags = 0;
		cm_reset_slot(cm, 0);
		cm->compound->c_res->status = NFS4_OK;
		ck_assert_int_eq(dispatch_one(cm, OP_ACCESS), NFS4ERR_IO);
		cm_reset_slot(cm, 0);
		cm->compound->c_res->status = NFS4_OK;
		ck_assert_int_eq(dispatch_one(cm, OP_CHUNK_READ), NFS4ERR_IO);

		cm_set_inode(cm, g_inode);
		inode_active_put(inode);
		sb->sb_ops = saved_ops;
		super_block_drain(sb);
		super_block_release_dirents(sb);
		super_block_put(sb);
		rcu_barrier();

		sb = super_block_alloc(sb_id, path, type, state_dir);
		ck_assert_ptr_nonnull(sb);
		ck_assert_int_eq(super_block_dirent_create(
					 sb, NULL, reffs_life_action_birth),
				 0);
		inode = inode_alloc(sb, ino);
		ck_assert_ptr_nonnull(inode);
		ck_assert_int_eq(inode_chunked_state(inode),
				 published ? INODE_CHUNKED_YES :
					     INODE_CHUNKED_NO);
		cm_set_inode(cm, inode);
		cm_reset_slot(cm, 0);
		cm->compound->c_res->status = NFS4_OK;
		if (published)
			ck_assert_int_eq(dispatch_one(cm, OP_ACCESS),
					 NFS4ERR_NOTSUPP);
		else {
			ck_assert_int_ne(dispatch_one(cm, OP_ACCESS),
					 NFS4ERR_NOTSUPP);
			cm_reset_slot(cm, 0);
			cm->compound->c_res->status = NFS4_OK;
			ck_assert_int_eq(dispatch_one(cm, OP_CHUNK_READ),
					 NFS4ERR_NOTSUPP);
		}
		cm_set_inode(cm, g_inode);
		inode_active_put(inode);
		super_block_release_dirents(sb);
		super_block_put(sb);
		rcu_barrier();
	}
	cm_free(cm);
}

START_TEST(test_attr90_ambiguous_local_posix)
{
	check_attr90_ambiguous_backend_error(REFFS_STORAGE_POSIX, 8920, false);
}
END_TEST

START_TEST(test_attr90_ambiguous_local_rocksdb)
{
	check_attr90_ambiguous_backend_error(REFFS_STORAGE_ROCKSDB, 8922,
					     false);
}
END_TEST

START_TEST(test_attr90_ambiguous_wire_posix)
{
	check_attr90_ambiguous_backend_error(REFFS_STORAGE_POSIX, 8924, true);
}
END_TEST

START_TEST(test_attr90_ambiguous_wire_rocksdb)
{
	check_attr90_ambiguous_backend_error(REFFS_STORAGE_ROCKSDB, 8926, true);
}
END_TEST

/*
 * UNIDENTIFIED is not a YES.  A data server that cannot classify the
 * file must not start refusing ordinary NFSv4 traffic on it -- every
 * file on a data server that never had attribute 90 settled would stop
 * working.  The handler runs and answers for itself.
 */
START_TEST(test_non_chunk_op_allowed_when_unidentified)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_UNIDENTIFIED);

	ck_assert_int_ne(dispatch_one(cm, OP_ACCESS), NFS4ERR_NOTSUPP);

	cm_free(cm);
}
END_TEST

/*
 * Identified non-chunked is likewise not a YES -- that direction is
 * S1.5(B)'s business, and this gate must leave it alone.
 */
START_TEST(test_non_chunk_op_allowed_when_non_chunked)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_NO);

	ck_assert_int_ne(dispatch_one(cm, OP_ACCESS), NFS4ERR_NOTSUPP);

	cm_free(cm);
}
END_TEST

/*
 * The restriction is on what a client sends.  The metadata server
 * reaches the same file over its control session to do the things the
 * draft assigns to it, so the gate must not close on it.
 */
START_TEST(test_non_chunk_op_allowed_on_control_session)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;

	ck_assert_int_ne(dispatch_one(cm, OP_ACCESS), NFS4ERR_NOTSUPP);

	cm_free(cm);
}
END_TEST

/*
 * The operations the draft names explicitly.  Each is refused before
 * its handler runs, which is also why running them against this mock
 * is safe -- none of them is ever entered.
 */
START_TEST(test_named_non_chunk_ops_rejected_on_chunked_file)
{
	static const nfs_opnum4 ops[] = {
		OP_READ,      OP_WRITE,	       OP_COMMIT,   OP_SETATTR,
		OP_READ_PLUS, OP_SEEK,	       OP_ALLOCATE, OP_DEALLOCATE,
		OP_OPEN,      OP_CLOSE,	       OP_LOCK,	    OP_LOCKU,
		OP_LAYOUTGET, OP_LAYOUTRETURN, OP_CLONE,    OP_COPY,
	};

	/*
	 * One compound reused across the list rather than one per op:
	 * cm_alloc registers an nfs4_client, and sixteen of them in a
	 * single test exhausts the client table.
	 */
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);

	for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		cm->compound->c_res->status = NFS4_OK;
		ck_assert_int_eq(dispatch_one(cm, ops[i]), NFS4ERR_NOTSUPP);
		cm_reset_slot(cm, 0);
	}

	cm_free(cm);
}
END_TEST

/*
 * GETFH is filehandle plumbing, not an operation on the file, and a
 * client legitimately issues it after PUTFH on a data file.  Guards the
 * allowlist against being narrowed to the CHUNK family alone.
 */
START_TEST(test_filehandle_plumbing_allowed_on_chunked_file)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);

	ck_assert_int_ne(dispatch_one(cm, OP_GETFH), NFS4ERR_NOTSUPP);

	/* GETFH ran for real, so its result owns a copy of the handle. */
	free(cm->compound->c_res->resarray.resarray_val[0]
		     .nfs_resop4_u.opgetfh.GETFH4res_u.resok4.object
		     .nfs_fh4_val);

	cm_free(cm);
}
END_TEST

/*
 * The regression that matters: the whole point of a chunked data file
 * is that CHUNK operations work on it.  A full CHUNK_WRITE through
 * dispatch, not through the handler, so the gate is in the path.
 */
START_TEST(test_chunk_write_still_works_through_dispatch)
{
	struct cm_ctx *cm = cm_alloc(1);
	char buf[CHUNK_SZ];

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);

	memset(buf, 'D', sizeof(buf));
	set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 0, NULL, 0);
	cm_set_op(cm, 0, OP_CHUNK_WRITE);

	dispatch_compound(cm->compound);

	ck_assert_int_eq(cm->compound->c_res->status, NFS4_OK);

	free_write_res(cm);
	cm_free(cm);
}
END_TEST

/* A GSS reply has no proven preflight bound, so the dispatch gate must
 * refuse the CHUNK mutation before creating any store state. */
START_TEST(test_chunk_write_gss_budget_refused_before_store)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	char buf[CHUNK_SZ] = { 0 };

	cm_set_inode(cm, g_inode);
	set_write_args(cm, buf, sizeof(buf), CHUNK_SZ, 0, NULL, 0);
	session.ns_maxoperations = 1;
	session.ns_maxresponsesize = 4096;
	cm->compound->c_session = &session;
	cm->rt.rt_info.ri_cred.rc_flavor = AUTH_NONE;
	ck_assert_uint_eq(nfs4_compound_response_body_limit(cm->compound),
			  4096 - CHUNK_RPC_HEADER_BYTES);
	cm->rt.rt_info.ri_cred.rc_flavor = AUTH_SYS;
	ck_assert_uint_eq(nfs4_compound_response_body_limit(cm->compound),
			  4096 - CHUNK_RPC_HEADER_BYTES);
	cm->rt.rt_info.ri_cred.rc_flavor = RPCSEC_GSS;
	ck_assert_uint_eq(nfs4_compound_response_body_limit(cm->compound), 0);
	dispatch_compound(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->status, NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(g_inode->i_chunk_store);
	ck_assert_ptr_null(g_inode->i_db);

	free_write_args(cm);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_lock_and_unlock_empty_range)
{
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	struct chunk_block *blk;
	u_long encoded_size;

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	set_chunk_lock_args(cm, 4, 2, 0x1234, 0xBEEF, 7, 0, false);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4ERR_REP_TOO_BIG);
	ck_assert_ptr_null(g_inode->i_chunk_store);

	cm_reset_slot(cm, 0);
	set_chunk_lock_args(cm, 4, 2, 0x1234, 0xBEEF, 7, 0, false);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);

	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 4);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_state, CHUNK_STATE_EMPTY);
	ck_assert_msg(blk->cb_flags & CHUNK_BLOCK_LOCKED,
		      "empty chunks retain their persisted lock");
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 5);
	ck_assert_ptr_nonnull(blk);
	ck_assert_msg(blk->cb_flags & CHUNK_BLOCK_LOCKED,
		      "every chunk in the range is locked");

	cm_reset_slot(cm, 0);
	set_chunk_unlock_args(cm, 4, 2, 0x1234, 0xBEEF, 7);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	nfs4_op_chunk_unlock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_unlock.cur_status,
			 NFS4ERR_REP_TOO_BIG);
	ck_assert_msg(
		chunk_store_lookup_any(g_inode->i_chunk_store, 4)->cb_flags &
			CHUNK_BLOCK_LOCKED,
		"small reply cannot release the lock");

	cm_reset_slot(cm, 0);
	set_chunk_unlock_args(cm, 4, 2, 0x1234, 0xBEEF, 7);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_unlock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_unlock.cur_status,
			 NFS4_OK);
	ck_assert_int_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 4)->cb_flags &
			CHUNK_BLOCK_LOCKED,
		0);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);

	cm->compound->c_session = NULL;
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_lock_conflict_reports_holder)
{
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_LOCK4res *res;

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	set_chunk_lock_args(cm, 2, 1, 0x100, 0xBEEF, 1, 0, false);
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4_OK);

	{
		char buf[CHUNK_SZ];

		memset(buf, 'L', sizeof(buf));
		cm_reset_slot(cm, 0);
		set_write_args(cm, buf, CHUNK_SZ, CHUNK_SZ, 2, NULL, 0);
		nfs4_op_chunk_write(cm->compound);
		ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
					 .nfs_resop4_u.opchunk_write.cwr_status,
				 NFS4ERR_CHUNK_LOCKED);
		free_write_args(cm);
		free_write_res(cm);
	}

	cm_reset_slot(cm, 0);
	set_chunk_lock_args(cm, 2, 1, 0x200, 0xBEEF, 2, 0, false);
	nfs4_op_chunk_lock(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_lock;
	ck_assert_int_eq(res->clr_status, NFS4ERR_CHUNK_LOCKED);
	ck_assert_uint_eq(res->CHUNK_LOCK4res_u.clr_owner.co_cohort_id, 0x100);
	ck_assert_uint_eq(res->CHUNK_LOCK4res_u.clr_owner.co_id, 1);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_lock_takeover_is_not_supported)
{
	struct cm_ctx *cm = cm_alloc(1);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	set_chunk_lock_args(cm, 0, 1, 0x100, 0xBEEF, 1,
			    CHUNK_LOCK_FLAGS_TAKEOVER, false);
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4ERR_NOTSUPP);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_mds_epoch_persistence_roundtrip)
{
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch saved = {
		.epoch = 41,
		.expires_at_ns = 987654321,
		.issuer_clientid = 0x1122334455667788ULL,
	};
	struct chunk_mds_epoch loaded = { 0 };

	ck_assert_ptr_nonnull(ss);
	ck_assert_ptr_nonnull(ss->ss_state_dir);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &saved), 0);
	ck_assert_int_eq(chunk_mds_epoch_load(ss->ss_state_dir, &loaded), 0);
	ck_assert_uint_eq(loaded.epoch, saved.epoch);
	ck_assert_uint_eq(loaded.expires_at_ns, saved.expires_at_ns);
	ck_assert_uint_eq(loaded.issuer_clientid, saved.issuer_clientid);

	server_state_put(ss);
}
END_TEST

START_TEST(test_chunk_escrow_install_and_release)
{
	static const escrow_id4 escrow = {
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10,
	};
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 77,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);
	struct nfs4_session session = { 0 };
	struct chunk_block *blk;
	u_long encoded_size;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	ss = server_state_find();
	ck_assert_ptr_nonnull(ss);
	atomic_store(&ss->ss_test_chunk_persist_fail_count, 1);
	server_state_put(ss);
	set_chunk_escrow_install_args(cm, epoch.epoch, 6, 2, escrow);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4ERR_SERVERFAULT);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 6);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_ESCROW, 0);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_install_args(cm, epoch.epoch, 6, 2, escrow);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	ck_assert_uint_gt(encoded_size, 1);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4ERR_REP_TOO_BIG);
	ck_assert_int_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 6)->cb_flags &
			CHUNK_BLOCK_ESCROW,
		0);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_install_args(cm, epoch.epoch, 6, 2, escrow);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 6);
	ck_assert_ptr_nonnull(blk);
	ck_assert_msg((blk->cb_flags &
		       (CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW)) ==
			      (CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW),
		      "install records an MDS escrow lock");
	ck_assert_int_eq(blk->cb_lock_client_id, CHUNK_GUARD_CLIENT_ID_MDS);
	ck_assert_mem_eq(blk->cb_lock_escrow_id, escrow, sizeof(escrow));
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_nescrows, 1);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_escrows[0].cer_offset, 6);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_escrows[0].cer_count, 2);
	ck_assert_mem_eq(g_inode->i_chunk_store->cs_escrows[0].cer_id, escrow,
			 sizeof(escrow));
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 7);
	ck_assert_ptr_nonnull(blk);
	ck_assert_uint_eq(blk->cb_flags,
			  CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW);
	ck_assert_uint_eq(blk->cb_lock_offset, 6);
	ck_assert_uint_eq(blk->cb_lock_count, 2);
	ck_assert_uint_eq(blk->cb_lock_client_id, CHUNK_GUARD_CLIENT_ID_MDS);
	ck_assert_mem_eq(blk->cb_lock_escrow_id, escrow, sizeof(escrow));

	cm_reset_slot(cm, 0);
	set_chunk_escrow_release_args(cm, epoch.epoch, 6, 2, escrow);
	ss = server_state_find();
	ck_assert_ptr_nonnull(ss);
	atomic_store(&ss->ss_test_chunk_persist_fail_count, 1);
	server_state_put(ss);
	nfs4_op_chunk_escrow_release(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_release.cerr_status,
		NFS4ERR_SERVERFAULT);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 6);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_ESCROW,
			 CHUNK_BLOCK_ESCROW);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_release_args(cm, epoch.epoch, 6, 2, escrow);
	encoded_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES - 1;
	nfs4_op_chunk_escrow_release(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_release.cerr_status,
		NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 6)->cb_flags &
			CHUNK_BLOCK_ESCROW,
		CHUNK_BLOCK_ESCROW);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_release_args(cm, epoch.epoch, 6, 2, escrow);
	session.ns_maxresponsesize = encoded_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_escrow_release(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_release.cerr_status,
		NFS4_OK);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  encoded_size);
	ck_assert_int_eq(
		chunk_store_lookup_any(g_inode->i_chunk_store, 6)->cb_flags &
			CHUNK_BLOCK_LOCKED,
		0);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_nescrows, 0);

	cm->compound->c_session = NULL;
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_release_rejects_stale_id)
{
	static const escrow_id4 escrow = {
		0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
		0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30,
	};
	static const escrow_id4 wrong = {
		0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
		0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40,
	};
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 78,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_block *blk;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunk_escrow_install_args(cm, epoch.epoch, 8, 1, escrow);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_release_args(cm, epoch.epoch, 8, 1, wrong);
	nfs4_op_chunk_escrow_release(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_release.cerr_status,
		NFS4ERR_STALE_ESCROW);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 8);
	ck_assert_ptr_nonnull(blk);
	ck_assert_msg(blk->cb_flags & CHUNK_BLOCK_ESCROW,
		      "stale release leaves escrow installed");
	ck_assert_mem_eq(blk->cb_lock_escrow_id, escrow, sizeof(escrow));

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_lock_adopts_escrow)
{
	static const escrow_id4 escrow = {
		0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
		0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x50,
	};
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 81,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_block *blk;
	CHUNK_LOCK4args *lock_args;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunk_escrow_install_args(cm, epoch.epoch, 10, 1, escrow);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);

	cm_reset_slot(cm, 0);
	set_chunk_lock_args(cm, 10, 1, 0x200, 0xBEEF, 9, CHUNK_LOCK_FLAGS_ADOPT,
			    true);
	lock_args = &cm->compound->c_args->argarray.argarray_val[0]
			     .nfs_argop4_u.opchunk_lock;
	memcpy(lock_args->cla_adopt.chunk_lock_adopt4_u.cla_escrow_id, escrow,
	       sizeof(escrow));
	ss = server_state_find();
	ck_assert_ptr_nonnull(ss);
	atomic_store(&ss->ss_test_chunk_persist_fail_count, 1);
	server_state_put(ss);
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4ERR_SERVERFAULT);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 10);
	ck_assert_int_eq(blk->cb_lock_client_id, CHUNK_GUARD_CLIENT_ID_MDS);

	cm_reset_slot(cm, 0);
	set_chunk_lock_args(cm, 10, 1, 0x200, 0xBEEF, 9, CHUNK_LOCK_FLAGS_ADOPT,
			    true);
	lock_args = &cm->compound->c_args->argarray.argarray_val[0]
			     .nfs_argop4_u.opchunk_lock;
	memcpy(lock_args->cla_adopt.chunk_lock_adopt4_u.cla_escrow_id, escrow,
	       sizeof(escrow));
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4_OK);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 10);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_lock_client_id, 0xBEEF);
	ck_assert_int_eq(blk->cb_lock_owner_id, 9);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_ESCROW, 0);
	ck_assert_mem_eq(blk->cb_lock_escrow_id, escrow, sizeof(escrow));

	/* Reload after ADOPT: client custody survives, MDS escrow does not. */
	pthread_mutex_lock(&g_inode->i_attr_mutex);
	struct chunk_store *old_store = g_inode->i_chunk_store;
	g_inode->i_chunk_store = NULL;
	chunk_store_destroy(old_store);
	ss = server_state_find();
	ck_assert_ptr_nonnull(ss);
	struct chunk_store *reloaded =
		chunk_store_load(ss->ss_state_dir, g_inode->i_ino);
	server_state_put(ss);
	ck_assert_ptr_nonnull(reloaded);
	g_inode->i_chunk_store = reloaded;
	pthread_mutex_unlock(&g_inode->i_attr_mutex);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 10);
	ck_assert_int_eq(blk->cb_lock_client_id, 0xBEEF);
	ck_assert_int_eq(blk->cb_lock_owner_id, 9);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_ESCROW, 0);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_nescrows, 0);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_release_args(cm, epoch.epoch, 10, 1, escrow);
	nfs4_op_chunk_escrow_release(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_release.cerr_status,
		NFS4ERR_STALE_ESCROW);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 10);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_LOCKED,
			 CHUNK_BLOCK_LOCKED);
	ck_assert_int_eq(blk->cb_lock_owner_id, 9);

	cm_reset_slot(cm, 0);
	set_chunk_unlock_args(cm, 10, 1, 0x200, 0xBEEF, 9);
	nfs4_op_chunk_unlock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_unlock.cur_status,
			 NFS4_OK);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 10);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_LOCKED, 0);
	ck_assert_mem_eq(blk->cb_lock_escrow_id, escrow, sizeof(escrow));

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_survives_writer_expiry_cleanup)
{
	struct server_state *ss = server_state_find();
	struct chunk_block escrowed = {
		.cb_state = CHUNK_STATE_FINALIZED,
		.cb_flags = CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW,
		.cb_writer_clientid = 0xfeed,
	};
	struct chunk_block adopted = {
		.cb_state = CHUNK_STATE_FINALIZED,
		.cb_flags = CHUNK_BLOCK_LOCKED,
		.cb_lock_client_id = 0xBEEF,
		.cb_writer_clientid = 0xfeed,
		.cb_lock_escrow_id = { 0x51 },
	};
	struct chunk_store *cs;
	struct cm_ctx *cm = cm_alloc(1);

	ck_assert_ptr_nonnull(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cs = chunk_store_get(g_inode, ss->ss_state_dir);
	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(chunk_store_write(cs, 12, &escrowed), 0);
	ck_assert_int_eq(chunk_store_write(cs, 13, &adopted), 0);
	ck_assert_uint_eq(chunk_store_rollback_for_client(cs, 0xfeed), 1);
	ck_assert_int_eq(chunk_store_lookup_any(cs, 12)->cb_state,
			 CHUNK_STATE_FINALIZED);
	ck_assert_msg(chunk_store_lookup_any(cs, 12)->cb_flags &
			      CHUNK_BLOCK_ESCROW,
		      "expiry cleanup must not release an escrowed payload");
	ck_assert_msg(chunk_store_lookup_any(cs, 13)->cb_flags &
			      CHUNK_BLOCK_ESCROW,
		      "expiry cleanup must return adopted custody to the MDS");
	ck_assert_int_eq(chunk_store_lookup_any(cs, 13)->cb_lock_client_id,
			 CHUNK_GUARD_CLIENT_ID_MDS);
	cm_free(cm);
	server_state_put(ss);
}
END_TEST

static void check_writer_expiry_checked(mode_t directory_mode, bool should_fail,
					bool renamed)
{
	struct server_state *ss = server_state_find();
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs, *cold = NULL;
	struct chunk_expiry_outcome outcome;
	const uint64_t writer = 0xfeed;
	struct chunk_block pending = {
		.cb_state = CHUNK_STATE_PENDING,
		.cb_chunk_size = 4096,
		.cb_writer_clientid = writer,
	};
	struct chunk_block finalized = {
		.cb_state = CHUNK_STATE_FINALIZED,
		.cb_chunk_size = 4096,
		.cb_writer_clientid = writer,
	};
	struct chunk_block adopted = {
		.cb_state = CHUNK_STATE_FINALIZED,
		.cb_flags = CHUNK_BLOCK_LOCKED,
		.cb_lock_client_id = 0xBEEF,
		.cb_lock_offset = 22,
		.cb_lock_count = 1,
		.cb_lock_escrow_id = { 0x51 },
		.cb_chunk_size = 4096,
		.cb_writer_clientid = writer,
	};
	struct chunk_block other = {
		.cb_state = CHUNK_STATE_PENDING,
		.cb_chunk_size = 4096,
		.cb_writer_clientid = writer + 1,
	};
	char chunks_dir[512];
	int ret, len;
	bool changed = !should_fail || renamed;

	ck_assert_ptr_nonnull(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cs = chunk_store_get(g_inode, ss->ss_state_dir);
	ck_assert_ptr_nonnull(cs);
	cs->cs_chunk_size = 4096;
	ck_assert_int_eq(chunk_store_write(cs, 20, &pending), 0);
	ck_assert_int_eq(chunk_store_write(cs, 21, &finalized), 0);
	ck_assert_int_eq(chunk_store_write(cs, 22, &adopted), 0);
	ck_assert_int_eq(chunk_store_write(cs, 23, &other), 0);
	ck_assert_int_eq(
		chunk_store_persist(cs, ss->ss_state_dir, g_inode->i_ino), 0);
	len = snprintf(chunks_dir, sizeof(chunks_dir), "%s/chunks",
		       ss->ss_state_dir);
	ck_assert_int_ge(len, 0);
	ck_assert_uint_lt((size_t)len, sizeof(chunks_dir));
	if (should_fail)
		ck_assert_int_eq(chmod(chunks_dir, directory_mode), 0);
	ret = chunk_store_rollback_for_client_checked(
		cs, writer, ss->ss_state_dir, g_inode->i_ino, &outcome);
	if (should_fail)
		ck_assert_int_eq(chmod(chunks_dir, 0700), 0);
	if (should_fail)
		ck_assert_int_lt(ret, 0);
	else
		ck_assert_int_eq(ret, 0);
	ck_assert_uint_eq(outcome.changed, 3);
	ck_assert_int_eq(outcome.renamed, renamed);
	ck_assert_int_eq(outcome.restored, should_fail && !renamed);
	ck_assert_int_eq(cs->cs_dirty, should_fail && renamed);
	ck_assert_int_eq(chunk_store_lookup_any(cs, 20)->cb_state,
			 changed ? CHUNK_STATE_EMPTY : CHUNK_STATE_PENDING);
	ck_assert_int_eq(chunk_store_lookup_any(cs, 21)->cb_state,
			 changed ? CHUNK_STATE_EMPTY : CHUNK_STATE_FINALIZED);
	ck_assert_int_eq(!!(chunk_store_lookup_any(cs, 22)->cb_flags &
			    CHUNK_BLOCK_ESCROW),
			 changed);
	ck_assert_uint_eq(chunk_store_lookup_any(cs, 22)->cb_lock_client_id,
			  changed ? CHUNK_GUARD_CLIENT_ID_MDS : 0xBEEF);
	ck_assert_int_eq(chunk_store_has_escrow(cs, 22, 1,
						adopted.cb_lock_escrow_id),
			 changed);
	ck_assert_int_eq(chunk_store_lookup_any(cs, 23)->cb_state,
			 CHUNK_STATE_PENDING);
	ck_assert_int_eq(chunk_store_load_checked(ss->ss_state_dir,
						  g_inode->i_ino, &cold),
			 0);
	ck_assert_ptr_nonnull(cold);
	ck_assert_int_eq(chunk_store_lookup_any(cold, 20)->cb_state,
			 changed ? CHUNK_STATE_EMPTY : CHUNK_STATE_PENDING);
	ck_assert_int_eq(chunk_store_lookup_any(cold, 21)->cb_state,
			 changed ? CHUNK_STATE_EMPTY : CHUNK_STATE_FINALIZED);
	ck_assert_int_eq(!!(chunk_store_lookup_any(cold, 22)->cb_flags &
			    CHUNK_BLOCK_ESCROW),
			 changed);
	ck_assert_uint_eq(chunk_store_lookup_any(cold, 22)->cb_lock_client_id,
			  changed ? CHUNK_GUARD_CLIENT_ID_MDS : 0xBEEF);
	ck_assert_int_eq(chunk_store_has_escrow(cold, 22, 1,
						adopted.cb_lock_escrow_id),
			 changed);
	ck_assert_int_eq(chunk_store_lookup_any(cold, 23)->cb_state,
			 CHUNK_STATE_PENDING);
	chunk_store_destroy(cold);
	cm_free(cm);
	server_state_put(ss);
}

START_TEST(test_writer_expiry_checked_zero_change)
{
	struct server_state *ss = server_state_find();
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_store *cs;
	struct chunk_expiry_outcome outcome = { .changed = 99 };

	ck_assert_ptr_nonnull(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cs = chunk_store_get(g_inode, ss->ss_state_dir);
	ck_assert_ptr_nonnull(cs);
	ck_assert_int_eq(chunk_store_rollback_for_client_checked(
				 cs, 0xfeed, ss->ss_state_dir, g_inode->i_ino,
				 &outcome),
			 0);
	ck_assert_uint_eq(outcome.changed, 0);
	ck_assert(!outcome.renamed);
	ck_assert(!outcome.restored);
	cm_free(cm);
	server_state_put(ss);
}
END_TEST

START_TEST(test_writer_expiry_checked_success)
{
	check_writer_expiry_checked(0, false, true);
}
END_TEST

START_TEST(test_writer_expiry_checked_pre_rename_failure)
{
	check_writer_expiry_checked(0500, true, false);
}
END_TEST

START_TEST(test_writer_expiry_checked_post_rename_failure)
{
	check_writer_expiry_checked(0300, true, true);
}
END_TEST

START_TEST(test_chunk_escrow_requires_mds_session)
{
	static const escrow_id4 escrow = { 1 };
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 79,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	set_chunk_escrow_install_args(cm, epoch.epoch, 0, 1, escrow);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4ERR_PERM);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_enumerate_probe)
{
	static const escrow_id4 escrow_a = { 0x81 };
	static const escrow_id4 escrow_b = { 0x82 };
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 80,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_ESCROW_ENUMERATE4res *res;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunk_escrow_enumerate_args(cm, epoch.epoch, 0, 1, 0);
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	ck_assert(res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4.ceer_eof);
	ck_assert_uint_eq(res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4
				  .ceer_entries.ceer_entries_len,
			  0);

	/* The probe is followed by two real ranges to exercise paging. */
	cm_reset_slot(cm, 0);
	set_chunk_escrow_install_args(cm, epoch.epoch, 0, 1, escrow_a);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);
	cm_reset_slot(cm, 0);
	set_chunk_escrow_install_args(cm, epoch.epoch, 4, 1, escrow_b);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_enumerate_args(cm, epoch.epoch, 0, 5, 1);
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	CHUNK_ESCROW_ENUMERATE4resok *resok =
		&res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(resok->ceer_entries.ceer_entries_len, 1);
	ck_assert_uint_eq(resok->ceer_entries.ceer_entries_val[0].eee_offset,
			  0);
	ck_assert_mem_eq(resok->ceer_entries.ceer_entries_val[0].eee_escrow_id,
			 escrow_a, sizeof(escrow_a));
	ck_assert(!resok->ceer_eof);
	ck_assert_uint_eq(resok->ceer_cookie.ceer_cookie_len, 16);
	char cookie[CHUNK_ESCROW_ENUMERATE_COOKIE_MAX4];
	memcpy(cookie, resok->ceer_cookie.ceer_cookie_val,
	       resok->ceer_cookie.ceer_cookie_len);
	free(resok->ceer_entries.ceer_entries_val);
	free(resok->ceer_cookie.ceer_cookie_val);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_enumerate_args(cm, epoch.epoch, 0, 5, 1);
	CHUNK_ESCROW_ENUMERATE4args *enum_args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opchunk_escrow_enumerate;
	enum_args->ceea_cookie.ceea_cookie_len = 16;
	enum_args->ceea_cookie.ceea_cookie_val = cookie;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	resok = &res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(resok->ceer_entries.ceer_entries_len, 1);
	ck_assert_uint_eq(resok->ceer_entries.ceer_entries_val[0].eee_offset,
			  4);
	ck_assert_mem_eq(resok->ceer_entries.ceer_entries_val[0].eee_escrow_id,
			 escrow_b, sizeof(escrow_b));
	ck_assert(resok->ceer_eof);
	free(resok->ceer_entries.ceer_entries_val);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_enumerate_args(cm, epoch.epoch, 0, 5, 1);
	enum_args = &cm->compound->c_args->argarray.argarray_val[0]
			     .nfs_argop4_u.opchunk_escrow_enumerate;
	enum_args->ceea_cookie.ceea_cookie_len = 1;
	enum_args->ceea_cookie.ceea_cookie_val = cookie;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4ERR_BAD_COOKIE);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_enumerate_reply_room)
{
	static const escrow_id4 escrow_a = { 0x91 };
	static const escrow_id4 escrow_b = { 0x92 };
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 81,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(2);
	struct nfs4_session session = { 0 };
	nfs_argop4 enum_arg;
	nfs_resop4 *slots = cm->compound->c_res->resarray.resarray_val;
	CHUNK_ESCROW_ENUMERATE4res *res;
	CHUNK_ESCROW_ENUMERATE4resok *ok;
	COMPOUND4res single;
	u_long full_size, page_size, no_prefix_size;
	char cookie[CHUNK_ESCROW_ENUMERATE_COOKIE_MAX4];

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunk_escrow_install_args(cm, epoch.epoch, 0, 1, escrow_a);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		slots[0].nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);
	cm_reset_slot(cm, 0);
	set_chunk_escrow_install_args(cm, epoch.epoch, 4, 1, escrow_b);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		slots[0].nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4_OK);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_nescrows, 2);

	cm_reset_slot(cm, 0);
	set_chunk_escrow_enumerate_args(cm, epoch.epoch, 0, 5, 2);
	enum_arg = cm->compound->c_args->argarray.argarray_val[0];
	cm_reset_slot(cm, 0);
	cm_set_op(cm, 0, OP_PUTFH);
	cm_set_op(cm, 1, OP_CHUNK_ESCROW_ENUMERATE);
	cm->compound->c_args->argarray.argarray_val[1] = enum_arg;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	ok = &res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_len, 2);
	ck_assert(ok->ceer_eof);
	full_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	free(ok->ceer_entries.ceer_entries_val);
	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_ESCROW_ENUMERATE);
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_maxcount = 1;
	cm->compound->c_args->argarray.argarray_val[1] = enum_arg;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	ok = &res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_len, 1);
	ck_assert(!ok->ceer_eof);
	ck_assert_uint_eq(ok->ceer_cookie.ceer_cookie_len, 16);
	memcpy(cookie, ok->ceer_cookie.ceer_cookie_val, 16);
	page_size =
		xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, cm->compound->c_res);
	single = *cm->compound->c_res;
	single.resarray.resarray_len = 1;
	single.resarray.resarray_val = &slots[1];
	no_prefix_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &single);
	ck_assert_uint_gt(page_size, no_prefix_size);
	ck_assert_uint_ge(page_size - 1, no_prefix_size);
	ck_assert_uint_gt(full_size, page_size);
	free(ok->ceer_entries.ceer_entries_val);
	free(ok->ceer_cookie.ceer_cookie_val);
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_maxcount = 2;

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_ESCROW_ENUMERATE);
	cm->compound->c_args->argarray.argarray_val[1] = enum_arg;
	session.ns_maxresponsesize = page_size + CHUNK_RPC_HEADER_BYTES - 1;
	cm->compound->c_session = &session;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	ck_assert_int_eq(
		slots[1].nfs_resop4_u.opchunk_escrow_enumerate.ceer_status,
		NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(g_inode->i_chunk_store->cs_nescrows, 2);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_ESCROW_ENUMERATE);
	cm->compound->c_args->argarray.argarray_val[1] = enum_arg;
	session.ns_maxresponsesize = page_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	ok = &res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_len, 1);
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_val[0].eee_offset, 0);
	ck_assert_mem_eq(ok->ceer_entries.ceer_entries_val[0].eee_escrow_id,
			 escrow_a, sizeof(escrow_a));
	ck_assert(!ok->ceer_eof);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  page_size);
	free(ok->ceer_entries.ceer_entries_val);
	free(ok->ceer_cookie.ceer_cookie_val);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_ESCROW_ENUMERATE);
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_maxcount = 2;
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_cookie
		.ceea_cookie_len = 16;
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_cookie
		.ceea_cookie_val = cookie;
	cm->compound->c_args->argarray.argarray_val[1] = enum_arg;
	session.ns_maxresponsesize = full_size + CHUNK_RPC_HEADER_BYTES;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	ok = &res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_len, 1);
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_val[0].eee_offset, 4);
	ck_assert_mem_eq(ok->ceer_entries.ceer_entries_val[0].eee_escrow_id,
			 escrow_b, sizeof(escrow_b));
	ck_assert(ok->ceer_eof);
	free(ok->ceer_entries.ceer_entries_val);

	cm_reset_slot(cm, 1);
	cm_set_op(cm, 1, OP_CHUNK_ESCROW_ENUMERATE);
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_cookie
		.ceea_cookie_len = 0;
	enum_arg.nfs_argop4_u.opchunk_escrow_enumerate.ceea_cookie
		.ceea_cookie_val = NULL;
	cm->compound->c_args->argarray.argarray_val[1] = enum_arg;
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	res = &slots[1].nfs_resop4_u.opchunk_escrow_enumerate;
	ck_assert_int_eq(res->ceer_status, NFS4_OK);
	ok = &res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ck_assert_uint_eq(ok->ceer_entries.ceer_entries_len, 2);
	ck_assert(ok->ceer_eof);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_COMPOUND4res,
				     cm->compound->c_res),
			  full_size);
	free(ok->ceer_entries.ceer_entries_val);
	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_rejects_stale_epoch)
{
	static const escrow_id4 escrow = { 0x61 };
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 90,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	set_chunk_escrow_install_args(cm, epoch.epoch + 1, 0, 1, escrow);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4ERR_STALE_MDS_EPOCH);

	epoch.epoch++;
	epoch.expires_at_ns = reffs_now_ns() - 1;
	ss = server_state_find();
	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_reset_slot(cm, 0);
	set_chunk_escrow_enumerate_args(cm, epoch.epoch, 0, 1, 0);
	nfs4_op_chunk_escrow_enumerate(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_enumerate.ceer_status,
		NFS4ERR_STALE_MDS_EPOCH);

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_takeover_remains_disabled)
{
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch before = {
		.epoch = 7,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
		.issuer_clientid = 0x1234,
	};
	struct chunk_mds_epoch after;
	struct cm_ctx *cm = cm_alloc(1);
	CHUNK_ESCROW_TAKEOVER4args *args;
	CHUNK_ESCROW_TAKEOVER4res *res;
	struct chunk_store *cs;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &before), 0);
	server_state_put(ss);

	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	cm_set_op(cm, 0, OP_CHUNK_ESCROW_TAKEOVER);
	args = &cm->compound->c_args->argarray.argarray_val[0]
			.nfs_argop4_u.opchunk_escrow_takeover;
	args->ceta_expected_prior_epoch = 1;
	args->ceta_new_epoch = 2;
	args->ceta_proof_profile = PROOF_PROFILE_HA_AUTHORITY_ED25519;
	res = &cm->compound->c_res->resarray.resarray_val[0]
		       .nfs_resop4_u.opchunk_escrow_takeover;
	nfs4_op_chunk_escrow_takeover(cm->compound);
	ck_assert_int_eq(res->cetar_status, NFS4ERR_NOTSUPP);
	cs = g_inode->i_chunk_store;
	ck_assert_ptr_null(cs);
	ck_assert_int_eq(
		chunk_mds_epoch_load(cm->compound->c_server_state->ss_state_dir,
				     &after),
		0);
	ck_assert_mem_eq(&after, &before, sizeof(after));

	cm_free(cm);
}
END_TEST

START_TEST(test_chunk_escrow_install_conflict_is_all_or_nothing)
{
	static const escrow_id4 escrow = { 0x71 };
	struct server_state *ss = server_state_find();
	struct chunk_mds_epoch epoch = {
		.epoch = 91,
		.expires_at_ns = reffs_now_ns() + 60000000000ULL,
	};
	struct cm_ctx *cm = cm_alloc(1);
	struct chunk_block *blk;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(chunk_mds_epoch_persist(ss->ss_state_dir, &epoch), 0);
	server_state_put(ss);
	cm_set_inode(cm, g_inode);
	mark_chunked(g_inode, INODE_CHUNKED_YES);
	set_chunk_lock_args(cm, 20, 1, 0x300, 0xBEEF, 21, 0, false);
	nfs4_op_chunk_lock(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.opchunk_lock.clr_status,
			 NFS4_OK);

	cm->compound->c_nfs4_client->nc_exchgid_flags =
		EXCHGID4_FLAG_USE_PNFS_MDS;
	cm_reset_slot(cm, 0);
	set_chunk_escrow_install_args(cm, epoch.epoch, 20, 2, escrow);
	nfs4_op_chunk_escrow_install(cm->compound);
	ck_assert_int_eq(
		cm->compound->c_res->resarray.resarray_val[0]
			.nfs_resop4_u.opchunk_escrow_install.ceir_status,
		NFS4ERR_CHUNK_LOCKED);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 20);
	ck_assert_ptr_nonnull(blk);
	ck_assert_int_eq(blk->cb_flags & CHUNK_BLOCK_ESCROW, 0);
	blk = chunk_store_lookup_any(g_inode->i_chunk_store, 21);
	ck_assert_msg(!blk || !(blk->cb_flags & CHUNK_BLOCK_ESCROW),
		      "conflicting install must not mark later chunks");

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

static Suite *chunk_suite(void)
{
	Suite *s = suite_create("chunk");

	TCase *tc_a = tcase_create("validation");
	tcase_add_checked_fixture(tc_a, chunk_setup, chunk_teardown);
	tcase_add_test(tc_a, test_chunk_write_no_fh);
	tcase_add_test(tc_a, test_chunk_write_special_stateid_rejected);
	tcase_add_test(tc_a,
		       test_read_grant_refuses_mutations_before_store_progress);
	tcase_add_test(tc_a, test_chunk_write_stateid_file_mismatch_rejected);
	tcase_add_test(tc_a,
		       test_chunk_write_stateid_principal_mismatch_rejected);
	tcase_add_test(tc_a, test_chunk_write_zero_chunk_size);
	tcase_add_test(tc_a, test_chunk_write_rejects_oversized_nominal_stride);
	tcase_add_test(tc_a, test_chunk_write_zero_payload_no_store);
	tcase_add_test(tc_a, test_chunk_write_refuses_unrepresentable_extent);
	tcase_add_test(tc_a, test_chunk_write_refuses_request_over_maxima);
	tcase_add_test(tc_a, test_chunk_write_preflights_encoded_response);
	tcase_add_test(tc_a, test_chunk_write_preflight_counts_prior_result);
	tcase_add_test(tc_a, test_chunk_lifecycle_preflights_encoded_response);
	tcase_add_test(tc_a, test_chunk_rollback_reports_each_owner_on_wire);
	tcase_add_test(tc_a, test_chunk_finalize_mixed_lock_is_per_owner);
	tcase_add_test(tc_a, test_chunk_commit_mixed_lock_is_per_owner);
	tcase_add_test(tc_a, test_chunk_rollback_mixed_lock_is_per_owner);
	tcase_add_test(tc_a, test_chunk_rollback_error_arm_has_no_array);
	tcase_add_test(tc_a, test_chunk_rollback_absent_store_reports_owner);
	tcase_add_test(tc_a, test_chunk_rollback_absent_store_preflights_reply);
	tcase_add_test(tc_a, test_chunk_store_reserve_does_not_publish);
	tcase_add_test(tc_a,
		       test_chunk_write_capacity_refusal_preserves_payload);
	tcase_add_test(tc_a, test_chunk_write_initial_alloc_error_status);
	tcase_add_test(tc_a,
		       test_chunk_write_short_backend_write_is_not_success);
	tcase_add_test(tc_a, test_chunk_write_crc_mismatch);
	tcase_add_test(tc_a, test_chunk_write_not_regular_file);
	suite_add_tcase(s, tc_a);

	TCase *tc_b = tcase_create("chunk_write");
	tcase_add_checked_fixture(tc_b, chunk_setup, chunk_teardown);
	tcase_add_test(tc_b, test_chunk_write_single_block);
	tcase_add_test(tc_b, test_chunk_write_refuses_changed_file_stride);
	tcase_add_test(tc_b, test_chunk_write_multi_block);
	tcase_add_test(tc_b, test_chunk_write_later_block_conflict_is_noop);
	tcase_add_test(tc_b, test_chunk_write_updates_inode_size);
	tcase_add_test(tc_b, test_chunk_write_valid_crc);
	tcase_add_test(tc_b, test_chunk_write_registered_algorithm);
	tcase_add_test(tc_b, test_chunk_write_unknown_algorithm_rejected);
	tcase_add_test(tc_b, test_chunk_write_wrong_length_rejected);
	tcase_add_test(tc_b, test_chunk_write_per_file_algorithm_consistency);
	suite_add_tcase(s, tc_b);

	TCase *tc_c = tcase_create("chunk_finalize");
	tcase_add_checked_fixture(tc_c, chunk_setup, chunk_teardown);
	tcase_add_test(tc_c, test_chunk_finalize_no_store);
	tcase_add_test(tc_c, test_chunk_finalize_transitions_state);
	tcase_add_test(tc_c, test_chunk_finalize_requires_full_owner_triple);
	tcase_add_test(tc_c, test_chunk_lifecycle_delay_preserves_state);
	tcase_add_test(tc_c, test_chunk_finalize_skips_empty_in_range);
	suite_add_tcase(s, tc_c);

	TCase *tc_d = tcase_create("chunk_commit");
	tcase_add_checked_fixture(tc_d, chunk_setup, chunk_teardown);
	tcase_add_test(tc_d, test_chunk_commit_no_store);
	tcase_add_test(tc_d, test_chunk_commit_transitions_state);
	tcase_add_test(tc_d, test_chunk_commit_skips_empty_in_range);
	suite_add_tcase(s, tc_d);

	TCase *tc_e = tcase_create("chunk_read");
	tcase_add_checked_fixture(tc_e, chunk_setup, chunk_teardown);
	tcase_add_test(tc_e, test_chunk_read_prefix_xdr_size_is_additive);
	tcase_add_test(tc_e, test_chunk_read_no_store);
	tcase_add_test(tc_e, test_chunk_read_unbound_stateid_refused);
	tcase_add_test(tc_e, test_chunk_cold_open_refuses_corrupt_metadata);
	tcase_add_test(tc_e, test_chunk_cold_open_refuses_unknown_version);
	tcase_add_test(tc_e, test_chunk_cold_open_refuses_trailing_metadata);
	tcase_add_test(tc_e, test_chunk_cold_open_refuses_invalid_block_record);
	tcase_add_test(tc_e, test_chunk_read_request_count_maximum);
	tcase_add_test(tc_e, test_chunk_read_beyond_high_water_is_empty_eof);
	tcase_add_test(
		tc_e, test_chunk_read_short_projection_end_is_not_payload_lost);
	tcase_add_test(tc_e, test_chunk_read_hole_before_eof_is_synthetic_zero);
	tcase_add_test(tc_e, test_chunk_read_count_zero);
	tcase_add_test(tc_e, test_chunk_read_empty_reply_preflights_session);
	tcase_add_test(tc_e,
		       test_chunk_read_payload_ceiling_selects_hole_prefix);
	tcase_add_test(tc_e, test_chunk_read_session_limit_counts_prior_result);
	tcase_add_test(
		tc_e,
		test_chunk_read_legacy_oversized_hole_refuses_after_prefix);
	tcase_add_test(tc_e,
		       test_chunk_read_cold_oversized_hole_preserves_v3_bytes);
	tcase_add_test(tc_e, test_chunk_read_count_zero_before_eof);
	tcase_add_test(tc_e, test_chunk_read_pending_returns_delay);
	tcase_add_test(tc_e, test_chunk_read_bit_rot_preserves_stored_checksum);
	tcase_add_test(tc_e, test_chunk_read_short_backend_payload_returns_io);
	tcase_add_test(
		tc_e,
		test_chunk_read_payload_alloc_failure_keeps_prefix_and_cleanup);
	suite_add_tcase(s, tc_e);

	TCase *tc_f = tcase_create("full_cycle");
	tcase_add_checked_fixture(tc_f, chunk_setup, chunk_teardown);
	tcase_add_test(tc_f, test_chunk_full_cycle);
	tcase_add_test(tc_f, test_chunk_error_quarantines_committed_chunk);
	tcase_add_test(tc_f,
		       test_chunk_error_pre_rename_failure_restores_flags);
	tcase_add_test(tc_f, test_chunk_error_post_rename_failure_keeps_flags);
	tcase_add_test(tc_f,
		       test_chunk_read_loads_persisted_store_after_restart);
	tcase_add_test(tc_f, test_chunk_commit_loads_finalized_store);
	tcase_add_test(
		tc_f,
		test_chunk_finalize_post_rename_error_keeps_visible_state);
	tcase_add_test(tc_f,
		       test_chunk_finalize_pre_rename_error_restores_state);
	tcase_add_test(tc_f, test_chunk_escrow_index_add_pre_rename_failure);
	tcase_add_test(tc_f, test_chunk_escrow_index_add_post_rename_failure);
	tcase_add_test(tc_f, test_chunk_escrow_index_remove_pre_rename_failure);
	tcase_add_test(tc_f,
		       test_chunk_escrow_index_remove_post_rename_failure);
	tcase_add_test(tc_f, test_chunk_rollback_loads_finalized_store);
	tcase_add_test(tc_f,
		       test_chunk_rollback_pending_pre_rename_restores_state);
	tcase_add_test(tc_f,
		       test_chunk_rollback_pending_post_rename_keeps_state);
	tcase_add_test(tc_f,
		       test_chunk_rollback_finalized_pre_rename_restores_state);
	tcase_add_test(tc_f,
		       test_chunk_rollback_finalized_post_rename_keeps_state);
	tcase_add_test(tc_f, test_chunk_cold_commit_refuses_unreadable_store);
	suite_add_tcase(s, tc_f);

	TCase *tc_g = tcase_create("collision_counter");
	tcase_add_checked_fixture(tc_g, chunk_setup, chunk_teardown);
	tcase_add_test(tc_g, test_multi_ps_disjoint_stripes_no_collisions);
	tcase_add_test(tc_g, test_multi_ps_overlap_stripe_increments_displaced);
	suite_add_tcase(s, tc_g);

	TCase *tc_h = tcase_create("inv1_instrumentation");
	tcase_add_checked_fixture(tc_h, chunk_setup, chunk_teardown);
	tcase_add_test(tc_h, test_inv1_full_block_counted);
	tcase_add_test(tc_h, test_inv1_partial_tail_counted);
	tcase_add_test(tc_h, test_inv1_first_write_counted);
	tcase_add_test(tc_h, test_inv1_overwrite_counted);
	tcase_add_test(tc_h, test_inv1_batch_histogram);
	tcase_add_test(tc_h, test_inv1_fragmentation_zero_runs);
	tcase_add_test(tc_h, test_inv1_fragmentation_one_run);
	tcase_add_test(tc_h, test_inv1_fragmentation_three_runs);
	tcase_add_test(tc_h, test_chunk_read_locked_flag_reported);
	tcase_add_test(tc_h, test_chunk_read_owner_and_guard_are_distinct);
	tcase_add_test(tc_h,
		       test_chunk_write_gen_id_server_assigned_and_increments);
	tcase_add_test(tc_h, test_chunk_write_stale_guard_rejected);
	tcase_add_test(tc_h, test_attr90_client_setattr_rejected);
	tcase_add_test(tc_h, test_attr90_mds_setattr_on_empty_accepted);
	tcase_add_test(tc_h,
		       test_attr90_wire_checkpoint_drains_admitted_operation);
	tcase_add_test(tc_h,
		       test_attr90_mds_setattr_reply_budget_before_checkpoint);
	tcase_add_test(tc_h, test_attr90_mds_checkpoint_failure);
	tcase_add_test(tc_h,
		       test_attr90_quarantine_eviction_skips_unchecked_sync);
	tcase_add_test(tc_h, test_attr90_mds_without_checked_sync_keeps_class);
	tcase_add_test(tc_h, test_attr90_local_setter_empty_and_retained_store);
	tcase_add_test(tc_h,
		       test_attr90_local_checkpoint_drains_admitted_operation);
	tcase_add_test(tc_h, test_attr90_local_setter_checkpoint_failure);
	tcase_add_test(tc_h,
		       test_attr90_local_without_checked_sync_keeps_class);
	tcase_add_test(tc_h, test_attr90_mds_setattr_on_nonempty_rejected);
	tcase_add_test(tc_h, test_attr90_mds_setattr_refuses_cold_chunk_store);
	tcase_add_test(tc_h,
		       test_attr90_mds_mixed_setattr_refused_without_change);
	tcase_add_test(tc_h,
		       test_attr90_createattrs_refused_before_other_attrs);
	tcase_add_test(tc_h, test_chunk_ops_rejected_on_non_chunked);
	tcase_add_test(tc_h, test_chunk_write_rechecks_class_before_store);
	tcase_add_test(tc_h, test_chunk_read_rechecks_class_before_store);
	tcase_add_test(tc_h, test_chunk_finalize_rechecks_class_before_store);
	tcase_add_test(tc_h, test_chunk_ops_allowed_when_unidentified);
	tcase_add_test(tc_h, test_chunk_ops_allowed_when_chunked);
	tcase_add_test(tc_h, test_chunk_lifecycle_ops_rejected_on_non_chunked);
	tcase_add_test(tc_h, test_non_chunk_op_rejected_on_chunked_file);
	tcase_add_test(tc_h,
		       test_reloaded_posix_chunk_file_rejects_ordinary_op);
	tcase_add_test(tc_h,
		       test_reloaded_rocksdb_chunk_file_rejects_ordinary_op);
	tcase_add_test(tc_h,
		       test_attr90_local_posix_checkpoint_survives_cold_reopen);
	tcase_add_test(
		tc_h,
		test_attr90_local_rocksdb_checkpoint_survives_cold_reopen);
	tcase_add_test(tc_h,
		       test_attr90_wire_posix_checkpoint_survives_cold_reopen);
	tcase_add_test(
		tc_h, test_attr90_wire_rocksdb_checkpoint_survives_cold_reopen);
	tcase_add_test(tc_h, test_attr90_ambiguous_local_posix);
	tcase_add_test(tc_h, test_attr90_ambiguous_local_rocksdb);
	tcase_add_test(tc_h, test_attr90_ambiguous_wire_posix);
	tcase_add_test(tc_h, test_attr90_ambiguous_wire_rocksdb);
	tcase_add_test(tc_h, test_non_chunk_op_allowed_when_unidentified);
	tcase_add_test(tc_h, test_non_chunk_op_allowed_when_non_chunked);
	tcase_add_test(tc_h, test_non_chunk_op_allowed_on_control_session);
	tcase_add_test(tc_h, test_named_non_chunk_ops_rejected_on_chunked_file);
	tcase_add_test(tc_h, test_filehandle_plumbing_allowed_on_chunked_file);
	tcase_add_test(tc_h, test_chunk_write_still_works_through_dispatch);
	tcase_add_test(tc_h, test_chunk_write_gss_budget_refused_before_store);
	tcase_add_test(tc_h, test_chunk_lock_and_unlock_empty_range);
	tcase_add_test(tc_h, test_chunk_lock_conflict_reports_holder);
	tcase_add_test(tc_h, test_chunk_lock_takeover_is_not_supported);
	tcase_add_test(tc_h, test_chunk_mds_epoch_persistence_roundtrip);
	tcase_add_test(tc_h, test_chunk_escrow_install_and_release);
	tcase_add_test(tc_h, test_chunk_escrow_release_rejects_stale_id);
	tcase_add_test(tc_h, test_chunk_lock_adopts_escrow);
	tcase_add_test(tc_h, test_chunk_escrow_survives_writer_expiry_cleanup);
	tcase_add_test(tc_h, test_writer_expiry_checked_zero_change);
	tcase_add_test(tc_h, test_writer_expiry_checked_success);
	tcase_add_test(tc_h, test_writer_expiry_checked_pre_rename_failure);
	tcase_add_test(tc_h, test_writer_expiry_checked_post_rename_failure);
	tcase_add_test(tc_h, test_chunk_escrow_requires_mds_session);
	tcase_add_test(tc_h, test_chunk_escrow_enumerate_probe);
	tcase_add_test(tc_h, test_chunk_escrow_enumerate_reply_room);
	tcase_add_test(tc_h, test_chunk_escrow_rejects_stale_epoch);
	tcase_add_test(tc_h, test_chunk_escrow_takeover_remains_disabled);
	tcase_add_test(tc_h,
		       test_chunk_escrow_install_conflict_is_all_or_nothing);
	suite_add_tcase(s, tc_h);

	return s;
}

static int attr90_restart_helper(void)
{
	const char *phase = getenv("REFFS_ATTR90_RESTART_PHASE");
	const char *backend = getenv("REFFS_ATTR90_RESTART_BACKEND");
	const char *route = getenv("REFFS_ATTR90_RESTART_ROUTE");
	const char *state_dir = getenv("REFFS_ATTR90_RESTART_DIR");
	const char *ino_text = getenv("REFFS_ATTR90_RESTART_INO");
	enum reffs_storage_type type;
	struct super_block *sb;
	struct inode *inode;
	struct cm_ctx *cm = NULL;
	uint64_t ino;
	int ret = 1;

	if (!phase || !backend || !route || !state_dir ||
	    (strcmp(phase, "write") && strcmp(phase, "read")) ||
	    (strcmp(route, "wire") && strcmp(route, "local")))
		return 2;
	if (!strcmp(backend, "posix"))
		type = REFFS_STORAGE_POSIX;
	else if (!strcmp(backend, "rocksdb"))
		type = REFFS_STORAGE_ROCKSDB;
	else
		return 2;
	if (!strcmp(phase, "read")) {
		char *end;

		if (!ino_text)
			return 2;
		errno = 0;
		ino = strtoull(ino_text, &end, 10);
		if (errno || *end)
			return 2;
	}

	nfs4_test_setup();
	sb = super_block_alloc(8939, "/attr90_process", type, state_dir);
	if (!sb)
		goto out_setup;
	if (super_block_dirent_create(sb, NULL, reffs_life_action_birth) != 0)
		goto out_sb;
	inode = inode_alloc(sb, strcmp(phase, "write") ? ino : 0);
	if (!inode)
		goto out_sb;

	if (!strcmp(phase, "write")) {
		struct network_file_handle fh;
		struct dstore ds = { 0 };
		uint32_t bits[3];
		char val[4];

		inode->i_mode = S_IFREG | 0640;
		ino = inode->i_ino;
		fh = (struct network_file_handle){
			.nfh_vers = FILEHANDLE_VERSION_CURR,
			.nfh_sb = sb->sb_id,
			.nfh_ino = ino,
		};
		if (!strcmp(route, "wire")) {
			char *saved_dir;
			nfsstat4 status;

			cm = cm_alloc(1);
			cm_set_inode(cm, inode);
			cm->compound->c_nfs4_client->nc_exchgid_flags =
				EXCHGID4_FLAG_USE_PNFS_MDS;
			set_chunked_attr_args(cm, true, bits, val);
			saved_dir = cm->compound->c_server_state->ss_state_dir;
			cm->compound->c_server_state->ss_state_dir =
				(char *)state_dir;
			status = run_setattr(cm);
			cm->compound->c_server_state->ss_state_dir = saved_dir;
			if (status != NFS4_OK)
				goto out_inode;
		} else {
			if (snprintf(ds.ds_state_dir, sizeof(ds.ds_state_dir),
				     "%s",
				     state_dir) >= (int)sizeof(ds.ds_state_dir))
				goto out_inode;
			if (dstore_ops_local.set_chunked(
				    &ds, (const uint8_t *)&fh, sizeof(fh), true,
				    NULL) != 0)
				goto out_inode;
		}
		if (inode_chunked_state(inode) != INODE_CHUNKED_YES)
			goto out_inode;
		printf("ATTR90_RESTART_WRITE ino=%" PRIu64 " class=YES\n", ino);
		ret = 0;
	} else {
		if (inode_chunked_state(inode) != INODE_CHUNKED_YES)
			goto out_inode;
		cm = cm_alloc(1);
		cm_set_inode(cm, inode);
		if (dispatch_one(cm, OP_ACCESS) != NFS4ERR_NOTSUPP)
			goto out_inode;
		printf("ATTR90_RESTART_READ ino=%" PRIu64
		       " class=YES access=NOTSUPP\n",
		       ino);
		ret = 0;
	}
	fflush(stdout);

out_inode:
	cm_free(cm);
	inode_active_put(inode);
out_sb:
	super_block_drain(sb);
	super_block_release_dirents(sb);
	super_block_put(sb);
	rcu_barrier();
out_setup:
	nfs4_test_teardown();
	return ret;
}

START_TEST(test_attr90_process_helper)
{
	ck_assert_int_eq(attr90_restart_helper(), 0);
}
END_TEST

static int run_attr90_process_helper_suite(void)
{
	Suite *suite = suite_create("attr90 process helper");
	TCase *tc = tcase_create("phase");

	tcase_add_test(tc, test_attr90_process_helper);
	suite_add_tcase(suite, tc);
	return reffs_test_run_suite(suite, NULL, NULL);
}

int main(void)
{
	if (getenv("REFFS_ATTR90_RESTART_PHASE"))
		return run_attr90_process_helper_suite();
	return reffs_test_run_suite(chunk_suite(), NULL, NULL);
}
