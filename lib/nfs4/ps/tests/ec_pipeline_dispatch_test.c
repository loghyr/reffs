/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * Dispatch-hook coverage for the legacy v1 short-circuit and the FFv2
 * requirement to keep CHUNK operations on the integrity-preserving DS path.
 *
 * The counter primitive
 * (ps_listener_record_shortcircuit) in isolation.  This file pins
 * the dispatch decision in ec_pipeline.c: the hook fires only for v1 when
 *   em->em_local && ctx->ctx_pls && ctx->ctx_pls->pls_sc_write_fn
 * (read variant uses pls_sc_read_fn).  Each test builds a synthetic
 * struct ec_context with two mirrors, drives the dispatch via the
 * test-only ec_chunk_write / ec_chunk_read entries (exposed via
 * ec_pipeline_internal.h), and asserts the counter + install-stub
 * + RPC-chokepoint call counts match the expected dispatch
 * decision.
 *
 * The "partial" test is the load-bearing case: mirror 0 is
 * em_local=true (short-circuit), mirror 1 is em_local=false (RPC
 * fallback).  The RPC fallback never reaches the network -- the
 * test strong-overrides mds_compound_send_with_auth (the same
 * chokepoint ps_proxy_pipeline_write_test.c overrides) to return
 * -EIO before any clnt_call.  Both arms are observable: the
 * install stub records its call count; the RPC override records
 * its call count; the counter `pls_shortcircuit_total` reports
 * the per-listener atomic.  Test == 1 short-circuit + 1 RPC.
 */

#include <check.h>
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <rpc/rpc.h>
#include <rpc/auth_unix.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <urcu.h>

#include "reffs/settings.h"
#include "ec_client.h"
#include "ec_pipeline_internal.h"
#include "ffv2_status.h"
#include "chunk_result.h"
#include "nfs4/chunk_checksum.h"
#include "ps_state.h"
#include "reffs/ec.h"

/* ------------------------------------------------------------------ */
/* Strong override of mds_compound_send_with_auth.                     */
/*                                                                     */
/* ds_chunk_write / ds_chunk_read (lib/nfs4/ps/chunk_io.c) build a     */
/* COMPOUND and call mds_compound_send_with_auth as the final RPC      */
/* chokepoint.  The production symbol is __attribute__((weak)) in      */
/* lib/nfs4/client/mds_compound.c specifically so test TUs can         */
/* substitute a recording stub here.  ps_proxy_pipeline_write_test.c   */
/* uses the same pattern.                                              */
/*                                                                     */
/* Returning -EIO (not -ESTALE) makes ec_chunk_write / ec_chunk_read   */
/* exit their retry loop immediately and propagate -EIO without ever   */
/* calling mds_layout_error (which would dereference a fake            */
/* ctx_ms).                                                            */
/* ------------------------------------------------------------------ */

static int g_rpc_send_calls;
static uint32_t g_stripe_write_calls;
static uint32_t g_stripe_layoutget_calls;
static bool g_stripe_stale_first;
static bool g_stripe_stale_after_first;
static bool g_stripe_delay_after_first;
static bool g_stripe_mixed_second;
static bool g_stripe_rollback_reply;
static int g_stripe_rollback_fail_call;
static uint32_t g_stripe_rollback_calls;
static uint32_t g_stripe_rollback_max_calls;
static uint32_t g_stripe_rollback_mirrors[8];
static uint32_t g_stripe_rollback_accepted[8];
static uint64_t g_stripe_rollback_offsets[8];
static uint64_t g_stripe_rollback_cohort;
static bool g_stripe_check_authority;
static bool g_rpc_auth_present;
static bool g_rpc_auth_ffv2;
static uid_t g_rpc_auth_uid;
static gid_t g_rpc_auth_gid;
enum chunk_receipt_case {
	CHUNK_RECEIPT_NONE,
	CHUNK_RECEIPT_GOOD,
	CHUNK_RECEIPT_EMPTY_WRITE,
	CHUNK_RECEIPT_BAD_EMPTY_WRITE_COUNT,
	CHUNK_RECEIPT_ZERO_READ,
	CHUNK_RECEIPT_BAD_ZERO_READ,
	CHUNK_RECEIPT_LIFECYCLE_SHORT,
	CHUNK_RECEIPT_LIFECYCLE_BLOCK_ERROR,
	CHUNK_RECEIPT_LIFECYCLE_NULL_STATUS,
	CHUNK_RECEIPT_TOP_ERROR,
	CHUNK_RECEIPT_TRUNCATED,
	CHUNK_RECEIPT_NULL_ARRAY,
	CHUNK_RECEIPT_SEQUENCE_ERROR,
	CHUNK_RECEIPT_PRIOR_ERROR,
	CHUNK_RECEIPT_WRONG_PRIOR_LABEL,
	CHUNK_RECEIPT_WRONG_LABEL,
	CHUNK_RECEIPT_FINAL_ERROR,
	CHUNK_RECEIPT_RPC_ERROR,
};
static enum chunk_receipt_case g_chunk_receipt_case;
static nfs_opnum4 g_chunk_receipt_op;
static bool g_chunk_write_stateid_seen;
static bool g_chunk_read_stateid_seen;
static bool g_chunk_finalize_stateid_seen;
static bool g_chunk_commit_stateid_seen;
static stateid4 g_chunk_write_stateid;
static stateid4 g_chunk_read_stateid;
static stateid4 g_chunk_finalize_stateid;
static stateid4 g_chunk_commit_stateid;
enum size_reply_case {
	SIZE_REPLY_NONE,
	SIZE_REPLY_GOOD,
	SIZE_REPLY_MISSING,
	SIZE_REPLY_SHORT,
	SIZE_REPLY_PRIOR_ERROR,
	SIZE_REPLY_OP_ERROR,
	SIZE_REPLY_TRUNCATED,
	SIZE_REPLY_RPC_ERROR,
	SIZE_REPLY_CHANGE_GOOD,
	SIZE_REPLY_CHANGE_MISSING,
	SIZE_REPLY_CHANGE_SHORT,
	SIZE_REPLY_CHANGE_PRIOR_ERROR,
	SIZE_REPLY_CHANGE_OP_ERROR,
	SIZE_REPLY_CHANGE_TRUNCATED,
	SIZE_REPLY_CHANGE_RPC_ERROR,
	SIZE_REPLY_CHANGE_EXTRA_MASK,
};
static enum size_reply_case g_size_reply_case;
enum plain_reply_case {
	PLAIN_REPLY_NONE,
	PLAIN_WRITE_GOOD,
	PLAIN_WRITE_SHORT,
	PLAIN_WRITE_WEAK,
	PLAIN_WRITE_ERROR,
	PLAIN_WRITE_MIRRORS,
	PLAIN_WRITE_MIRRORS_FAIL_SECOND,
	PLAIN_READ_FULL,
	PLAIN_READ_SHORT,
	PLAIN_READ_EOF,
	PLAIN_READ_OVERSIZE,
	PLAIN_READ_NULL_DATA,
	PLAIN_READ_BAD_EOF,
	PLAIN_READ_ERROR,
	PLAIN_READ_TRUNCATED,
	PLAIN_RPC_ERROR,
};
static enum plain_reply_case g_plain_reply_case;
static int g_plain_prior_error;
static struct mds_session *g_plain_mirror_sessions[2];
static int g_plain_mirror_write_calls;
static int g_plain_layout_error_calls;
enum mirror_read_case {
	MIRROR_READ_NONE,
	MIRROR_READ_SHORT,
	MIRROR_READ_EOF,
	MIRROR_READ_EARLY_EOF,
	MIRROR_READ_RPC_FAIL,
	MIRROR_READ_ZERO,
	MIRROR_READ_CHANGE,
	MIRROR_READ_ALL_EARLY,
	MIRROR_READ_CHUNK_BOUNDARY,
	MIRROR_READ_FULL_EOF,
	MIRROR_READ_FULL_EOF_CONFLICT,
};
static enum mirror_read_case g_mirror_read_case;
static int g_mirror_read_calls;
static int g_read_layout_error_calls;
enum cleanup_reply_case {
	CLEANUP_REPLY_NONE,
	CLEANUP_REPLY_GOOD,
	CLEANUP_REPLY_TOP_ERROR,
	CLEANUP_REPLY_TRUNCATED,
	CLEANUP_REPLY_PRIOR_ERROR,
	CLEANUP_REPLY_OP_ERROR,
	CLEANUP_REPLY_WRONG_LABEL,
	CLEANUP_REPLY_RPC_ERROR,
};
static enum cleanup_reply_case g_cleanup_reply_case;
static nfs_opnum4 g_cleanup_op;
static uint64_t g_size_change_value = 0x0102030405060708ULL;
static uint64_t g_size_size_value = 0x123456789abcdef0ULL;
static int g_size_calls;
static bool g_size_change_after_first;
static int g_mock_read_status = -1;
static bool g_mock_read_hole_payload_id;
static int g_mock_read_bad_checksum_index = -1;
static bool g_mock_read_legacy_checksum;
static int g_mock_read_op_status = -1;
static int g_mock_read_fail_call = -1;
static int g_mock_compound_status = -1;
static bool g_mock_read_nonzero_hole;
static bool g_mock_replica_payload;
static bool g_mock_replica_diverge;
static bool g_mock_replica_corrupt_second;
static uint32_t g_mock_read_chunk_len = 16;
static uint32_t g_mock_read_chunk_count = 1;
static int g_mock_read_eof_override = -1;
enum read_reply_case {
	READ_REPLY_DEFAULT,
	READ_REPLY_PREFIX,
	READ_REPLY_ZERO_THEN_PREFIX,
	READ_REPLY_ZERO_ALWAYS,
	READ_REPLY_PREFIX_THEN_ZERO_ALWAYS,
	READ_REPLY_EOF_SHORT,
	READ_REPLY_ZERO_EOF,
};
static enum read_reply_case g_read_reply_case;
static uint32_t g_read_calls;
static bool g_rmw_test_mode;
static unsigned int g_rmw_write_calls;
static bool g_rmw_guard_seen;
static unsigned int g_rmw_overlay_calls;
static bool g_rmw_first_write_delay;
static bool g_rmw_write_error;
static uint64_t g_rmw_guard_gens[2];
static unsigned int g_rmw_data_write_calls;
static struct {
	uint64_t offset;
	uint32_t count;
} g_read_requests[8];
static bool g_repair_stateid_seen;
static stateid4 g_repair_stateid;
static uint32_t g_repair_count;
enum write_reply_case {
	WRITE_REPLY_NONE,
	WRITE_REPLY_FULL,
	WRITE_REPLY_SHORT,
	WRITE_REPLY_ARRAY_SHORT,
	WRITE_REPLY_BLOCK_ERROR,
	WRITE_REPLY_MIXED,
	WRITE_REPLY_ALL_FAILED,
	WRITE_REPLY_WRONG_OWNER,
	WRITE_REPLY_ACTIVATED,
	WRITE_REPLY_WEAK_STABLE,
};
static enum write_reply_case g_write_reply_case;

static void mock_layout_error_success(struct mds_compound *mc)
{
	nfs_resop4 *reply;

	mc->mc_res.resarray.resarray_len = 3;
	mc->mc_res.resarray.resarray_val = calloc(3, sizeof(nfs_resop4));
	ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
	reply = mc->mc_res.resarray.resarray_val;
	reply[0].resop = OP_SEQUENCE;
	reply[1].resop = OP_PUTFH;
	reply[2].resop = OP_LAYOUTERROR;
}

int mds_compound_send_with_auth(struct mds_compound *mc, struct mds_session *ms,
				const struct authunix_parms *creds)
{
	g_rpc_send_calls++;
	for (uint32_t i = 0; i < mc->mc_args.argarray.argarray_len; i++)
		if (mc->mc_args.argarray.argarray_val[i].argop == OP_LAYOUTGET)
			g_stripe_layoutget_calls++;
	if (mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_CHUNK_WRITE &&
	    (g_stripe_stale_first || g_stripe_stale_after_first ||
	     g_stripe_delay_after_first)) {
		g_stripe_write_calls++;
		if (g_stripe_stale_first || g_stripe_write_calls > 1) {
			mc->mc_res.status = g_stripe_delay_after_first ?
						    NFS4ERR_DELAY :
						    NFS4ERR_BAD_STATEID;
			return -EREMOTEIO;
		}
	}
	if (g_stripe_mixed_second && mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_CHUNK_WRITE &&
	    ++g_stripe_write_calls == 2)
		g_write_reply_case = WRITE_REPLY_MIXED;
	g_rpc_auth_present = creds != NULL;
	if (creds) {
		g_rpc_auth_ffv2 = creds->aup_machname &&
				  !strcmp(creds->aup_machname, "ffv2");
		g_rpc_auth_uid = creds->aup_uid;
		g_rpc_auth_gid = creds->aup_gid;
	}
	if (g_stripe_rollback_reply && mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_CHUNK_ROLLBACK) {
		CHUNK_ROLLBACK4args *args =
			&mc->mc_args.argarray.argarray_val[2]
				 .nfs_argop4_u.opchunk_rollback;
		nfs_resop4 *reply;
		CHUNK_ROLLBACK4resok *ok;
		uint32_t call = g_stripe_rollback_calls++;

		ck_assert_uint_lt(call, g_stripe_rollback_max_calls);
		ck_assert_uint_eq(args->cra_count, 2);
		ck_assert_uint_gt(args->cra_chunks.cra_chunks_len, 0);
		if (!call)
			g_stripe_rollback_cohort =
				args->cra_chunks.cra_chunks_val[0].co_cohort_id;
		ck_assert_uint_ne(g_stripe_rollback_cohort, 0);
		g_stripe_rollback_accepted[call] =
			args->cra_chunks.cra_chunks_len;
		g_stripe_rollback_offsets[call] = args->cra_offset;
		g_stripe_rollback_mirrors[call] =
			args->cra_chunks.cra_chunks_val[0].co_client_id;
		if (g_stripe_check_authority) {
			uint32_t mirror =
				g_stripe_rollback_mirrors[call] - 0x1234;

			ck_assert_uint_lt(mirror, 2);
			ck_assert_ptr_eq(ms, g_plain_mirror_sessions[mirror]);
			ck_assert_uint_eq(args->cra_stateid.seqid, 17 + mirror);
			ck_assert_uint_eq(
				mc->mc_args.argarray.argarray_val[1]
					.nfs_argop4_u.opputfh.object.nfs_fh4_len,
				1);
			ck_assert_uint_eq((uint8_t)mc->mc_args.argarray
						  .argarray_val[1]
						  .nfs_argop4_u.opputfh.object
						  .nfs_fh4_val[0],
					  mirror ? 0xbb : 0xaa);
			ck_assert_ptr_nonnull(creds);
			ck_assert_uint_eq(creds->aup_uid, 1024 + mirror);
			ck_assert_uint_eq(creds->aup_gid, 1024 + mirror);
		}
		for (uint32_t i = 0; i < args->cra_chunks.cra_chunks_len; i++) {
			ck_assert_uint_eq(
				args->cra_chunks.cra_chunks_val[i].co_cohort_id,
				g_stripe_rollback_cohort);
			ck_assert_uint_eq(
				args->cra_chunks.cra_chunks_val[i].co_id,
				args->cra_offset + i);
		}
		if (g_stripe_rollback_fail_call == (int)g_stripe_rollback_calls)
			return -EIO;
		mc->mc_res.resarray.resarray_len = 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		reply = mc->mc_res.resarray.resarray_val;
		reply[0].resop = OP_SEQUENCE;
		reply[1].resop = OP_PUTFH;
		reply[2].resop = OP_CHUNK_ROLLBACK;
		ok = &reply[2].nfs_resop4_u.opchunk_rollback
			      .CHUNK_ROLLBACK4res_u.crr_resok4;
		ok->crr_chunk_status.crr_chunk_status_len =
			args->cra_chunks.cra_chunks_len;
		ok->crr_chunk_status.crr_chunk_status_val = calloc(
			args->cra_chunks.cra_chunks_len, sizeof(nfsstat4));
		ck_assert_ptr_nonnull(
			ok->crr_chunk_status.crr_chunk_status_val);
		return 0;
	}
	if (mc->mc_args.argarray.argarray_len == 3) {
		nfs_argop4 *op = &mc->mc_args.argarray.argarray_val[2];

		if (op->argop == OP_CHUNK_WRITE) {
			g_chunk_write_stateid =
				op->nfs_argop4_u.opchunk_write.cwa_stateid;
			g_chunk_write_stateid_seen = true;
		} else if (op->argop == OP_CHUNK_READ) {
			g_chunk_read_stateid =
				op->nfs_argop4_u.opchunk_read.cra_stateid;
			g_chunk_read_stateid_seen = true;
		} else if (op->argop == OP_CHUNK_FINALIZE) {
			g_chunk_finalize_stateid =
				op->nfs_argop4_u.opchunk_finalize.cfa_stateid;
			g_chunk_finalize_stateid_seen = true;
		} else if (op->argop == OP_CHUNK_COMMIT) {
			g_chunk_commit_stateid =
				op->nfs_argop4_u.opchunk_commit.cca_stateid;
			g_chunk_commit_stateid_seen = true;
		}
	}
	if (g_rmw_test_mode && mc->mc_args.argarray.argarray_len == 3 &&
	    (mc->mc_args.argarray.argarray_val[2].argop == OP_CHUNK_FINALIZE ||
	     mc->mc_args.argarray.argarray_val[2].argop == OP_CHUNK_COMMIT)) {
		nfs_opnum4 op = mc->mc_args.argarray.argarray_val[2].argop;
		nfs_resop4 *reply;
		uint32_t count;

		mc->mc_res.resarray.resarray_len = 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		reply = mc->mc_res.resarray.resarray_val;
		reply[0].resop = OP_SEQUENCE;
		reply[1].resop = OP_PUTFH;
		reply[2].resop = op;
		if (op == OP_CHUNK_FINALIZE) {
			count = mc->mc_args.argarray.argarray_val[2]
					.nfs_argop4_u.opchunk_finalize
					.cfa_chunks.cfa_chunks_len;
			reply[2].nfs_resop4_u.opchunk_finalize
				.CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				.cfr_status_len = count;
			reply[2].nfs_resop4_u.opchunk_finalize
				.CHUNK_FINALIZE4res_u.cfr_resok4.cfr_status
				.cfr_status_val =
				calloc(count, sizeof(nfsstat4));
			ck_assert_ptr_nonnull(
				reply[2].nfs_resop4_u.opchunk_finalize
					.CHUNK_FINALIZE4res_u.cfr_resok4
					.cfr_status.cfr_status_val);
		} else {
			CHUNK_COMMIT4resok *ok =
				&reply[2].nfs_resop4_u.opchunk_commit
					 .CHUNK_COMMIT4res_u.ccr_resok4;

			count = mc->mc_args.argarray.argarray_val[2]
					.nfs_argop4_u.opchunk_commit.cca_chunks
					.cca_chunks_len;
			ok->ccr_status.ccr_status_len = count;
			ok->ccr_status.ccr_status_val =
				calloc(count, sizeof(nfsstat4));
			ck_assert_ptr_nonnull(ok->ccr_status.ccr_status_val);
			memset(ok->ccr_writeverf, 0x5a, 8);
		}
		return 0;
	}
	if (g_chunk_receipt_case != CHUNK_RECEIPT_NONE &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == g_chunk_receipt_op) {
		nfs_resop4 *reply;

		if (g_chunk_receipt_case == CHUNK_RECEIPT_RPC_ERROR)
			return -EIO;
		if (g_chunk_receipt_case == CHUNK_RECEIPT_TOP_ERROR) {
			mc->mc_res.status = NFS4ERR_IO;
			return 0;
		}
		mc->mc_res.resarray.resarray_len =
			g_chunk_receipt_case == CHUNK_RECEIPT_TRUNCATED ? 2 : 3;
		if (g_chunk_receipt_case == CHUNK_RECEIPT_NULL_ARRAY)
			return 0;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		reply = mc->mc_res.resarray.resarray_val;
		reply[0].resop = OP_SEQUENCE;
		reply[1].resop =
			g_chunk_receipt_case ==
					CHUNK_RECEIPT_WRONG_PRIOR_LABEL ?
				OP_READ :
				OP_PUTFH;
		reply[2].resop = g_chunk_receipt_case ==
						 CHUNK_RECEIPT_WRONG_LABEL ?
					 OP_READ :
					 g_chunk_receipt_op;
		if (g_chunk_receipt_case == CHUNK_RECEIPT_EMPTY_WRITE ||
		    g_chunk_receipt_case ==
			    CHUNK_RECEIPT_BAD_EMPTY_WRITE_COUNT) {
			CHUNK_WRITE4args *request =
				&mc->mc_args.argarray.argarray_val[2]
					 .nfs_argop4_u.opchunk_write;
			CHUNK_WRITE4resok *ok =
				&reply[2].nfs_resop4_u.opchunk_write
					 .CHUNK_WRITE4res_u.cwr_resok4;

			ck_assert_int_eq(g_chunk_receipt_op, OP_CHUNK_WRITE);
			ck_assert_uint_eq(request->cwa_chunks.cwa_chunks_len,
					  0);
			ck_assert_ptr_null(request->cwa_chunks.cwa_chunks_val);
			ck_assert_uint_eq(request->cwa_co_ids.cwa_co_ids_len,
					  0);
			ck_assert_ptr_null(request->cwa_co_ids.cwa_co_ids_val);
			ck_assert_uint_eq(
				request->cwa_checksums.cwa_checksums_len, 0);
			ck_assert_ptr_null(
				request->cwa_checksums.cwa_checksums_val);
			ok->cwr_count =
				g_chunk_receipt_case ==
						CHUNK_RECEIPT_BAD_EMPTY_WRITE_COUNT ?
					1 :
					0;
			ok->cwr_committed = FILE_SYNC4;
		}
		if (g_chunk_receipt_case == CHUNK_RECEIPT_ZERO_READ ||
		    g_chunk_receipt_case == CHUNK_RECEIPT_BAD_ZERO_READ) {
			CHUNK_READ4args *request =
				&mc->mc_args.argarray.argarray_val[2]
					 .nfs_argop4_u.opchunk_read;
			CHUNK_READ4resok *ok =
				&reply[2].nfs_resop4_u.opchunk_read
					 .CHUNK_READ4res_u.crr_resok4;

			ck_assert_int_eq(g_chunk_receipt_op, OP_CHUNK_READ);
			ck_assert_uint_eq(request->cra_count, 0);
			ck_assert(request->cra_offset == UINT64_MAX);
			ok->crr_eof = TRUE;
			if (g_chunk_receipt_case ==
			    CHUNK_RECEIPT_BAD_ZERO_READ) {
				ok->crr_chunks.crr_chunks_len = 1;
				ok->crr_chunks.crr_chunks_val =
					calloc(1, sizeof(read_chunk4));
				ck_assert_ptr_nonnull(
					ok->crr_chunks.crr_chunks_val);
			}
		}
		if (g_chunk_receipt_case == CHUNK_RECEIPT_GOOD ||
		    g_chunk_receipt_case == CHUNK_RECEIPT_LIFECYCLE_SHORT ||
		    g_chunk_receipt_case ==
			    CHUNK_RECEIPT_LIFECYCLE_BLOCK_ERROR ||
		    g_chunk_receipt_case ==
			    CHUNK_RECEIPT_LIFECYCLE_NULL_STATUS) {
			uint32_t count;
			nfsstat4 *statuses;
			uint32_t *length;

			if (g_chunk_receipt_op == OP_CHUNK_FINALIZE) {
				count = mc->mc_args.argarray.argarray_val[2]
						.nfs_argop4_u.opchunk_finalize
						.cfa_chunks.cfa_chunks_len;
				length = &reply[2].nfs_resop4_u.opchunk_finalize
						  .CHUNK_FINALIZE4res_u
						  .cfr_resok4.cfr_status
						  .cfr_status_len;
			} else if (g_chunk_receipt_op == OP_CHUNK_COMMIT) {
				count = mc->mc_args.argarray.argarray_val[2]
						.nfs_argop4_u.opchunk_commit
						.cca_chunks.cca_chunks_len;
				length = &reply[2].nfs_resop4_u.opchunk_commit
						  .CHUNK_COMMIT4res_u.ccr_resok4
						  .ccr_status.ccr_status_len;
			} else if (g_chunk_receipt_op == OP_CHUNK_ROLLBACK) {
				CHUNK_ROLLBACK4args *args =
					&mc->mc_args.argarray.argarray_val[2]
						 .nfs_argop4_u.opchunk_rollback;

				ck_assert_uint_eq(args->cra_offset, 7);
				ck_assert_uint_eq(args->cra_count, 3);
				ck_assert_uint_eq(
					args->cra_chunks.cra_chunks_len, 2);
				ck_assert_uint_eq(args->cra_chunks
							  .cra_chunks_val[0]
							  .co_cohort_id,
						  21);
				ck_assert_uint_eq(args->cra_chunks
							  .cra_chunks_val[0]
							  .co_client_id,
						  17);
				ck_assert_uint_eq(
					args->cra_chunks.cra_chunks_val[0].co_id,
					100);
				ck_assert_uint_eq(
					args->cra_chunks.cra_chunks_val[1].co_id,
					102);
				count = args->cra_chunks.cra_chunks_len;
				length = &reply[2].nfs_resop4_u.opchunk_rollback
						  .CHUNK_ROLLBACK4res_u
						  .crr_resok4.crr_chunk_status
						  .crr_chunk_status_len;
			} else {
				count = 0;
				length = NULL;
			}
			if (length) {
				*length =
					g_chunk_receipt_case ==
							CHUNK_RECEIPT_LIFECYCLE_SHORT ?
						count - 1 :
						count;
				statuses =
					g_chunk_receipt_case ==
							CHUNK_RECEIPT_LIFECYCLE_NULL_STATUS ?
						NULL :
						calloc(count, sizeof(nfsstat4));
				if (count &&
				    g_chunk_receipt_case !=
					    CHUNK_RECEIPT_LIFECYCLE_NULL_STATUS)
					ck_assert_ptr_nonnull(statuses);
				if (g_chunk_receipt_op == OP_CHUNK_FINALIZE)
					reply[2].nfs_resop4_u.opchunk_finalize
						.CHUNK_FINALIZE4res_u.cfr_resok4
						.cfr_status.cfr_status_val =
						statuses;
				else if (g_chunk_receipt_op == OP_CHUNK_COMMIT)
					reply[2].nfs_resop4_u.opchunk_commit
						.CHUNK_COMMIT4res_u.ccr_resok4
						.ccr_status.ccr_status_val =
						statuses;
				else
					reply[2].nfs_resop4_u.opchunk_rollback
						.CHUNK_ROLLBACK4res_u.crr_resok4
						.crr_chunk_status
						.crr_chunk_status_val =
						statuses;
				if (g_chunk_receipt_op == OP_CHUNK_COMMIT)
					memset(reply[2].nfs_resop4_u
						       .opchunk_commit
						       .CHUNK_COMMIT4res_u
						       .ccr_resok4.ccr_writeverf,
					       0x5a, 8);
				if (statuses &&
				    g_chunk_receipt_case ==
					    CHUNK_RECEIPT_LIFECYCLE_BLOCK_ERROR)
					statuses[count - 1] = NFS4ERR_INVAL;
			}
		}
		if (g_chunk_receipt_case == CHUNK_RECEIPT_SEQUENCE_ERROR)
			reply[0].nfs_resop4_u.opsequence.sr_status = NFS4ERR_IO;
		if (g_chunk_receipt_case == CHUNK_RECEIPT_PRIOR_ERROR)
			reply[1].nfs_resop4_u.opputfh.status = NFS4ERR_IO;
		if (g_chunk_receipt_case == CHUNK_RECEIPT_FINAL_ERROR) {
			switch (g_chunk_receipt_op) {
			case OP_CHUNK_WRITE:
				reply[2].nfs_resop4_u.opchunk_write.cwr_status =
					NFS4ERR_IO;
				break;
			case OP_CHUNK_WRITE_REPAIR:
				reply[2].nfs_resop4_u.opchunk_write_repair
					.cwrr_status = NFS4ERR_IO;
				break;
			case OP_CHUNK_READ:
				reply[2].nfs_resop4_u.opchunk_read.crr_status =
					NFS4ERR_IO;
				break;
			case OP_CHUNK_FINALIZE:
				reply[2].nfs_resop4_u.opchunk_finalize
					.cfr_status = NFS4ERR_IO;
				break;
			case OP_CHUNK_COMMIT:
				reply[2].nfs_resop4_u.opchunk_commit.ccr_status =
					NFS4ERR_IO;
				break;
			case OP_CHUNK_ROLLBACK:
				reply[2].nfs_resop4_u.opchunk_rollback
					.crr_status = NFS4ERR_IO;
				break;
			default:
				ck_abort_msg(
					"unexpected CHUNK receipt operation");
			}
		}
		return 0;
	}
	if (g_cleanup_reply_case != CLEANUP_REPLY_NONE &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == g_cleanup_op) {
		nfs_resop4 *reply;

		ck_assert_int_eq(mc->mc_args.argarray.argarray_val[0].argop,
				 OP_SEQUENCE);
		ck_assert_int_eq(mc->mc_args.argarray.argarray_val[1].argop,
				 OP_PUTFH);
		if (g_cleanup_reply_case == CLEANUP_REPLY_RPC_ERROR)
			return -EIO;
		if (g_cleanup_reply_case == CLEANUP_REPLY_TOP_ERROR) {
			mc->mc_res.status = NFS4ERR_IO;
			return 0;
		}
		mc->mc_res.resarray.resarray_len =
			g_cleanup_reply_case == CLEANUP_REPLY_TRUNCATED ? 2 : 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		mc->mc_res.resarray.resarray_val[0].resop = OP_SEQUENCE;
		mc->mc_res.resarray.resarray_val[1].resop = OP_PUTFH;
		if (g_cleanup_reply_case == CLEANUP_REPLY_PRIOR_ERROR)
			mc->mc_res.resarray.resarray_val[1]
				.nfs_resop4_u.opputfh.status = NFS4ERR_IO;
		reply = &mc->mc_res.resarray.resarray_val[2];
		reply->resop = g_cleanup_reply_case ==
					       CLEANUP_REPLY_WRONG_LABEL ?
				       OP_READ :
				       g_cleanup_op;
		if (g_cleanup_reply_case == CLEANUP_REPLY_OP_ERROR) {
			if (g_cleanup_op == OP_CLOSE)
				reply->nfs_resop4_u.opclose.status = NFS4ERR_IO;
			else if (g_cleanup_op == OP_LAYOUTERROR)
				reply->nfs_resop4_u.oplayouterror.ler_status =
					NFS4ERR_IO;
			else
				reply->nfs_resop4_u.oplayoutreturn.lorr_status =
					NFS4ERR_IO;
		}
		return 0;
	}
	if (g_mirror_read_case != MIRROR_READ_NONE &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_LAYOUTERROR) {
		LAYOUTERROR4args *args = &mc->mc_args.argarray.argarray_val[2]
						  .nfs_argop4_u.oplayouterror;

		ck_assert_uint_eq(args->lea_errors.lea_errors_len, 1);
		ck_assert_int_eq(args->lea_errors.lea_errors_val[0].de_opnum,
				 OP_READ);
		g_read_layout_error_calls++;
		mock_layout_error_success(mc);
		return 0;
	}
	if (g_plain_reply_case == PLAIN_WRITE_MIRRORS_FAIL_SECOND &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_LAYOUTERROR) {
		LAYOUTERROR4args *args = &mc->mc_args.argarray.argarray_val[2]
						  .nfs_argop4_u.oplayouterror;

		ck_assert_uint_eq(args->lea_errors.lea_errors_len, 1);
		ck_assert_int_eq(
			args->lea_errors.lea_errors_val[0].de_deviceid[0],
			0x61);
		ck_assert_int_eq(args->lea_errors.lea_errors_val[0].de_status,
				 NFS4ERR_IO);
		ck_assert_int_eq(args->lea_errors.lea_errors_val[0].de_opnum,
				 OP_WRITE);
		g_plain_layout_error_calls++;
		mock_layout_error_success(mc);
		return 0;
	}
	if (g_size_reply_case != SIZE_REPLY_NONE &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_GETATTR) {
		nfs_argop4 *request;
		nfs_resop4 *reply;
		GETATTR4resok *ok;
		bool change = g_size_reply_case >= SIZE_REPLY_CHANGE_GOOD;
		uint64_t change_value =
			g_size_change_value +
			(g_size_change_after_first && g_size_calls > 0);
		uint32_t words[4] = {
			htonl((uint32_t)(change_value >> 32)),
			htonl((uint32_t)change_value),
			htonl((uint32_t)(g_size_size_value >> 32)),
			htonl((uint32_t)g_size_size_value),
		};
		uint32_t mask = (1U << FATTR4_SIZE) |
				(change ? 1U << FATTR4_CHANGE : 0);

		g_size_calls++;

		ck_assert_uint_eq(mc->mc_args.argarray.argarray_len, 3);
		ck_assert_int_eq(mc->mc_args.argarray.argarray_val[1].argop,
				 OP_PUTFH);
		ck_assert_uint_eq(
			mc->mc_args.argarray.argarray_val[1]
				.nfs_argop4_u.opputfh.object.nfs_fh4_len,
			1);
		ck_assert_int_eq(
			mc->mc_args.argarray.argarray_val[1]
				.nfs_argop4_u.opputfh.object.nfs_fh4_val[0],
			0x5A);
		request = &mc->mc_args.argarray.argarray_val[2];
		ck_assert_int_eq(request->argop, OP_GETATTR);
		ck_assert_uint_eq(
			request->nfs_argop4_u.opgetattr.attr_request.bitmap4_len,
			1);
		ck_assert_uint_eq(request->nfs_argop4_u.opgetattr.attr_request
					  .bitmap4_val[0],
				  mask);
		if (g_size_reply_case == SIZE_REPLY_RPC_ERROR ||
		    g_size_reply_case == SIZE_REPLY_CHANGE_RPC_ERROR)
			return -EIO;
		mc->mc_res.resarray.resarray_len =
			g_size_reply_case == SIZE_REPLY_TRUNCATED ||
					g_size_reply_case ==
						SIZE_REPLY_CHANGE_TRUNCATED ?
				2 :
				3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		mc->mc_res.resarray.resarray_val[0].resop = OP_SEQUENCE;
		mc->mc_res.resarray.resarray_val[1].resop = OP_PUTFH;
		if (g_size_reply_case == SIZE_REPLY_PRIOR_ERROR ||
		    g_size_reply_case == SIZE_REPLY_CHANGE_PRIOR_ERROR)
			mc->mc_res.resarray.resarray_val[1]
				.nfs_resop4_u.opputfh.status = NFS4ERR_IO;
		reply = &mc->mc_res.resarray.resarray_val[2];
		reply->resop = OP_GETATTR;
		reply->nfs_resop4_u.opgetattr.status =
			g_size_reply_case == SIZE_REPLY_OP_ERROR ||
					g_size_reply_case ==
						SIZE_REPLY_CHANGE_OP_ERROR ?
				NFS4ERR_IO :
				NFS4_OK;
		if (g_size_reply_case == SIZE_REPLY_OP_ERROR ||
		    g_size_reply_case == SIZE_REPLY_TRUNCATED ||
		    g_size_reply_case == SIZE_REPLY_CHANGE_OP_ERROR ||
		    g_size_reply_case == SIZE_REPLY_CHANGE_TRUNCATED)
			return 0;
		ok = &reply->nfs_resop4_u.opgetattr.GETATTR4res_u.resok4;
		ok->obj_attributes.attrmask.bitmap4_len = 1;
		ok->obj_attributes.attrmask.bitmap4_val =
			calloc(1, sizeof(uint32_t));
		ck_assert_ptr_nonnull(ok->obj_attributes.attrmask.bitmap4_val);
		ok->obj_attributes.attrmask.bitmap4_val[0] =
			g_size_reply_case == SIZE_REPLY_MISSING ||
					g_size_reply_case ==
						SIZE_REPLY_CHANGE_MISSING ?
				0 :
			g_size_reply_case == SIZE_REPLY_CHANGE_EXTRA_MASK ?
				mask | 1U << FATTR4_TYPE :
				mask;
		ok->obj_attributes.attr_vals.attrlist4_len =
			g_size_reply_case == SIZE_REPLY_SHORT ||
					g_size_reply_case ==
						SIZE_REPLY_CHANGE_SHORT ?
				4 :
			change ? 16 :
				 8;
		ok->obj_attributes.attr_vals.attrlist4_val =
			calloc(change ? 16 : 8, 1);
		ck_assert_ptr_nonnull(
			ok->obj_attributes.attr_vals.attrlist4_val);
		memcpy(ok->obj_attributes.attr_vals.attrlist4_val,
		       change ? words : words + 2, change ? 16 : 8);
		return 0;
	}
	if (g_mirror_read_case != MIRROR_READ_NONE &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop == OP_READ) {
		int idx = ms == g_plain_mirror_sessions[0] ? 0 : 1;
		READ4args *args = &mc->mc_args.argarray.argarray_val[2]
					   .nfs_argop4_u.opread;
		uint32_t got = 4;
		bool eof = false;
		READ4resok *ok;

		ck_assert_ptr_eq(ms, g_plain_mirror_sessions[idx]);
		ck_assert_int_eq(
			mc->mc_args.argarray.argarray_val[1]
				.nfs_argop4_u.opputfh.object.nfs_fh4_val[0],
			0x50 + idx);
		ck_assert_uint_eq(args->stateid.seqid, idx ? 0 : 0x1234);
		if (idx) {
			ck_assert_ptr_nonnull(creds);
			ck_assert_uint_eq(creds->aup_uid, 1025);
			ck_assert_uint_eq(creds->aup_gid, 1025);
		} else {
			ck_assert_ptr_null(creds);
		}
		ck_assert(args->offset ==
			  (g_mirror_read_case == MIRROR_READ_SHORT &&
					   g_mirror_read_calls == 1 ?
				   2 :
			   g_mirror_read_case == MIRROR_READ_CHUNK_BOUNDARY &&
					   g_mirror_read_calls == 1 ?
				   4096 :
				   0));
		ck_assert_uint_eq(
			args->count,
			g_mirror_read_case == MIRROR_READ_SHORT &&
					g_mirror_read_calls == 1 ?
				2 :
			g_mirror_read_case == MIRROR_READ_CHUNK_BOUNDARY &&
					g_mirror_read_calls == 0 ?
				4096 :
				4);
		g_mirror_read_calls++;
		if (g_mirror_read_case == MIRROR_READ_RPC_FAIL && !idx)
			return -EIO;
		if (g_mirror_read_case == MIRROR_READ_SHORT)
			got = 2;
		if (g_mirror_read_case == MIRROR_READ_CHUNK_BOUNDARY &&
		    g_mirror_read_calls == 1)
			got = 4096;
		if (g_mirror_read_case == MIRROR_READ_ZERO && !idx)
			got = 0;
		if (g_mirror_read_case == MIRROR_READ_EOF ||
		    g_mirror_read_case == MIRROR_READ_CHANGE ||
		    g_mirror_read_case == MIRROR_READ_ALL_EARLY ||
		    (g_mirror_read_case == MIRROR_READ_EARLY_EOF && !idx)) {
			got = 2;
			eof = true;
		}
		if (g_mirror_read_case == MIRROR_READ_FULL_EOF ||
		    g_mirror_read_case == MIRROR_READ_FULL_EOF_CONFLICT) {
			got = g_mirror_read_case == MIRROR_READ_FULL_EOF_CONFLICT &&
					      idx ?
				      2 :
				      4;
			eof = true;
		}
		mc->mc_res.resarray.resarray_len = 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		mc->mc_res.resarray.resarray_val[0].resop = OP_SEQUENCE;
		mc->mc_res.resarray.resarray_val[1].resop = OP_PUTFH;
		mc->mc_res.resarray.resarray_val[2].resop = OP_READ;
		ok = &mc->mc_res.resarray.resarray_val[2]
			      .nfs_resop4_u.opread.READ4res_u.resok4;
		ok->data.data_len = got;
		if (got) {
			ok->data.data_val = calloc(got, 1);
			ck_assert_ptr_nonnull(ok->data.data_val);
			memset(ok->data.data_val, 0x41 + idx, got);
		}
		ok->eof = eof;
		return 0;
	}
	if (g_plain_reply_case != PLAIN_REPLY_NONE) {
		nfs_argop4 *request;
		nfs_resop4 *reply;
		bool mirror_write = g_plain_reply_case == PLAIN_WRITE_MIRRORS ||
				    g_plain_reply_case ==
					    PLAIN_WRITE_MIRRORS_FAIL_SECOND;
		bool write = g_plain_reply_case >= PLAIN_WRITE_GOOD &&
			     g_plain_reply_case <=
				     PLAIN_WRITE_MIRRORS_FAIL_SECOND;

		ck_assert_uint_eq(mc->mc_args.argarray.argarray_len, 3);
		request = &mc->mc_args.argarray.argarray_val[2];
		ck_assert_int_eq(mc->mc_args.argarray.argarray_val[1].argop,
				 OP_PUTFH);
		ck_assert_uint_eq(
			mc->mc_args.argarray.argarray_val[1]
				.nfs_argop4_u.opputfh.object.nfs_fh4_len,
			1);
		ck_assert_int_eq(
			mc->mc_args.argarray.argarray_val[1]
				.nfs_argop4_u.opputfh.object.nfs_fh4_val[0],
			mirror_write ? 0x50 + g_plain_mirror_write_calls % 2 :
				       0x5A);
		ck_assert_int_eq(request->argop, write ? OP_WRITE : OP_READ);
		if (write) {
			WRITE4args *wa = &request->nfs_argop4_u.opwrite;

			ck_assert_uint_eq(
				wa->stateid.seqid,
				mirror_write && g_plain_mirror_write_calls % 2 ?
					0 :
					0x1234);
			ck_assert(
				wa->offset ==
				(mirror_write ?
					 (uint64_t)(g_plain_mirror_write_calls /
						    2) *
						 4096 :
					 17));
			ck_assert_uint_eq(wa->stable, FILE_SYNC4);
			ck_assert_uint_eq(
				wa->data.data_len,
				mirror_write && g_plain_mirror_write_calls < 2 ?
					4096 :
					4);
			ck_assert_int_eq(
				wa->data.data_val[0],
				mirror_write ?
					0x31 + (g_plain_mirror_write_calls /
						2) % 2 :
					0x31);
			if (mirror_write) {
				if (g_plain_mirror_write_calls % 2 == 0)
					ck_assert_ptr_null(creds);
				else {
					ck_assert_ptr_nonnull(creds);
					ck_assert_uint_eq(creds->aup_uid, 1025);
					ck_assert_uint_eq(creds->aup_gid, 1025);
					ck_assert_uint_eq(creds->aup_len, 0);
				}
				ck_assert_ptr_eq(
					ms,
					g_plain_mirror_sessions
						[g_plain_mirror_write_calls %
						 2]);
				g_plain_mirror_write_calls++;
			}
		} else {
			READ4args *ra = &request->nfs_argop4_u.opread;

			ck_assert_uint_eq(ra->stateid.seqid, 0x1234);
			ck_assert(ra->offset == 17);
			ck_assert_uint_eq(ra->count, 4);
		}
		if (g_plain_reply_case == PLAIN_RPC_ERROR)
			return -EIO;
		mc->mc_res.resarray.resarray_len =
			g_plain_reply_case == PLAIN_READ_TRUNCATED ? 2 : 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		mc->mc_res.resarray.resarray_val[0].resop = OP_SEQUENCE;
		mc->mc_res.resarray.resarray_val[1].resop = OP_PUTFH;
		if (g_plain_prior_error == 1)
			mc->mc_res.resarray.resarray_val[0]
				.nfs_resop4_u.opsequence.sr_status = NFS4ERR_IO;
		if (g_plain_prior_error == 2)
			mc->mc_res.resarray.resarray_val[1]
				.nfs_resop4_u.opputfh.status = NFS4ERR_IO;
		reply = &mc->mc_res.resarray.resarray_val[2];
		reply->resop = request->argop;
		if (write) {
			WRITE4res *wr = &reply->nfs_resop4_u.opwrite;

			wr->status =
				g_plain_reply_case == PLAIN_WRITE_ERROR ||
						(g_plain_reply_case ==
							 PLAIN_WRITE_MIRRORS_FAIL_SECOND &&
						 g_plain_mirror_write_calls ==
							 2) ?
					NFS4ERR_IO :
					NFS4_OK;
			wr->WRITE4res_u.resok4.count =
				g_plain_reply_case == PLAIN_WRITE_SHORT ? 3 :
				mirror_write ? request->nfs_argop4_u.opwrite
						       .data.data_len :
					       4;
			wr->WRITE4res_u.resok4.committed =
				g_plain_reply_case == PLAIN_WRITE_WEAK ?
					UNSTABLE4 :
					FILE_SYNC4;
		} else {
			READ4res *rr = &reply->nfs_resop4_u.opread;
			READ4resok *ok = &rr->READ4res_u.resok4;

			rr->status = g_plain_reply_case == PLAIN_READ_ERROR ?
					     NFS4ERR_IO :
					     NFS4_OK;
			if (rr->status != NFS4_OK ||
			    g_plain_reply_case == PLAIN_READ_TRUNCATED)
				return 0;
			ok->data.data_len =
				g_plain_reply_case == PLAIN_READ_OVERSIZE ? 5 :
				g_plain_reply_case == PLAIN_READ_FULL	  ? 4 :
									    2;
			if (g_plain_reply_case != PLAIN_READ_NULL_DATA) {
				ok->data.data_val =
					calloc(ok->data.data_len, 1);
				ck_assert_ptr_nonnull(ok->data.data_val);
				memset(ok->data.data_val, 0x42,
				       ok->data.data_len);
			}
			ok->eof = g_plain_reply_case == PLAIN_READ_BAD_EOF ?
					  2 :
					  g_plain_reply_case == PLAIN_READ_EOF;
		}
		return 0;
	}
	if (g_write_reply_case != WRITE_REPLY_NONE &&
	    mc->mc_args.argarray.argarray_len == 3 &&
	    (mc->mc_args.argarray.argarray_val[2].argop == OP_CHUNK_WRITE ||
	     mc->mc_args.argarray.argarray_val[2].argop ==
		     OP_CHUNK_WRITE_REPAIR)) {
		nfs_argop4 *request = &mc->mc_args.argarray.argarray_val[2];
		bool repair = request->argop == OP_CHUNK_WRITE_REPAIR;
		uint32_t count;
		nfs_resop4 *reply;

		if (request->argop != OP_CHUNK_WRITE && !repair)
			return -EIO;
		count = repair ? request->nfs_argop4_u.opchunk_write_repair
					 .cwra_co_ids.cwra_co_ids_len :
				 request->nfs_argop4_u.opchunk_write.cwa_co_ids
					 .cwa_co_ids_len;
		mc->mc_res.resarray.resarray_len = 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		mc->mc_res.resarray.resarray_val[0].resop = OP_SEQUENCE;
		mc->mc_res.resarray.resarray_val[1].resop = OP_PUTFH;
		reply = &mc->mc_res.resarray.resarray_val[2];
		reply->resop = request->argop;
		if (repair) {
			CHUNK_WRITE_REPAIR4args *args =
				&request->nfs_argop4_u.opchunk_write_repair;
			CHUNK_WRITE_REPAIR4resok *ok =
				&reply->nfs_resop4_u.opchunk_write_repair
					 .CHUNK_WRITE_REPAIR4res_u.cwrr_resok4;

			ok->cwrr_count = g_write_reply_case ==
							 WRITE_REPLY_SHORT ?
						 count - 1 :
						 count;
			ok->cwrr_committed =
				g_write_reply_case == WRITE_REPLY_WEAK_STABLE ?
					UNSTABLE4 :
					FILE_SYNC4;
			ok->cwrr_block_status.cwrr_block_status_len =
				g_write_reply_case == WRITE_REPLY_ARRAY_SHORT ?
					count - 1 :
					count;
			ok->cwrr_block_status.cwrr_block_status_val =
				calloc(count, sizeof(nfsstat4));
			ck_assert_ptr_nonnull(
				ok->cwrr_block_status.cwrr_block_status_val);
			ok->cwrr_owners.cwrr_owners_len = count;
			ok->cwrr_owners.cwrr_owners_val =
				calloc(count, sizeof(chunk_owner4));
			ck_assert_ptr_nonnull(ok->cwrr_owners.cwrr_owners_val);
			for (uint32_t i = 0; i < count; i++) {
				ok->cwrr_owners
					.cwrr_owners_val[i] = (chunk_owner4){
					.co_cohort_id = args->cwra_cohort_id,
					.co_client_id = args->cwra_client_id,
					.co_id = args->cwra_co_ids
							 .cwra_co_ids_val[i],
				};
			}
			if (g_write_reply_case == WRITE_REPLY_BLOCK_ERROR)
				ok->cwrr_block_status
					.cwrr_block_status_val[count - 1] =
					NFS4ERR_DELAY;
			if (g_write_reply_case == WRITE_REPLY_WRONG_OWNER)
				ok->cwrr_owners.cwrr_owners_val[count - 1]
					.co_id++;
		} else {
			CHUNK_WRITE4args *args =
				&request->nfs_argop4_u.opchunk_write;
			CHUNK_WRITE4resok *ok =
				&reply->nfs_resop4_u.opchunk_write
					 .CHUNK_WRITE4res_u.cwr_resok4;
			if (g_rmw_test_mode) {
				g_rmw_write_calls++;
				if (args->cwa_client_id == 0x1234) {
					ck_assert(args->cwa_guard.cwg_check);
					ck_assert(g_rmw_data_write_calls < 2);
					g_rmw_guard_gens[g_rmw_data_write_calls++] =
						args->cwa_guard
							.write_chunk_guard4_u
							.cwg_guard.cg_gen_id;
					ck_assert_uint_eq(
						(uint8_t)args->cwa_chunks
							.cwa_chunks_val[5],
						0xab);
					g_rmw_guard_seen = true;
				} else {
					ck_assert(!args->cwa_guard.cwg_check);
				}
			}
			if (g_rmw_first_write_delay &&
			    args->cwa_client_id == 0x1234 &&
			    g_rmw_data_write_calls == 1) {
				reply->nfs_resop4_u.opchunk_write.cwr_status =
					NFS4ERR_DELAY;
				return 0;
			}
			if (g_rmw_write_error &&
			    args->cwa_client_id == 0x1234) {
				reply->nfs_resop4_u.opchunk_write.cwr_status =
					NFS4ERR_IO;
				return 0;
			}

			ok->cwr_count =
				g_write_reply_case == WRITE_REPLY_SHORT ||
						g_write_reply_case ==
							WRITE_REPLY_MIXED ?
					count - 1 :
				g_write_reply_case == WRITE_REPLY_ALL_FAILED ?
					0 :
					count;
			ok->cwr_committed =
				g_write_reply_case == WRITE_REPLY_WEAK_STABLE ?
					UNSTABLE4 :
					FILE_SYNC4;
			memset(ok->cwr_writeverf, 0x5a,
			       sizeof(ok->cwr_writeverf));
			ok->cwr_block_status.cwr_block_status_len =
				g_write_reply_case == WRITE_REPLY_ARRAY_SHORT ?
					count - 1 :
					count;
			ok->cwr_block_status.cwr_block_status_val =
				calloc(count, sizeof(nfsstat4));
			ok->cwr_block_activated.cwr_block_activated_len = count;
			ok->cwr_block_activated.cwr_block_activated_val =
				calloc(count, sizeof(bool_t));
			ok->cwr_owners.cwr_owners_len = count;
			ok->cwr_owners.cwr_owners_val =
				calloc(count, sizeof(chunk_owner4));
			ck_assert_ptr_nonnull(
				ok->cwr_block_status.cwr_block_status_val);
			ck_assert_ptr_nonnull(
				ok->cwr_block_activated.cwr_block_activated_val);
			ck_assert_ptr_nonnull(ok->cwr_owners.cwr_owners_val);
			for (uint32_t i = 0; i < count; i++) {
				ok->cwr_owners
					.cwr_owners_val[i] = (chunk_owner4){
					.co_cohort_id = args->cwa_cohort_id,
					.co_client_id = args->cwa_client_id,
					.co_id = args->cwa_co_ids
							 .cwa_co_ids_val[i],
				};
			}
			if (g_write_reply_case == WRITE_REPLY_BLOCK_ERROR)
				ok->cwr_block_status
					.cwr_block_status_val[count - 1] =
					NFS4ERR_DELAY;
			if (g_write_reply_case == WRITE_REPLY_MIXED)
				ok->cwr_block_status
					.cwr_block_status_val[count - 1] =
					NFS4ERR_DELAY;
			if (g_write_reply_case == WRITE_REPLY_ALL_FAILED)
				for (uint32_t i = 0; i < count; i++)
					ok->cwr_block_status
						.cwr_block_status_val[i] =
						NFS4ERR_DELAY;
			if (g_write_reply_case == WRITE_REPLY_WRONG_OWNER)
				ok->cwr_owners.cwr_owners_val[count - 1].co_id++;
			if (g_write_reply_case == WRITE_REPLY_ACTIVATED)
				ok->cwr_block_activated
					.cwr_block_activated_val[count - 1] =
					TRUE;
		}
		return 0;
	}
	if (mc->mc_args.argarray.argarray_len == 3 &&
	    mc->mc_args.argarray.argarray_val[2].argop ==
		    OP_CHUNK_WRITE_REPAIR) {
		g_repair_stateid =
			mc->mc_args.argarray.argarray_val[2]
				.nfs_argop4_u.opchunk_write_repair.cwra_stateid;
		g_repair_count = mc->mc_args.argarray.argarray_val[2]
					 .nfs_argop4_u.opchunk_write_repair
					 .cwra_co_ids.cwra_co_ids_len;
		g_repair_stateid_seen = true;
		return -EIO;
	}
	if (g_mock_compound_status >= 0) {
		mc->mc_res.status = (nfsstat4)g_mock_compound_status;
		return -EREMOTEIO;
	}
	if (g_mock_read_status >= 0 || g_mock_read_op_status >= 0) {
		CHUNK_READ4args *request = &mc->mc_args.argarray.argarray_val[2]
						    .nfs_argop4_u.opchunk_read;
		uint32_t call = g_read_calls++;
		uint32_t reply_count = g_mock_read_chunk_count;
		uint32_t reply_last_len = g_mock_read_chunk_len;

		ck_assert(call < 8);
		g_read_requests[call].offset = request->cra_offset;
		g_read_requests[call].count = request->cra_count;
		if (g_read_reply_case == READ_REPLY_ZERO_ALWAYS ||
		    g_read_reply_case == READ_REPLY_ZERO_EOF ||
		    (g_read_reply_case == READ_REPLY_PREFIX_THEN_ZERO_ALWAYS &&
		     call) ||
		    (g_read_reply_case == READ_REPLY_ZERO_THEN_PREFIX && !call))
			reply_count = 0;
		else if (g_read_reply_case != READ_REPLY_DEFAULT) {
			reply_count = 1;
			reply_last_len =
				g_read_reply_case == READ_REPLY_PREFIX &&
						call == 1 ?
					8 :
				g_read_reply_case == READ_REPLY_ZERO_THEN_PREFIX &&
						call == 2 ?
					8 :
					16;
		}
		mc->mc_res.resarray.resarray_len = 3;
		mc->mc_res.resarray.resarray_val =
			calloc(3, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
		nfs_resop4 *ops = mc->mc_res.resarray.resarray_val;
		ops[0].resop = OP_SEQUENCE;
		ops[1].resop = OP_PUTFH;
		ops[2].resop = OP_CHUNK_READ;
		if ((int)call == g_mock_read_fail_call) {
			ops[2].nfs_resop4_u.opchunk_read.crr_status =
				NFS4ERR_IO;
			return 0;
		}
		if (g_mock_read_op_status >= 0) {
			ops[2].nfs_resop4_u.opchunk_read.crr_status =
				(nfsstat4)g_mock_read_op_status;
			return 0;
		}
		CHUNK_READ4resok *ok = &ops[2].nfs_resop4_u.opchunk_read
						.CHUNK_READ4res_u.crr_resok4;
		ok->crr_eof = g_read_reply_case == READ_REPLY_EOF_SHORT ||
			      g_read_reply_case == READ_REPLY_ZERO_EOF ||
			      (g_read_reply_case != READ_REPLY_DEFAULT &&
			       reply_count && reply_last_len == 8);
		if (g_mock_read_eof_override >= 0)
			ok->crr_eof = g_mock_read_eof_override;
		ok->crr_chunks.crr_chunks_len = reply_count;
		if (reply_count) {
			ok->crr_chunks.crr_chunks_val =
				calloc(reply_count, sizeof(read_chunk4));
			ck_assert_ptr_nonnull(ok->crr_chunks.crr_chunks_val);
		}
		for (uint32_t i = 0; i < reply_count; i++) {
			read_chunk4 *chunk = &ok->crr_chunks.crr_chunks_val[i];
			uint32_t len = i + 1 == reply_count ? reply_last_len :
							      16;

			chunk->cr_status = (nfsstat4)g_mock_read_status;
			if (g_rmw_test_mode) {
				chunk->cr_guard.cg_gen_id = 0x1234 + call / 2;
				chunk->cr_guard.cg_client_id = 0x1234;
			}
			if (chunk->cr_status == NFS4ERR_PAYLOAD_LOST)
				continue;
			if (chunk->cr_status == NFS4ERR_NOENT &&
			    g_mock_read_hole_payload_id)
				chunk->cr_payload_id = 1;
			chunk->cr_effective_len = len;
			chunk->cr_chunk.cr_chunk_len = len;
			chunk->cr_chunk.cr_chunk_val = calloc(1, len);
			ck_assert_ptr_nonnull(chunk->cr_chunk.cr_chunk_val);
			if (g_read_reply_case != READ_REPLY_DEFAULT) {
				memset(chunk->cr_chunk.cr_chunk_val,
				       0x31 + call, len);
				chunk->cr_owner.co_id = 100 + call;
				chunk->cr_guard.cg_gen_id = 200 + call;
			}
			if (g_mock_replica_payload)
				memset(chunk->cr_chunk.cr_chunk_val,
				       ms == g_plain_mirror_sessions[1] &&
						       g_mock_replica_diverge ?
					       0xB4 :
					       0x3A,
				       len);
			if (g_mock_read_nonzero_hole)
				chunk->cr_chunk.cr_chunk_val[0] = 1;
			if (g_mock_read_legacy_checksum) {
				ck_assert_int_eq(
					chunk_checksum_pack_data(
						&chunk->cr_checksum,
						CHECKSUM_ALG_CRC32,
						(const uint8_t *)chunk->cr_chunk
							.cr_chunk_val,
						len),
					0);
			} else {
				uint8_t value[4] = { 0 }; /* CRC32 mock only */
				uint32_t value_len = 0;

				ck_assert_int_eq(
					chunk_checksum_generation_digest(
						CHECKSUM_ALG_CRC32,
						&chunk->cr_guard,
						&chunk->cr_owner,
						chunk->cr_payload_id,
						(const uint8_t *)chunk->cr_chunk
							.cr_chunk_val,
						len, value, &value_len),
					0);
				ck_assert_int_eq(
					chunk_checksum_pack(&chunk->cr_checksum,
							    CHECKSUM_ALG_CRC32,
							    value, value_len),
					0);
			}
			if (g_mock_read_bad_checksum_index == (int)i ||
			    (g_mock_replica_payload &&
			     g_mock_replica_corrupt_second &&
			     ms == g_plain_mirror_sessions[1]))
				chunk->cr_checksum.cs_value.cs_value_val[0] ^=
					1;
		}
		return 0;
	}
	return -EIO;
}

/* ------------------------------------------------------------------ */
/* Recording stubs installed as pls_sc_write_fn / pls_sc_read_fn.      */
/*                                                                     */
/* The production helpers (ps_shortcircuit_write / _read) live in      */
/* libreffs_nfs4_ps_sb.la and would drag in the full lib/fs            */
/* superblock / inode / data_block chain.  For a dispatch-hook test    */
/* we only care WHICH stub got called -- the test doesn't need any    */
/* of the storage state.  Replace the install with recording stubs    */
/* below that record the per-call args and return 0.                  */
/* ------------------------------------------------------------------ */

static int g_sc_write_calls;
static int g_sc_read_calls;
static struct {
	uint8_t fh[64];
	uint32_t fh_len;
	uint64_t byte_off;
	size_t data_len;
	uint32_t uid;
	uint32_t gid;
	bool has_stid;
	stateid4 stid;
} g_sc_write_record;
static struct {
	uint8_t fh[64];
	uint32_t fh_len;
	uint64_t byte_off;
	size_t buf_len;
	uint32_t uid;
	uint32_t gid;
	bool has_stid;
	stateid4 stid;
} g_sc_read_record;

static int recording_sc_write(const uint8_t *fh, uint32_t fh_len,
			      uint64_t byte_off,
			      const uint8_t *data __attribute__((unused)),
			      size_t data_len, uint32_t uid, uint32_t gid,
			      const stateid4 *stid)
{
	g_sc_write_calls++;
	memset(&g_sc_write_record, 0, sizeof(g_sc_write_record));
	if (fh_len <= sizeof(g_sc_write_record.fh))
		memcpy(g_sc_write_record.fh, fh, fh_len);
	g_sc_write_record.fh_len = fh_len;
	g_sc_write_record.byte_off = byte_off;
	g_sc_write_record.data_len = data_len;
	g_sc_write_record.uid = uid;
	g_sc_write_record.gid = gid;
	g_sc_write_record.has_stid = (stid != NULL);
	if (stid)
		g_sc_write_record.stid = *stid;
	return 0;
}

static int recording_sc_read(const uint8_t *fh, uint32_t fh_len,
			     uint64_t byte_off, size_t buf_len,
			     uint8_t *buf __attribute__((unused)),
			     uint32_t *nread, uint32_t uid, uint32_t gid,
			     const stateid4 *stid)
{
	g_sc_read_calls++;
	memset(&g_sc_read_record, 0, sizeof(g_sc_read_record));
	if (fh_len <= sizeof(g_sc_read_record.fh))
		memcpy(g_sc_read_record.fh, fh, fh_len);
	g_sc_read_record.fh_len = fh_len;
	g_sc_read_record.byte_off = byte_off;
	g_sc_read_record.buf_len = buf_len;
	g_sc_read_record.uid = uid;
	g_sc_read_record.gid = gid;
	g_sc_read_record.has_stid = (stid != NULL);
	if (stid)
		g_sc_read_record.stid = *stid;
	if (nread)
		*nread = (uint32_t)buf_len;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Fixture                                                             */
/* ------------------------------------------------------------------ */

#define DISPATCH_LISTENER_ID 13371
#define MIRROR0_FH_BYTE 0xAA /* local mirror */
#define MIRROR1_FH_BYTE 0xBB /* remote mirror */
#define MIRROR0_UID 1024
#define MIRROR0_GID 1024
#define MIRROR1_UID 1025
#define MIRROR1_GID 1025
#define TEST_BLOCK_OFFSET 7
#define TEST_CHUNK_SZ 4096

static struct ec_mirror g_mirrors[2];
/*
 * ec_context.ctx_ds_sess is an array of pointers (one per mirror)
 * since the combined-mode dedup fix made each entry shareable as
 * a pointer.  The dispatch test never actually drives a real RPC
 * on these sessions -- the short-circuit hook short-circuits
 * before the session is touched -- so a pair of pointers to
 * dummy memory is enough.  We keep two distinct backing structs
 * so that any inadvertent dereference inside the test still has
 * predictable per-mirror state.
 */
static struct mds_session g_ds_sess_backing[2];
static struct mds_session *g_ds_sess[2] = { &g_ds_sess_backing[0],
					    &g_ds_sess_backing[1] };

static void dispatch_setup(void)
{
	struct reffs_proxy_mds_config cfg;

	rcu_register_thread();
	ck_assert_int_eq(ps_state_init(), 0);
	memset(&cfg, 0, sizeof(cfg));
	cfg.id = DISPATCH_LISTENER_ID;
	cfg.port = 4098;
	cfg.mds_port = 2049;
	cfg.mds_probe = 20490;
	strncpy(cfg.address, "127.0.0.1", sizeof(cfg.address) - 1);
	ck_assert_int_eq(ps_state_register(&cfg), 0);

	memset(g_mirrors, 0, sizeof(g_mirrors));
	memset(g_ds_sess_backing, 0, sizeof(g_ds_sess_backing));
	g_ds_sess[0] = &g_ds_sess_backing[0];
	g_ds_sess[1] = &g_ds_sess_backing[1];
	g_plain_mirror_sessions[0] = g_ds_sess[0];
	g_plain_mirror_sessions[1] = g_ds_sess[1];
	g_plain_mirror_write_calls = 0;
	g_plain_layout_error_calls = 0;
	g_chunk_receipt_case = CHUNK_RECEIPT_NONE;
	g_chunk_receipt_op = 0;
	g_chunk_write_stateid_seen = false;
	g_chunk_read_stateid_seen = false;
	g_chunk_finalize_stateid_seen = false;
	g_chunk_commit_stateid_seen = false;
	memset(&g_chunk_write_stateid, 0, sizeof(g_chunk_write_stateid));
	memset(&g_chunk_read_stateid, 0, sizeof(g_chunk_read_stateid));
	memset(&g_chunk_finalize_stateid, 0, sizeof(g_chunk_finalize_stateid));
	memset(&g_chunk_commit_stateid, 0, sizeof(g_chunk_commit_stateid));
	g_cleanup_reply_case = CLEANUP_REPLY_NONE;
	g_cleanup_op = 0;
	g_mirror_read_case = MIRROR_READ_NONE;
	g_mirror_read_calls = 0;
	g_read_layout_error_calls = 0;
	g_size_change_value = 0x0102030405060708ULL;
	g_size_size_value = 0x123456789abcdef0ULL;
	g_size_calls = 0;
	g_size_change_after_first = false;

	g_mirrors[0].em_fh_len = 1;
	g_mirrors[0].em_fh[0] = MIRROR0_FH_BYTE;
	g_mirrors[0].em_uid = MIRROR0_UID;
	g_mirrors[0].em_gid = MIRROR0_GID;
	g_mirrors[0].em_synthetic_ids_valid = true;
	g_mirrors[0].em_client_id = 0x1234;
	g_mirrors[0].em_tight_coupled = false;

	g_mirrors[1].em_fh_len = 1;
	g_mirrors[1].em_fh[0] = MIRROR1_FH_BYTE;
	g_mirrors[1].em_uid = MIRROR1_UID;
	g_mirrors[1].em_gid = MIRROR1_GID;
	g_mirrors[1].em_synthetic_ids_valid = true;
	g_mirrors[1].em_client_id = 0x1235;
	g_mirrors[1].em_tight_coupled = false;

	g_rpc_send_calls = 0;
	g_stripe_write_calls = 0;
	g_stripe_layoutget_calls = 0;
	g_stripe_stale_first = false;
	g_stripe_stale_after_first = false;
	g_stripe_delay_after_first = false;
	g_stripe_mixed_second = false;
	g_stripe_rollback_reply = false;
	g_stripe_rollback_fail_call = 0;
	g_stripe_rollback_calls = 0;
	g_stripe_rollback_max_calls = 2;
	memset(g_stripe_rollback_mirrors, 0, sizeof(g_stripe_rollback_mirrors));
	memset(g_stripe_rollback_accepted, 0,
	       sizeof(g_stripe_rollback_accepted));
	memset(g_stripe_rollback_offsets, 0, sizeof(g_stripe_rollback_offsets));
	g_stripe_rollback_cohort = 0;
	g_stripe_check_authority = false;
	g_rpc_auth_present = false;
	g_rpc_auth_ffv2 = false;
	g_rpc_auth_uid = 0;
	g_rpc_auth_gid = 0;
	g_size_reply_case = SIZE_REPLY_NONE;
	g_plain_reply_case = PLAIN_REPLY_NONE;
	g_plain_prior_error = 0;
	g_sc_write_calls = 0;
	g_sc_read_calls = 0;
	g_mock_read_status = -1;
	g_mock_read_hole_payload_id = false;
	g_mock_read_bad_checksum_index = -1;
	g_mock_read_legacy_checksum = false;
	g_mock_read_op_status = -1;
	g_mock_read_fail_call = -1;
	g_mock_compound_status = -1;
	g_mock_read_nonzero_hole = false;
	g_mock_replica_payload = false;
	g_mock_replica_diverge = false;
	g_mock_replica_corrupt_second = false;
	g_mock_read_chunk_len = 16;
	g_mock_read_chunk_count = 1;
	g_mock_read_eof_override = -1;
	g_read_reply_case = READ_REPLY_DEFAULT;
	g_read_calls = 0;
	g_rmw_test_mode = false;
	g_rmw_write_calls = 0;
	g_rmw_guard_seen = false;
	g_rmw_overlay_calls = 0;
	g_rmw_first_write_delay = false;
	g_rmw_write_error = false;
	memset(g_rmw_guard_gens, 0, sizeof(g_rmw_guard_gens));
	g_rmw_data_write_calls = 0;
	memset(g_read_requests, 0, sizeof(g_read_requests));
	g_repair_stateid_seen = false;
	memset(&g_repair_stateid, 0, sizeof(g_repair_stateid));
	g_repair_count = 0;
	g_write_reply_case = WRITE_REPLY_NONE;
}

static void dispatch_teardown(void)
{
	ps_state_fini();
	rcu_unregister_thread();
}

/*
 * Build an ec_context that the test owns on the stack.  Caller
 * sets em_local per mirror, install_stubs decides whether the
 * pls_sc_write_fn / pls_sc_read_fn pointers are populated, and
 * ctx_pls is either the registered listener or NULL (ec_demo
 * fall-through path).
 */
static struct ec_context build_ctx(bool with_pls, bool install_stubs)
{
	struct ec_context ctx;
	struct ps_listener_state *pls;

	memset(&ctx, 0, sizeof(ctx));
	ctx.ctx_layout.el_nmirrors = 2;
	ctx.ctx_layout.el_mirrors = g_mirrors;
	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES_V2;
	ctx.ctx_ds_sess = g_ds_sess;
	ctx.ctx_k = 1;
	ctx.ctx_m = 0;

	if (with_pls) {
		pls = (struct ps_listener_state *)ps_state_find(
			DISPATCH_LISTENER_ID);
		ck_assert_ptr_nonnull(pls);
		ctx.ctx_pls = pls;
		if (install_stubs) {
			pls->pls_sc_write_fn = recording_sc_write;
			pls->pls_sc_read_fn = recording_sc_read;
		}
	}
	return ctx;
}

START_TEST(test_chunk_resolution_refuses_unnegotiated_mds)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_session *ms = g_ds_sess[0];

	ctx.ctx_ms = ms;
	ctx.ctx_layout.el_coding_type = FFV2_ENCODING_REPLICATED;
	ck_assert_int_eq(ec_resolve_mirrors(&ctx), -EACCES);
	ck_assert_ptr_null(ctx.ctx_devs);
	ck_assert_ptr_eq(ctx.ctx_ds_sess, g_ds_sess);
	ck_assert_uint_eq(g_rpc_send_calls, 0);

	ms->ms_exchgid_flags = EXCHGID4_FLAG_USE_TRUST_STATEID;
	ck_assert_int_eq(ec_resolve_mirrors(&ctx), -EACCES);
	ck_assert_ptr_null(ctx.ctx_devs);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
}
END_TEST

static uint64_t pls_counter(void)
{
	struct ps_listener_state *pls =
		(struct ps_listener_state *)ps_state_find(DISPATCH_LISTENER_ID);

	ck_assert_ptr_nonnull(pls);
	return atomic_load_explicit(&pls->pls_shortcircuit_total,
				    memory_order_relaxed);
}

START_TEST(test_local_read_refuses_unrepresentable_byte_offset)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t shard[16] = { 0 };
	uint32_t nread = 0;

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_local = true;
	ck_assert_int_eq(ec_chunk_read(&ctx, 0, UINT64_MAX, 1, shard, 16, 16,
				       &nread, NULL, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(g_sc_read_calls, 0);
	ck_assert_uint_eq(pls_counter(), 0);
}
END_TEST

START_TEST(test_chunk_read_span_bounds_before_dispatch)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t shard[16] = { 0 };
	uint32_t nread = 99;
	const uint64_t last_fitting_block = ((uint64_t)INT64_MAX - 9) / 10;

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_local = true;
	ck_assert_int_eq(ec_chunk_read(&ctx, 0, (uint64_t)INT64_MAX / 10, 1,
				       shard, 10, 10, &nread, NULL, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_sc_read_calls, 0);
	ck_assert_uint_eq(pls_counter(), 0);

	ck_assert_int_eq(ec_chunk_read(&ctx, 0, last_fitting_block, 1, shard,
				       10, 10, &nread, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 1);
	ck_assert_uint_eq(g_sc_read_calls, 1);
	ck_assert_uint_eq(g_sc_read_record.byte_off, last_fitting_block * 10);

	/* The wire offset is in blocks; its final block must also fit. */
	g_mirrors[1].em_local = false;
	nread = 99;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, UINT64_MAX, 2, shard, 10, 20,
				       &nread, NULL, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_chunk_read_static_maxima_before_rpc)
{
	uint8_t data[1] = { 0 };
	uint32_t nread = 99;

	ck_assert_int_eq(ds_chunk_read(NULL, NULL, 0, 0,
				       CHUNK_MAX_CHUNKS_PER_OP + 1, data, 1, 0,
				       CHUNK_MAX_CHUNKS_PER_OP + 1, &nread,
				       NULL, NULL, NULL, NULL),
			 -E2BIG);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
	nread = 99;
	ck_assert_int_eq(ds_chunk_read(NULL, NULL, 0, 0, 1, data,
				       CHUNK_MAX_PAYLOAD_BYTES + 1, 0,
				       CHUNK_MAX_PAYLOAD_BYTES + 1, &nread,
				       NULL, NULL, NULL, NULL),
			 -E2BIG);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_chunk_write_plan_boundaries)
{
	uint32_t count = 77;

	ck_assert_int_eq(ds_chunk_write_plan(0, 10, 20, 0, &count), 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_int_eq(ds_chunk_write_plan(0, 10, 21, 0, &count), 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_int_eq(ds_chunk_write_plan(0, CHUNK_MAX_PAYLOAD_BYTES,
					     CHUNK_MAX_PAYLOAD_BYTES, 0,
					     &count),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, CHUNK_MAX_PAYLOAD_BYTES, 1, 0,
					     &count),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, CHUNK_MAX_PAYLOAD_BYTES + 1, 1,
					     0, &count),
			 -EINVAL);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, 1, CHUNK_MAX_CHUNKS_PER_OP, 0,
					     &count),
			 0);
	ck_assert_uint_eq(count, CHUNK_MAX_CHUNKS_PER_OP);
	count = 1;
	ck_assert_int_eq(ds_chunk_write_plan(0, CHUNK_MAX_PAYLOAD_BYTES + 1,
					     CHUNK_MAX_PAYLOAD_BYTES + 1, 0,
					     &count),
			 -EINVAL);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, CHUNK_MAX_PAYLOAD_BYTES,
					     CHUNK_MAX_PAYLOAD_BYTES + 1, 0,
					     &count),
			 -E2BIG);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, 1, CHUNK_MAX_CHUNKS_PER_OP + 1,
					     0, &count),
			 -E2BIG);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, 0, 10, 0, &count), -EINVAL);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(
		ds_chunk_write_plan(UINT64_MAX, 10, 0, UINT32_MAX, &count), 0);
	ck_assert_uint_eq(count, 0);
	count = 1;
	ck_assert_int_eq(ds_chunk_write_plan(0, 10, 10, 0, NULL), -EINVAL);
	ck_assert_int_eq(ds_chunk_write_plan(UINT64_MAX, 10, 11, 0, &count),
			 -EOVERFLOW);
	ck_assert_uint_eq(count, 1);
	ck_assert_int_eq(ds_chunk_write_plan(0, 10, 11, UINT32_MAX, &count),
			 -EOVERFLOW);
	ck_assert_uint_eq(count, 1);
}
END_TEST

START_TEST(test_chunk_write_zero_payload_uses_empty_result)
{
	uint8_t fh = 0x57;
	stateid4 token = { .seqid = 0x1234 };

	token.other[0] = 0x56;
	g_chunk_receipt_op = OP_CHUNK_WRITE;
	g_chunk_receipt_case = CHUNK_RECEIPT_EMPTY_WRITE;
	ck_assert_int_eq(ds_chunk_write(g_ds_sess[0], &fh, 1, UINT64_MAX, 16,
					NULL, 0, 1, UINT32_MAX, 1,
					CHECKSUM_ALG_CRC32, &token, NULL, NULL),
			 0);
	ck_assert_uint_eq(g_rpc_send_calls, 1);
	ck_assert(g_chunk_write_stateid_seen);
	g_chunk_receipt_case = CHUNK_RECEIPT_BAD_EMPTY_WRITE_COUNT;
	ck_assert_int_eq(ds_chunk_write(g_ds_sess[0], &fh, 1, 0, 16, NULL, 0, 1,
					0, 1, CHECKSUM_ALG_CRC32, &token, NULL,
					NULL),
			 -EIO);
	ck_assert_uint_eq(g_rpc_send_calls, 2);
	ck_assert_int_eq(ds_chunk_write(g_ds_sess[0], &fh, 1, 0,
					CHUNK_MAX_PAYLOAD_BYTES + 1, NULL, 0, 1,
					0, 1, CHECKSUM_ALG_CRC32, &token, NULL,
					NULL),
			 -EINVAL);
	ck_assert_int_eq(
		ds_chunk_write_repair(g_ds_sess[0], &fh, 1, 0, 16, NULL, 0, 1,
				      0, 1, CHECKSUM_ALG_CRC32, &token, NULL),
		-EINVAL);
	ck_assert_uint_eq(g_rpc_send_calls, 2);
}
END_TEST

START_TEST(test_chunk_read_zero_count_uses_empty_result)
{
	uint8_t fh = 0x57;
	uint8_t data = 0xA5;
	uint32_t nread = 99;
	stateid4 token = { .seqid = 0x1234 };

	token.other[0] = 0x56;
	g_chunk_receipt_op = OP_CHUNK_READ;
	g_chunk_receipt_case = CHUNK_RECEIPT_ZERO_READ;
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, UINT64_MAX, 0,
				       &data, 16, CHECKSUM_ALG_CRC32, 0, &nread,
				       &token, NULL, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(data, 0xA5);
	ck_assert(g_chunk_read_stateid_seen);
	ck_assert_uint_eq(g_chunk_read_stateid.seqid, token.seqid);
	ck_assert_uint_eq(g_rpc_send_calls, 1);

	g_chunk_receipt_case = CHUNK_RECEIPT_BAD_ZERO_READ;
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, UINT64_MAX, 0,
				       &data, 16, CHECKSUM_ALG_CRC32, 0, &nread,
				       &token, NULL, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(data, 0xA5);
	ck_assert_uint_eq(g_rpc_send_calls, 2);
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 0, &data, 16,
				       CHECKSUM_ALG_CRC32, 1, &nread, &token,
				       NULL, NULL, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 1, &data, 16,
				       CHECKSUM_ALG_CRC32, 0, &nread, &token,
				       NULL, NULL, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 0, &data, 16,
				       CHECKSUM_ALG_CRC32, 0, NULL, &token,
				       NULL, NULL, NULL),
			 -EINVAL);
	ck_assert_uint_eq(g_rpc_send_calls, 2);
}
END_TEST

START_TEST(test_chunk_write_refuses_unrepresentable_local_span)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16] = { 0 };
	const uint64_t last_fitting_block = ((uint64_t)INT64_MAX - 9) / 10;

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_local = true;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, (uint64_t)INT64_MAX / 10, 10,
					payload, 10, 1, 0, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(g_sc_write_calls, 0);
	ck_assert_uint_eq(pls_counter(), 0);
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, last_fitting_block, 10,
					payload, 10, 1, 0, NULL),
			 0);
	ck_assert_uint_eq(g_sc_write_calls, 1);
	ck_assert_uint_eq(g_sc_write_record.byte_off, last_fitting_block * 10);

	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 0, payload, 10, 1, 0, NULL),
			 -EINVAL);
	ck_assert_uint_eq(g_sc_write_calls, 1);
	g_mirrors[1].em_local = false;
	ck_assert_int_eq(ec_chunk_write(&ctx, 1, UINT64_MAX, 10, payload, 11, 1,
					0, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

/*
 * Mirror 0 is em_local + ctx_pls + install stub installed --
 * dispatch hook MUST route the call to the stub and bump the
 * per-listener counter.  No RPC chokepoint hit.
 */
START_TEST(test_dispatch_local_mirror_writes_via_stub)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16];

	memset(payload, 0xAB, sizeof(payload));
	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_local = true;
	g_mirrors[1].em_local = false; /* unused this test */

	int ret = ec_chunk_write(&ctx, 0, TEST_BLOCK_OFFSET, TEST_CHUNK_SZ,
				 payload, sizeof(payload), 0,
				 /* owner */ 0xBEEF, NULL);
	ck_assert_int_eq(ret, 0);

	ck_assert_int_eq(g_sc_write_calls, 1);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	ck_assert_uint_eq(pls_counter(), 1);

	/*
	 * Pin the per-mirror arg propagation: the dispatch hook
	 * computes byte_off = block_offset * chunk_sz and threads
	 * em_fh / em_uid / em_gid through to the stub.  Verify the
	 * exact values landed so a future refactor that swaps fields
	 * (uid <-> gid, fh memcpy length wrong) fails fast.
	 */
	ck_assert_uint_eq(g_sc_write_record.byte_off,
			  (uint64_t)TEST_BLOCK_OFFSET * TEST_CHUNK_SZ);
	ck_assert_uint_eq(g_sc_write_record.fh_len, 1);
	ck_assert_uint_eq(g_sc_write_record.fh[0], MIRROR0_FH_BYTE);
	ck_assert_uint_eq(g_sc_write_record.uid, MIRROR0_UID);
	ck_assert_uint_eq(g_sc_write_record.gid, MIRROR0_GID);
	ck_assert_uint_eq(g_sc_write_record.data_len, sizeof(payload));
	/* em_tight_coupled=false -> stid passed as NULL. */
	ck_assert(!g_sc_write_record.has_stid);
}
END_TEST

START_TEST(test_v2_local_chunk_io_uses_rpc_not_raw_hook)
{
	const uint32_t encodings[] = {
		FFV2_ENCODING_REPLICATED,
		FFV2_ENCODING_RS_VANDERMONDE,
	};
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16] = { 0 };
	uint8_t shard[16] = { 0 };
	uint32_t nread = 99;

	g_mirrors[0].em_local = true;
	for (size_t i = 0; i < sizeof(encodings) / sizeof(encodings[0]); i++) {
		ctx.ctx_layout.el_coding_type = encodings[i];
		g_rpc_send_calls = 0;
		g_chunk_write_stateid_seen = false;
		g_chunk_read_stateid_seen = false;
		ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
						sizeof(payload), 1, 1, NULL),
				 -EIO);
		ck_assert_int_eq(ec_chunk_read(&ctx, 0, 0, 1, shard, 16, 16,
					       &nread, NULL, NULL),
				 -EIO);
		ck_assert_uint_eq(nread, 0);
		ck_assert_int_eq(g_rpc_send_calls, 2);
		ck_assert_uint_eq(g_sc_write_calls, 0);
		ck_assert_uint_eq(g_sc_read_calls, 0);
		ck_assert_uint_eq(pls_counter(), 0);
		ck_assert(g_chunk_write_stateid_seen);
		ck_assert(g_chunk_read_stateid_seen);
		ck_assert(g_rpc_auth_present);
		ck_assert(g_rpc_auth_ffv2);
		ck_assert_uint_eq(g_rpc_auth_uid, MIRROR0_UID);
		ck_assert_uint_eq(g_rpc_auth_gid, MIRROR0_GID);
	}
}
END_TEST

START_TEST(test_v2_loose_chunk_refuses_missing_synthetic_identity)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t data[16] = { 0 };
	uint32_t nread = 99;

	g_mirrors[0].em_synthetic_ids_valid = false;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, data, sizeof(data), 1,
					1, NULL),
			 -EACCES);
	ck_assert_int_eq(ec_chunk_read(&ctx, 0, 0, 1, data, 16, 16, &nread,
				       NULL, NULL),
			 -EACCES);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_local_write_requires_assigned_v2_client_id)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16] = { 0 };
	const uint32_t invalid[] = {
		CHUNK_GUARD_CLIENT_ID_NONE,
		CHUNK_GUARD_CLIENT_ID_MDS,
	};

	g_mirrors[0].em_local = true;
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		g_mirrors[0].em_client_id = invalid[i];
		ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
						sizeof(payload), 1, 1, NULL),
				 -EINVAL);
	}
	ck_assert_uint_eq(g_sc_write_calls, 0);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
	ck_assert_uint_eq(pls_counter(), 0);

	g_mirrors[0].em_client_id = 0x1234;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
					sizeof(payload), 1, 1, NULL),
			 -EIO);
	ck_assert_uint_eq(g_sc_write_calls, 0);
	ck_assert_uint_eq(g_rpc_send_calls, 1);
	ck_assert_uint_eq(pls_counter(), 0);

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_client_id = CHUNK_GUARD_CLIENT_ID_NONE;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
					sizeof(payload), 1, 1, NULL),
			 0);
	ck_assert_uint_eq(g_sc_write_calls, 1);
	ck_assert_uint_eq(g_rpc_send_calls, 1);
	ck_assert_uint_eq(pls_counter(), 1);
}
END_TEST

START_TEST(test_v2_chunk_io_uses_paired_data_token)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16] = { 0 };
	uint8_t shard[16] = { 0 };
	uint32_t nread = 0;

	g_mirrors[0].em_local = true;
	g_mirrors[0].em_tight_coupled = true;
	g_mirrors[0].em_data_stateid_present = true;
	g_mirrors[0].em_data_stateid.seqid = 0x1234;
	g_mirrors[0].em_data_stateid.other[0] = 0x56;
	ctx.ctx_layout.el_stateid.seqid = 0xdead;

	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
					sizeof(payload), 1, 1, NULL),
			 -EIO);
	ck_assert(g_chunk_write_stateid_seen);
	ck_assert_uint_eq(g_chunk_write_stateid.seqid, 0x1234);
	ck_assert_uint_eq((unsigned char)g_chunk_write_stateid.other[0], 0x56);
	ck_assert_uint_ne(g_chunk_write_stateid.seqid, 0xdead);
	ck_assert(!g_rpc_auth_present);

	ck_assert_int_eq(ec_chunk_read(&ctx, 0, 0, 1, shard, 16, 16, &nread,
				       NULL, NULL),
			 -EIO);
	ck_assert(g_chunk_read_stateid_seen);
	ck_assert_uint_eq(g_chunk_read_stateid.seqid, 0x1234);
	ck_assert_uint_eq((unsigned char)g_chunk_read_stateid.other[0], 0x56);
	ck_assert_uint_eq(nread, 0);
	ck_assert(!g_rpc_auth_present);
	ck_assert_uint_eq(g_sc_write_calls, 0);
	ck_assert_uint_eq(g_sc_read_calls, 0);
	ck_assert_uint_eq(pls_counter(), 0);
}
END_TEST

START_TEST(test_repair_selects_paired_data_token_or_refuses)
{
	struct ec_context ctx = build_ctx(false, false);
	const stateid4 *selected = NULL;
	uint8_t payload[16] = { 0 };

	ctx.ctx_layout.el_stateid.seqid = 0xdead;
	g_mirrors[0].em_tight_coupled = true;
	ck_assert_int_eq(ec_repair_data_stateid(&ctx, 0, &selected), -EINVAL);
	ck_assert_ptr_null(selected);
	g_mirrors[0].em_data_stateid_present = true;
	g_mirrors[0].em_data_stateid.seqid = 1;
	ck_assert_int_eq(ec_repair_data_stateid(&ctx, 0, &selected), -EINVAL);
	ck_assert_ptr_null(selected);
	g_mirrors[0].em_data_stateid.other[0] = 0x56;
	ck_assert_int_eq(ec_repair_data_stateid(&ctx, 0, &selected), 0);
	ck_assert(selected == &g_mirrors[0].em_data_stateid);
	ck_assert_uint_eq(selected->seqid, 1);
	ck_assert_uint_ne(selected->seqid, ctx.ctx_layout.el_stateid.seqid);
	ck_assert_int_eq(ds_chunk_write_repair(
				 g_ds_sess[0], g_mirrors[0].em_fh,
				 g_mirrors[0].em_fh_len, 0, sizeof(payload),
				 payload, sizeof(payload), 1, 1, 1,
				 CHECKSUM_ALG_CRC32, selected, NULL),
			 -EIO);
	ck_assert(g_repair_stateid_seen);
	ck_assert_int_eq(memcmp(&g_repair_stateid, selected,
				sizeof(g_repair_stateid)),
			 0);
	ck_assert_uint_eq(g_rpc_send_calls, 1);

	selected = NULL;
	g_mirrors[1].em_tight_coupled = false;
	ck_assert_int_eq(ec_repair_data_stateid(&ctx, 1, &selected),
			 -EOPNOTSUPP);
	ck_assert_ptr_null(selected);
	ck_assert_uint_eq(g_rpc_send_calls, 1);

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	ck_assert_int_eq(ec_repair_data_stateid(&ctx, 1, &selected), 0);
	ck_assert(selected == &ctx.ctx_layout.el_stateid);
	ck_assert_int_eq(ec_repair_data_stateid(&ctx, 2, &selected), -EINVAL);
}
END_TEST

START_TEST(test_repair_carrier_checks_chunk_plan_before_rpc)
{
	uint8_t fh = 0xAA;
	uint8_t payload[16] = { 0 };
	stateid4 token = { 0 };

	token.other[0] = 0x56;
	ck_assert_int_eq(ds_chunk_write(g_ds_sess[0], &fh, 1, 0,
					CHUNK_MAX_PAYLOAD_BYTES + 1, payload, 1,
					1, 0, 1, CHECKSUM_ALG_CRC32, &token,
					NULL, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_write_repair(
				 g_ds_sess[0], &fh, 1, 0,
				 CHUNK_MAX_PAYLOAD_BYTES + 1, payload, 1, 1, 0,
				 1, CHECKSUM_ALG_CRC32, &token, NULL),
			 -EINVAL);
	ck_assert_uint_eq(g_rpc_send_calls, 0);
	ck_assert_int_eq(ds_chunk_write_repair(
				 g_ds_sess[0], &fh, 1, 0, 0, payload, 16, 1, 0,
				 1, CHECKSUM_ALG_CRC32, &token, NULL),
			 -EINVAL);
	ck_assert_int_eq(
		ds_chunk_write_repair(g_ds_sess[0], &fh, 1, 0, 8, payload, 0, 1,
				      0, 1, CHECKSUM_ALG_CRC32, &token, NULL),
		-EINVAL);
	ck_assert_int_eq(ds_chunk_write_repair(
				 g_ds_sess[0], &fh, 1, UINT64_MAX, 8, payload,
				 16, 1, 0, 1, CHECKSUM_ALG_CRC32, &token, NULL),
			 -EOVERFLOW);
	ck_assert_int_eq(ds_chunk_write_repair(g_ds_sess[0], &fh, 1, 0, 8,
					       payload, 16, 1, UINT32_MAX, 1,
					       CHECKSUM_ALG_CRC32, &token,
					       NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(g_rpc_send_calls, 0);

	ck_assert_int_eq(
		ds_chunk_write_repair(g_ds_sess[0], &fh, 1, 0, 8, payload, 9, 1,
				      10, 1, CHECKSUM_ALG_CRC32, &token, NULL),
		-EIO);
	ck_assert_uint_eq(g_rpc_send_calls, 1);
	ck_assert(g_repair_stateid_seen);
	ck_assert_uint_eq(g_repair_count, 2);
}
END_TEST

START_TEST(test_chunk_mutations_refuse_unassigned_layout_client_id)
{
	uint8_t fh = 0xAA;
	uint8_t payload[8] = { 0 };
	uint8_t verifier[8] = { 0 };
	stateid4 token = { 0 };
	const uint32_t invalid[] = {
		CHUNK_GUARD_CLIENT_ID_NONE,
		CHUNK_GUARD_CLIENT_ID_MDS,
	};

	token.other[0] = 0x56;
	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		uint32_t cid = invalid[i];

		ck_assert_int_eq(ds_chunk_write(g_ds_sess[0], &fh, 1, 0, 8,
						payload, sizeof(payload), 1, 10,
						cid, CHECKSUM_ALG_CRC32, &token,
						NULL, NULL),
				 -EINVAL);
		ck_assert_int_eq(ds_chunk_write_repair(
					 g_ds_sess[0], &fh, 1, 0, 8, payload,
					 sizeof(payload), 1, 10, cid,
					 CHECKSUM_ALG_CRC32, &token, NULL),
				 -EINVAL);
		ck_assert_int_eq(ds_chunk_finalize(g_ds_sess[0], &fh, 1, 0, 1,
						   1, cid, 10, &token, NULL),
				 -EINVAL);
		ck_assert_int_eq(ds_chunk_commit(g_ds_sess[0], &fh, 1, 0, 1, 1,
						 cid, 10, &token, verifier,
						 NULL),
				 -EINVAL);
	}
	ck_assert_uint_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_chunk_write_reply_requires_all_chunks_and_owners)
{
	uint8_t fh = 0xAA;
	uint8_t payload[16] = { 0 };
	const enum write_reply_case cases[] = {
		WRITE_REPLY_FULL,	 WRITE_REPLY_SHORT,
		WRITE_REPLY_ARRAY_SHORT, WRITE_REPLY_BLOCK_ERROR,
		WRITE_REPLY_WRONG_OWNER, WRITE_REPLY_ACTIVATED,
		WRITE_REPLY_WEAK_STABLE,
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int expected = cases[i] == WRITE_REPLY_FULL ? 0 : -EIO;

		g_write_reply_case = cases[i];
		ck_assert_int_eq(ds_chunk_write(g_ds_sess[0], &fh, 1, 0, 8,
						payload, sizeof(payload), 1, 10,
						1, CHECKSUM_ALG_CRC32, NULL,
						NULL, NULL),
				 expected);
		ck_assert_uint_eq(g_rpc_send_calls, i + 1);
	}
}
END_TEST

START_TEST(test_chunk_write_observation_preserves_valid_mixed_result)
{
	uint8_t fh = 0xAA;
	uint8_t payload[16] = { 0 };
	struct ps_chunk_write_observation receipt;
	const struct {
		enum write_reply_case reply;
		bool valid;
		uint32_t accepted;
		stable_how4 committed;
		int result;
	} cases[] = {
		{ WRITE_REPLY_FULL, true, 2, FILE_SYNC4, 0 },
		{ WRITE_REPLY_MIXED, true, 1, FILE_SYNC4, -EIO },
		{ WRITE_REPLY_ALL_FAILED, true, 0, FILE_SYNC4, -EIO },
		{ WRITE_REPLY_WEAK_STABLE, true, 2, UNSTABLE4, -EIO },
		{ WRITE_REPLY_SHORT, false, 0, 0, -EIO },
		{ WRITE_REPLY_ARRAY_SHORT, false, 0, 0, -EIO },
		{ WRITE_REPLY_BLOCK_ERROR, false, 0, 0, -EIO },
		{ WRITE_REPLY_WRONG_OWNER, false, 0, 0, -EIO },
		{ WRITE_REPLY_ACTIVATED, false, 0, 0, -EIO },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		memset(&receipt, 0xa5, sizeof(receipt));
		g_write_reply_case = cases[i].reply;
		ck_assert_int_eq(
			ds_chunk_write_observed(g_ds_sess[0], &fh, 1, 0, 8,
						payload, sizeof(payload), 1, 10,
						1, CHECKSUM_ALG_CRC32, NULL,
						NULL, NULL, &receipt),
			cases[i].result);
		ck_assert_int_eq(receipt.valid, cases[i].valid);
		if (receipt.valid) {
			ck_assert_uint_eq(receipt.requested_count, 2);
			ck_assert_uint_eq(receipt.accepted_count,
					  cases[i].accepted);
			ck_assert_int_eq(receipt.committed, cases[i].committed);
			for (uint32_t j = 0; j < receipt.accepted_count; j++)
				ck_assert_uint_eq(receipt.accepted_indices[j],
						  j);
			for (size_t j = 0; j < sizeof(receipt.writeverf); j++)
				ck_assert_uint_eq(receipt.writeverf[j], 0x5a);
		} else {
			ck_assert_uint_eq(receipt.requested_count, 0);
			ck_assert_uint_eq(receipt.accepted_count, 0);
		}
		ck_assert_uint_eq(g_rpc_send_calls, i + 1);
	}

	memset(&receipt, 0xa5, sizeof(receipt));
	g_write_reply_case = WRITE_REPLY_NONE;
	ck_assert_int_eq(ds_chunk_write_observed(g_ds_sess[0], &fh, 1, 0, 8,
						 payload, sizeof(payload), 1,
						 10, 1, CHECKSUM_ALG_CRC32,
						 NULL, NULL, NULL, &receipt),
			 -EIO);
	ck_assert(!receipt.valid);
	ck_assert_uint_eq(receipt.accepted_count, 0);

	g_chunk_receipt_op = OP_CHUNK_WRITE;
	const enum chunk_receipt_case errors[] = {
		CHUNK_RECEIPT_RPC_ERROR,
		CHUNK_RECEIPT_TOP_ERROR,
		CHUNK_RECEIPT_FINAL_ERROR,
	};
	for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
		memset(&receipt, 0xa5, sizeof(receipt));
		g_chunk_receipt_case = errors[i];
		ck_assert_int_ne(
			ds_chunk_write_observed(g_ds_sess[0], &fh, 1, 0, 8,
						payload, sizeof(payload), 1, 10,
						1, CHECKSUM_ALG_CRC32, NULL,
						NULL, NULL, &receipt),
			0);
		ck_assert(!receipt.valid);
		ck_assert_uint_eq(receipt.accepted_count, 0);
	}
}
END_TEST

START_TEST(test_ps_shard_write_wrapper_preserves_receipt)
{
	struct ec_context ctx = build_ctx(false, false);
	struct ps_chunk_write_observation receipt;
	uint8_t payload[16] = { 0 };

	g_mirrors[0].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_write_reply_case = WRITE_REPLY_FULL;
	memset(&receipt, 0xa5, sizeof(receipt));
	ck_assert_int_eq(ec_chunk_write_observed(&ctx, 0, 0, 8, payload,
						 sizeof(payload), 1, 10, NULL,
						 &receipt),
			 0);
	ck_assert(receipt.valid);
	ck_assert_uint_eq(receipt.accepted_count, 2);

	g_write_reply_case = WRITE_REPLY_MIXED;
	ck_assert_int_eq(ec_chunk_write_observed(&ctx, 0, 0, 8, payload,
						 sizeof(payload), 1, 10, NULL,
						 &receipt),
			 -EIO);
	ck_assert(receipt.valid);
	ck_assert_uint_eq(receipt.requested_count, 2);
	ck_assert_uint_eq(receipt.accepted_count, 1);
	ck_assert_uint_eq(receipt.accepted_indices[0], 0);

	g_write_reply_case = WRITE_REPLY_ARRAY_SHORT;
	ck_assert_int_eq(ec_chunk_write_observed(&ctx, 0, 0, 8, payload,
						 sizeof(payload), 1, 10, NULL,
						 &receipt),
			 -EIO);
	ck_assert(!receipt.valid);
	ck_assert_uint_eq(receipt.accepted_count, 0);

	g_write_reply_case = WRITE_REPLY_NONE;
	g_chunk_receipt_op = OP_CHUNK_WRITE;
	g_chunk_receipt_case = CHUNK_RECEIPT_RPC_ERROR;
	ck_assert_int_eq(ec_chunk_write_observed(&ctx, 0, 0, 8, payload,
						 sizeof(payload), 1, 10, NULL,
						 &receipt),
			 -EIO);
	ck_assert(!receipt.valid);
	ck_assert_uint_eq(receipt.accepted_count, 0);
}
END_TEST

START_TEST(test_repair_reply_requires_all_chunks)
{
	uint8_t fh = 0xAA;
	uint8_t payload[16] = { 0 };
	stateid4 token = { 0 };
	const enum write_reply_case cases[] = {
		WRITE_REPLY_FULL,	 WRITE_REPLY_SHORT,
		WRITE_REPLY_ARRAY_SHORT, WRITE_REPLY_BLOCK_ERROR,
		WRITE_REPLY_WRONG_OWNER, WRITE_REPLY_WEAK_STABLE,
	};

	token.other[0] = 0x56;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int expected = cases[i] == WRITE_REPLY_FULL ? 0 : -EIO;

		g_write_reply_case = cases[i];
		ck_assert_int_eq(ds_chunk_write_repair(
					 g_ds_sess[0], &fh, 1, 0, 8, payload,
					 sizeof(payload), 1, 10, 1,
					 CHECKSUM_ALG_CRC32, &token, NULL),
				 expected);
		ck_assert_uint_eq(g_rpc_send_calls, i + 1);
	}
}
END_TEST

START_TEST(test_v2_file_info_stateid_matches_selected_coupling)
{
	stateid4 stateid = { 0 };

	ck_assert(ec_v2_data_stateid_matches_coupling(&stateid, false));
	ck_assert(!ec_v2_data_stateid_matches_coupling(&stateid, true));
	ck_assert(!ec_v2_data_stateid_matches_coupling(NULL, false));
	ck_assert(!ec_v2_data_stateid_matches_coupling(NULL, true));

	stateid.seqid = 1;
	ck_assert(!ec_v2_data_stateid_matches_coupling(&stateid, false));
	ck_assert(!ec_v2_data_stateid_matches_coupling(&stateid, true));
	stateid.other[0] = 0x56;
	ck_assert(!ec_v2_data_stateid_matches_coupling(&stateid, false));
	ck_assert(ec_v2_data_stateid_matches_coupling(&stateid, true));

	stateid.seqid = 0;
	ck_assert(ec_v2_data_stateid_matches_coupling(&stateid, true));
	memset(stateid.other, 0xff, sizeof(stateid.other));
	ck_assert(!ec_v2_data_stateid_matches_coupling(&stateid, true));
	ck_assert(!ec_v2_data_stateid_matches_coupling(&stateid, false));
}
END_TEST

START_TEST(test_v2_tight_io_refuses_missing_data_token)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16] = { 0 };
	uint8_t shard[16] = { 0 };
	uint32_t nread = 0;

	g_mirrors[0].em_local = true;
	g_mirrors[0].em_tight_coupled = true;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
					sizeof(payload), 1, 1, NULL),
			 -EINVAL);
	ck_assert_int_eq(ec_chunk_read(&ctx, 0, 0, 1, shard, 16, 16, &nread,
				       NULL, NULL),
			 -EINVAL);
	g_mirrors[0].em_data_stateid_present = true;
	g_mirrors[0].em_data_stateid.seqid = 1;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
					sizeof(payload), 1, 1, NULL),
			 -EINVAL);
	ck_assert_int_eq(ec_chunk_read(&ctx, 0, 0, 1, shard, 16, 16, &nread,
				       NULL, NULL),
			 -EINVAL);
	ck_assert_int_eq(g_sc_write_calls, 0);
	ck_assert_int_eq(g_sc_read_calls, 0);
	ck_assert_int_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_v1_tight_io_keeps_common_stateid)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16] = { 0 };
	uint8_t shard[16] = { 0 };
	uint32_t nread = 0;

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	ctx.ctx_layout.el_stateid.seqid = 0x1234;
	ctx.ctx_layout.el_stateid.other[0] = 0x56;
	g_mirrors[0].em_local = true;
	g_mirrors[0].em_tight_coupled = true;
	ck_assert_int_eq(ec_chunk_write(&ctx, 0, 0, 16, payload,
					sizeof(payload), 1, 1, NULL),
			 0);
	ck_assert(g_sc_write_record.has_stid);
	ck_assert_uint_eq(g_sc_write_record.stid.seqid, 0x1234);
	ck_assert_int_eq(ec_chunk_read(&ctx, 0, 0, 1, shard, 16, 16, &nread,
				       NULL, NULL),
			 0);
	ck_assert(g_sc_read_record.has_stid);
	ck_assert_uint_eq(g_sc_read_record.stid.seqid, 0x1234);
}
END_TEST

/* A terminal shard stops the stripe before parity can hide the loss. */
START_TEST(test_stripe_read_stops_on_terminal_payload)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	uint8_t output[16];

	ctx.ctx_k = 1;
	ctx.ctx_m = 1;
	ctx.ctx_layout.el_chunk_size = sizeof(output);
	ctx.ctx_encoding = ec_rs_create(1, 1);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_mock_read_status = NFS4ERR_PAYLOAD_LOST;
	memset(output, 0xa5, sizeof(output));

	ck_assert_int_eq(ec_read_stripe_with_file(
				 NULL, &mf, 0, output, sizeof(output), 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2,
				 sizeof(output), NULL, NULL, &ctx),
			 FFV2_ERR_PAYLOAD_LOST);
	ck_assert_uint_eq(g_rpc_send_calls, 1);
	ck_assert_uint_eq(output[0], 0xa5);
	ck_assert(!ctx.ctx_read_owners_valid);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

START_TEST(test_proxy_operation_status_preserves_terminal_payload)
{
	ck_assert_int_eq(ffv2_proxy_error_status(FFV2_ERR_PAYLOAD_LOST,
						 OP_READ),
			 NFS4ERR_PAYLOAD_LOST);
	ck_assert_int_eq(ffv2_proxy_error_status(FFV2_ERR_PAYLOAD_LOST,
						 OP_WRITE),
			 NFS4ERR_PAYLOAD_LOST);
	ck_assert_int_eq(ffv2_proxy_error_status(FFV2_ERR_PAYLOAD_LOST,
						 OP_COMMIT),
			 NFS4ERR_PAYLOAD_LOST);
	ck_assert_int_eq(ffv2_proxy_error_status(-EIO, OP_READ), NFS4ERR_IO);
	ck_assert_int_eq(nfs4_to_errno(NFS4ERR_PAYLOAD_LOST), -EIO);
	ck_assert(nfs4_error_valid_for_op(OP_READ, NFS4ERR_PAYLOAD_LOST));
	ck_assert(nfs4_error_valid_for_op(OP_WRITE, NFS4ERR_PAYLOAD_LOST));
	ck_assert(nfs4_error_valid_for_op(OP_COMMIT, NFS4ERR_PAYLOAD_LOST));
	ck_assert(nfs4_error_valid_for_op(OP_CHUNK_READ, NFS4ERR_PAYLOAD_LOST));
}
END_TEST

/* An EMPTY entry is a full zero chunk; error entries are not shards. */
START_TEST(test_rpc_read_per_chunk_status)
{
	struct mds_session ds = { 0 };
	const uint8_t fh[] = { 0x57 };
	uint8_t data[16];
	uint32_t nread;

	g_mock_read_status = NFS4ERR_NOENT;
	memset(data, 0xa5, sizeof(data));
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 0);
	ck_assert_uint_eq(nread, 1);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0);

	g_mock_read_hole_payload_id = true;
	memset(data, 0xa5, sizeof(data));
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(data[0], 0xa5);
	g_mock_read_hole_payload_id = false;

	g_mock_read_status = NFS4ERR_PAYLOAD_NOT_ATOMIC;
	memset(data, 0xa5, sizeof(data));
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(data[0], 0xa5);

	g_mock_read_status = NFS4ERR_PAYLOAD_LOST;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 FFV2_ERR_PAYLOAD_LOST);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(data[0], 0xa5);

	g_mock_read_status = -1;
	g_mock_read_op_status = NFS4ERR_PAYLOAD_LOST;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 FFV2_ERR_PAYLOAD_LOST);
	ck_assert_uint_eq(nread, 0);

	g_mock_read_op_status = -1;
	g_mock_compound_status = NFS4ERR_PAYLOAD_LOST;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 FFV2_ERR_PAYLOAD_LOST);
	ck_assert_uint_eq(nread, 0);

	g_mock_compound_status = -1;
	g_mock_read_status = NFS4ERR_PAYLOAD_LOST;
	struct ec_context ctx = build_ctx(false, false);
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 1, data,
				       sizeof(data), sizeof(data), &nread, NULL,
				       NULL),
			 FFV2_ERR_PAYLOAD_LOST);
	ck_assert_uint_eq(nread, 0);

	g_mock_read_status = NFS4ERR_NOENT;
	g_mock_read_nonzero_hole = true;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, NULL, NULL,
				       NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
}
END_TEST

START_TEST(test_rpc_read_publishes_only_validated_reply)
{
	struct mds_session ds = { 0 };
	const uint8_t fh[] = { 0x57 };
	uint8_t data[32];
	chunk_owner4 owners[2], original_owners[2];
	chunk_guard4 guards[2], original_guards[2];
	uint32_t nread = 99;

	memset(data, 0xa5, sizeof(data));
	memset(owners, 0xa5, sizeof(owners));
	memset(guards, 0xa5, sizeof(guards));
	memcpy(original_owners, owners, sizeof(owners));
	memcpy(original_guards, guards, sizeof(guards));
	g_mock_read_status = NFS4_OK;
	g_mock_read_chunk_count = 2;
	g_mock_read_bad_checksum_index = 1;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 2, data, 16,
				       CHECKSUM_ALG_CRC32, sizeof(data), &nread,
				       NULL, owners, guards, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0xa5);
	ck_assert_int_eq(memcmp(owners, original_owners, sizeof(owners)), 0);
	ck_assert_int_eq(memcmp(guards, original_guards, sizeof(guards)), 0);

	g_mock_read_bad_checksum_index = -1;
	g_mock_read_legacy_checksum = true;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 2, data, 16,
				       CHECKSUM_ALG_CRC32, sizeof(data), &nread,
				       NULL, owners, guards, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0xa5);
	ck_assert_int_eq(memcmp(owners, original_owners, sizeof(owners)), 0);
	ck_assert_int_eq(memcmp(guards, original_guards, sizeof(guards)), 0);
	g_mock_read_legacy_checksum = false;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 2, data, 16,
				       CHECKSUM_ALG_CRC32, sizeof(data), &nread,
				       NULL, owners, guards, NULL),
			 0);
	ck_assert_uint_eq(nread, 2);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0);
	ck_assert_uint_eq(owners[0].co_id, 0);
	ck_assert_uint_eq(guards[1].cg_gen_id, 0);
}
END_TEST

START_TEST(test_rpc_read_refuses_non_boolean_eof_before_publication)
{
	struct mds_session ds = { 0 };
	const uint8_t fh[] = { 0x57 };
	uint8_t data[16];
	chunk_owner4 owner, original_owner;
	chunk_guard4 guard, original_guard;
	uint32_t nread;

	g_mock_read_status = NFS4_OK;
	memset(data, 0xa5, sizeof(data));
	memset(&owner, 0xa5, sizeof(owner));
	memset(&guard, 0xa5, sizeof(guard));
	original_owner = owner;
	original_guard = guard;
	g_mock_read_eof_override = 2;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, &owner,
				       &guard, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0xa5);
	ck_assert_mem_eq(&owner, &original_owner, sizeof(owner));
	ck_assert_mem_eq(&guard, &original_guard, sizeof(guard));

	/* The same malformed Boolean is invalid for an empty prefix. */
	g_mock_read_chunk_count = 0;
	nread = 99;
	ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
				       sizeof(data), CHECKSUM_ALG_CRC32,
				       sizeof(data), &nread, NULL, &owner,
				       &guard, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(data[0], 0xa5);
	ck_assert_mem_eq(&owner, &original_owner, sizeof(owner));
	ck_assert_mem_eq(&guard, &original_guard, sizeof(guard));

	g_mock_read_chunk_count = 1;
	for (int eof = FALSE; eof <= TRUE; eof++) {
		g_mock_read_eof_override = eof;
		ck_assert_int_eq(ds_chunk_read(&ds, fh, sizeof(fh), 0, 1, data,
					       sizeof(data), CHECKSUM_ALG_CRC32,
					       sizeof(data), &nread, NULL,
					       &owner, &guard, NULL),
				 0);
		ck_assert_uint_eq(nread, 1);
	}
}
END_TEST

START_TEST(test_rpc_read_full_hole_short_projection)
{
	const uint8_t fh = 0x57;
	uint8_t data[16];
	uint32_t nread = 99;

	g_mock_read_status = NFS4ERR_NOENT;
	g_mock_read_chunk_count = 1;
	g_mock_read_chunk_len = 16;
	memset(data, 0xA5, sizeof(data));
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 1);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], i < 8 ? 0 : 0xA5);

	/* The full-size hole still needs a valid response checksum. */
	g_mock_read_bad_checksum_index = 0;
	nread = 99;
	memset(data, 0xA5, sizeof(data));
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0xA5);
	g_mock_read_bad_checksum_index = -1;

	/* A synthetic EMPTY result cannot shrink to the projection. */
	g_mock_read_chunk_len = 8;
	nread = 99;
	memset(data, 0xA5, sizeof(data));
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0xA5);

	/* An ordinary final data chunk may be eight bytes. */
	g_mock_read_status = NFS4_OK;
	nread = 99;
	ck_assert_int_eq(ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 1);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], i < 8 ? 0 : 0xA5);
}
END_TEST

static int call_chunk_receipt_op(nfs_opnum4 op,
				 const struct authunix_parms *creds)
{
	uint8_t fh = 0x57;
	uint8_t data[16];
	uint8_t verifier[8];
	uint32_t nread = 99;
	stateid4 token = { 0 };
	int ret;

	token.seqid = 0x1234;
	token.other[0] = 0x56;
	memset(data, 0xA5, sizeof(data));
	memset(verifier, 0xA5, sizeof(verifier));
	switch (op) {
	case OP_CHUNK_WRITE:
		ret = ds_chunk_write(g_ds_sess[0], &fh, 1, 0, 16, data, 16, 1,
				     0, 1, CHECKSUM_ALG_CRC32, &token, NULL,
				     creds);
		break;
	case OP_CHUNK_WRITE_REPAIR:
		ret = ds_chunk_write_repair(g_ds_sess[0], &fh, 1, 0, 16, data,
					    16, 1, 0, 1, CHECKSUM_ALG_CRC32,
					    &token, creds);
		break;
	case OP_CHUNK_READ:
		ret = ds_chunk_read(g_ds_sess[0], &fh, 1, 0, 1, data, 16,
				    CHECKSUM_ALG_CRC32, 16, &nread, &token,
				    NULL, NULL, creds);
		ck_assert_uint_eq(nread, 0);
		for (size_t i = 0; i < sizeof(data); i++)
			ck_assert_uint_eq(data[i], 0xA5);
		break;
	case OP_CHUNK_FINALIZE:
		ret = ds_chunk_finalize(g_ds_sess[0], &fh, 1, 0, 1, 1, 1, 0,
					&token, creds);
		break;
	case OP_CHUNK_COMMIT:
		ret = ds_chunk_commit(g_ds_sess[0], &fh, 1, 0, 1, 1, 1, 0,
				      &token, verifier, creds);
		if (ret)
			for (size_t i = 0; i < sizeof(verifier); i++)
				ck_assert_uint_eq(verifier[i], 0xA5);
		break;
	default:
		ck_abort_msg("unexpected CHUNK receipt operation");
		return -EINVAL;
	}
	return ret;
}

START_TEST(test_chunk_receipt_exact_three_op_shape)
{
	static const nfs_opnum4 ops[] = {
		OP_CHUNK_WRITE,	   OP_CHUNK_WRITE_REPAIR, OP_CHUNK_READ,
		OP_CHUNK_FINALIZE, OP_CHUNK_COMMIT,
	};
	static const enum chunk_receipt_case failures[] = {
		CHUNK_RECEIPT_TOP_ERROR,   CHUNK_RECEIPT_TRUNCATED,
		CHUNK_RECEIPT_NULL_ARRAY,  CHUNK_RECEIPT_SEQUENCE_ERROR,
		CHUNK_RECEIPT_PRIOR_ERROR, CHUNK_RECEIPT_WRONG_PRIOR_LABEL,
		CHUNK_RECEIPT_WRONG_LABEL, CHUNK_RECEIPT_FINAL_ERROR,
		CHUNK_RECEIPT_RPC_ERROR,
	};

	for (size_t op = 0; op < sizeof(ops) / sizeof(ops[0]); op++) {
		g_chunk_receipt_op = ops[op];
		for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]);
		     i++) {
			g_chunk_receipt_case = failures[i];
			g_rpc_send_calls = 0;
			ck_assert_int_eq(call_chunk_receipt_op(ops[op], NULL),
					 -EIO);
			ck_assert_int_eq(g_rpc_send_calls, 1);
		}
	}
	for (size_t i = 3; i < sizeof(ops) / sizeof(ops[0]); i++) {
		stateid4 expected = { 0 };

		expected.seqid = 0x1234;
		expected.other[0] = 0x56;
		g_chunk_receipt_op = ops[i];
		g_chunk_receipt_case = CHUNK_RECEIPT_GOOD;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(call_chunk_receipt_op(ops[i], NULL), 0);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		if (ops[i] == OP_CHUNK_FINALIZE) {
			ck_assert(g_chunk_finalize_stateid_seen);
			ck_assert_int_eq(memcmp(&g_chunk_finalize_stateid,
						&expected, sizeof(expected)),
					 0);
		} else {
			ck_assert(g_chunk_commit_stateid_seen);
			ck_assert_int_eq(memcmp(&g_chunk_commit_stateid,
						&expected, sizeof(expected)),
					 0);
		}
	}
}
END_TEST

START_TEST(test_chunk_lifecycle_requires_every_result_slot)
{
	const nfs_opnum4 ops[] = { OP_CHUNK_FINALIZE, OP_CHUNK_COMMIT };
	const enum chunk_receipt_case cases[] = {
		CHUNK_RECEIPT_GOOD,
		CHUNK_RECEIPT_LIFECYCLE_SHORT,
		CHUNK_RECEIPT_LIFECYCLE_BLOCK_ERROR,
		CHUNK_RECEIPT_LIFECYCLE_NULL_STATUS,
	};
	uint8_t fh = 0xaa;
	stateid4 token = { 0 };
	uint8_t verifier[8];

	token.other[0] = 0x56;
	for (size_t op = 0; op < sizeof(ops) / sizeof(ops[0]); op++) {
		g_chunk_receipt_op = ops[op];
		for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			int ret;

			g_chunk_receipt_case = cases[i];
			memset(verifier, 0xa5, sizeof(verifier));
			if (ops[op] == OP_CHUNK_FINALIZE)
				ret = ds_chunk_finalize(g_ds_sess[0], &fh, 1, 0,
							2, 1, 1, 10, &token,
							NULL);
			else
				ret = ds_chunk_commit(g_ds_sess[0], &fh, 1, 0,
						      2, 1, 1, 10, &token,
						      verifier, NULL);
			ck_assert_int_eq(ret, i == 0 ? 0 : -EIO);
			for (size_t j = 0; j < sizeof(verifier); j++)
				ck_assert_uint_eq(verifier[j],
						  ops[op] == OP_CHUNK_COMMIT &&
								  i == 0 ?
							  0x5a :
							  0xa5);
		}
	}
	/* The empty lifecycle request and reply remain well formed. */
	g_chunk_receipt_op = OP_CHUNK_FINALIZE;
	g_chunk_receipt_case = CHUNK_RECEIPT_GOOD;
	ck_assert_int_eq(ds_chunk_finalize(g_ds_sess[0], &fh, 1, 0, 0, 1, 1, 10,
					   &token, NULL),
			 0);
	g_chunk_receipt_op = OP_CHUNK_COMMIT;
	ck_assert_int_eq(ds_chunk_commit(g_ds_sess[0], &fh, 1, 0, 0, 1, 1, 10,
					 &token, verifier, NULL),
			 0);

	uint32_t prior_calls = g_rpc_send_calls;
	ck_assert_int_eq(ds_chunk_finalize(g_ds_sess[0], &fh, 1, 0,
					   CHUNK_MAX_CHUNKS_PER_OP + 1, 1, 1,
					   10, &token, NULL),
			 -E2BIG);
	ck_assert_int_eq(ds_chunk_commit(g_ds_sess[0], &fh, 1, 0, 2, 1, 1,
					 UINT32_MAX, &token, verifier, NULL),
			 -EOVERFLOW);
	ck_assert_int_eq(ds_chunk_finalize(g_ds_sess[0], &fh, 1, UINT64_MAX, 2,
					   1, 1, 10, &token, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(g_rpc_send_calls, prior_calls);
}
END_TEST

START_TEST(test_chunk_rollback_accepted_subset_receipt)
{
	uint8_t fh = 0xaa;
	stateid4 token = { 0 };
	uint32_t accepted[] = { 0, 2 };
	uint32_t duplicate[] = { 0, 0 };
	uint32_t reversed[] = { 2, 0 };
	uint32_t outside[] = { 0, 3 };
	const enum chunk_receipt_case cases[] = {
		CHUNK_RECEIPT_GOOD,
		CHUNK_RECEIPT_LIFECYCLE_SHORT,
		CHUNK_RECEIPT_LIFECYCLE_BLOCK_ERROR,
		CHUNK_RECEIPT_LIFECYCLE_NULL_STATUS,
		CHUNK_RECEIPT_TOP_ERROR,
		CHUNK_RECEIPT_FINAL_ERROR,
		CHUNK_RECEIPT_RPC_ERROR,
	};

	token.other[0] = 0x56;
	g_chunk_receipt_op = OP_CHUNK_ROLLBACK;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		g_chunk_receipt_case = cases[i];
		ck_assert_int_eq(ds_chunk_rollback_accepted(
					 g_ds_sess[0], &fh, 1, 7, 3, 21, 17,
					 100, accepted, 2, &token, NULL),
				 i == 0 ? 0 : -EIO);
		ck_assert_uint_eq(g_rpc_send_calls, i + 1);
	}
	uint32_t prior_calls = g_rpc_send_calls;

	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1, 7, 3,
						    21, 17, 100, NULL, 0,
						    &token, NULL),
			 0);
	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1, 7, 3,
						    21, 17, 100, duplicate, 2,
						    &token, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1, 7, 3,
						    21, 17, 100, reversed, 2,
						    &token, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1, 7, 3,
						    21, 17, 100, outside, 2,
						    &token, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1, 7,
						    CHUNK_MAX_CHUNKS_PER_OP + 1,
						    21, 17, 100, accepted, 2,
						    &token, NULL),
			 -E2BIG);
	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1, 7, 3,
						    21, 17, UINT32_MAX,
						    accepted, 2, &token, NULL),
			 -EOVERFLOW);
	ck_assert_int_eq(ds_chunk_rollback_accepted(g_ds_sess[0], &fh, 1,
						    UINT64_MAX, 3, 21, 17, 100,
						    accepted, 2, &token, NULL),
			 -EOVERFLOW);
	ck_assert_uint_eq(g_rpc_send_calls, prior_calls);
}
END_TEST

START_TEST(test_stripe_refuses_refresh_after_prior_shard_write)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	struct authunix_parms caller = {
		.aup_machname = "ec-layout-refresh-test",
		.aup_uid = 4312,
		.aup_gid = 4313,
	};
	uint8_t fh = 0xa9;
	uint8_t stripe[32] = { 0 };

	mf.mf_fh.nfs_fh4_val = (char *)&fh;
	mf.mf_fh.nfs_fh4_len = 1;
	ctx.ctx_file = mf;
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_k = 2;
	ctx.ctx_layout.el_chunk_size = 16;
	ctx.ctx_encoding = ec_stripe_create(2);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_write_reply_case = WRITE_REPLY_FULL;
	g_stripe_stale_after_first = true;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, NULL, NULL, NULL,
				 NULL, &ctx),
			 -EIO);
	ck_assert_uint_eq(g_stripe_write_calls, 4);
	ck_assert_uint_eq(g_stripe_layoutget_calls, 0);
	g_stripe_stale_after_first = false;
	g_stripe_delay_after_first = true;
	g_stripe_write_calls = 0;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, NULL, NULL, NULL,
				 NULL, &ctx),
			 -EIO);
	ck_assert_uint_eq(g_stripe_write_calls, 2);
	ck_assert_uint_eq(g_stripe_layoutget_calls, 0);

	g_stripe_delay_after_first = false;
	g_stripe_stale_first = true;
	g_stripe_write_calls = 0;
	g_stripe_layoutget_calls = 0;
	g_rpc_auth_present = false;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, &caller, NULL, NULL,
				 NULL, &ctx),
			 -ESTALE);
	ck_assert_uint_eq(g_stripe_write_calls, 3);
	ck_assert_uint_eq(g_stripe_layoutget_calls, 1);
	ck_assert(g_rpc_auth_present);
	ck_assert_uint_eq(g_rpc_auth_uid, caller.aup_uid);
	ck_assert_uint_eq(g_rpc_auth_gid, caller.aup_gid);

	/* A guarded RMW must not refresh the layout under an old guard. */
	g_stripe_write_calls = 0;
	g_stripe_layoutget_calls = 0;
	ctx.ctx_read_owners_valid = true;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, NULL, NULL, NULL,
				 NULL, &ctx),
			 -ESTALE);
	ck_assert_uint_eq(g_stripe_write_calls, 3);
	ck_assert_uint_eq(g_stripe_layoutget_calls, 0);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

START_TEST(test_stripe_rolls_back_exact_mixed_and_prior_accepts)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	uint8_t fh = 0xa9;
	uint8_t stripe[32] = { 0 };

	mf.mf_fh.nfs_fh4_val = (char *)&fh;
	mf.mf_fh.nfs_fh4_len = 1;
	ctx.ctx_file = mf;
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_k = 2;
	ctx.ctx_layout.el_chunk_size = 8;
	ctx.ctx_encoding = ec_stripe_create(2);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_write_reply_case = WRITE_REPLY_FULL;
	g_stripe_mixed_second = true;
	g_stripe_rollback_reply = true;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, NULL, NULL, NULL,
				 NULL, &ctx),
			 -EIO);
	ck_assert_uint_eq(g_stripe_write_calls, 2);
	ck_assert_uint_eq(g_stripe_rollback_calls, 2);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[0], 0x1235);
	ck_assert_uint_eq(g_stripe_rollback_accepted[0], 1);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[1], 0x1234);
	ck_assert_uint_eq(g_stripe_rollback_accepted[1], 2);
	ck_assert_uint_eq(g_stripe_layoutget_calls, 0);

	/* A failed discharge of the mixed shard must not skip the earlier
	 * fully accepted shard.  Neither outcome permits a write retry. */
	g_write_reply_case = WRITE_REPLY_FULL;
	g_stripe_write_calls = 0;
	g_stripe_rollback_calls = 0;
	g_stripe_rollback_cohort = 0;
	g_stripe_rollback_fail_call = 1;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, NULL, NULL, NULL,
				 NULL, &ctx),
			 -EIO);
	ck_assert_uint_eq(g_stripe_write_calls, 2);
	ck_assert_uint_eq(g_stripe_rollback_calls, 2);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[0], 0x1235);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[1], 0x1234);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

START_TEST(test_stripe_rolls_back_after_finalize_failure)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	uint8_t fh = 0xa9;
	uint8_t stripe[32] = { 0 };

	mf.mf_fh.nfs_fh4_val = (char *)&fh;
	mf.mf_fh.nfs_fh4_len = 1;
	ctx.ctx_file = mf;
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_k = 2;
	ctx.ctx_layout.el_chunk_size = 8;
	ctx.ctx_encoding = ec_stripe_create(2);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_write_reply_case = WRITE_REPLY_FULL;
	g_chunk_receipt_op = OP_CHUNK_FINALIZE;
	g_chunk_receipt_case = CHUNK_RECEIPT_RPC_ERROR;
	g_stripe_rollback_reply = true;
	ck_assert_int_eq(ec_write_stripe_with_file(
				 g_ds_sess[0], &mf, 0, stripe, sizeof(stripe),
				 2, 0, EC_ENCODING_STRIPE,
				 LAYOUT4_FLEX_FILES_V2, 16, NULL, NULL, NULL,
				 NULL, &ctx),
			 -EIO);
	ck_assert_uint_eq(g_stripe_rollback_calls, 2);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[0], 0x1235);
	ck_assert_uint_eq(g_stripe_rollback_accepted[0], 2);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[1], 0x1234);
	ck_assert_uint_eq(g_stripe_rollback_accepted[1], 2);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

START_TEST(test_whole_file_retry_accounts_for_earlier_stripes)
{
	ck_assert(ec_write_stripe_retry_safe(0, 0));
	ck_assert(!ec_write_stripe_retry_safe(0, 1));
	ck_assert(!ec_write_stripe_retry_safe(1, 0));
	ck_assert(!ec_write_stripe_retry_safe(1, 1));
}
END_TEST

START_TEST(test_whole_file_discharge_walk_keeps_stripe_owners)
{
	struct ec_context ctx = build_ctx(false, false);
	struct ps_chunk_write_observation *obs = calloc(1, sizeof(*obs));

	ck_assert_ptr_nonnull(obs);
	ctx.ctx_k = 2;
	ctx.ctx_cohort_id = 77;
	ctx.ctx_layout.el_chunk_size = 8;
	ctx.ctx_layout.el_mirrors[0].em_data_stateid.seqid = 17;
	ctx.ctx_layout.el_mirrors[1].em_data_stateid.seqid = 18;
	ctx.ctx_encoding = ec_stripe_create(2);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	obs->valid = true;
	obs->requested_count = 2;
	obs->accepted_count = 1;
	obs->accepted_indices[0] = 0;
	g_stripe_rollback_reply = true;
	g_stripe_check_authority = true;
	g_stripe_rollback_max_calls = 4;
	ck_assert_int_eq(
		ec_rollback_whole_file_known(&ctx, 1, 1, 1, 2, 8, 16, obs), 0);
	ck_assert_uint_eq(g_stripe_rollback_calls, 4);
	ck_assert_uint_eq(g_stripe_rollback_offsets[0], 2);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[0], 0x1235);
	ck_assert_uint_eq(g_stripe_rollback_accepted[0], 1);
	ck_assert_uint_eq(g_stripe_rollback_offsets[1], 2);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[1], 0x1234);
	ck_assert_uint_eq(g_stripe_rollback_accepted[1], 2);
	ck_assert_uint_eq(g_stripe_rollback_offsets[2], 0);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[2], 0x1235);
	ck_assert_uint_eq(g_stripe_rollback_accepted[2], 2);
	ck_assert_uint_eq(g_stripe_rollback_offsets[3], 0);
	ck_assert_uint_eq(g_stripe_rollback_mirrors[3], 0x1234);
	ck_assert_uint_eq(g_stripe_rollback_accepted[3], 2);

	/* FINALIZE failed after both stripes completed: no extra current
	 * stripe may be inferred from the last successful shard count. */
	g_stripe_rollback_calls = 0;
	g_stripe_rollback_cohort = 0;
	ck_assert_int_eq(
		ec_rollback_whole_file_known(&ctx, 2, 0, -1, 2, 8, 16, obs), 0);
	ck_assert_uint_eq(g_stripe_rollback_calls, 4);
	ck_assert_uint_eq(g_stripe_rollback_offsets[0], 2);
	ck_assert_uint_eq(g_stripe_rollback_offsets[1], 2);
	ck_assert_uint_eq(g_stripe_rollback_offsets[2], 0);
	ck_assert_uint_eq(g_stripe_rollback_offsets[3], 0);

	/* An uncertain current write never becomes a proved discharge,
	 * even when every earlier accepted shard is rolled back. */
	obs->valid = false;
	g_stripe_rollback_calls = 0;
	g_stripe_rollback_cohort = 0;
	ck_assert_int_eq(ec_rollback_whole_file_known(&ctx, 1, 0, 0, 2, 8, 16,
						      obs),
			 -EIO);
	ck_assert_uint_eq(g_stripe_rollback_calls, 2);
	ck_assert_uint_eq(g_stripe_rollback_offsets[0], 0);
	ck_assert_uint_eq(g_stripe_rollback_offsets[1], 0);
	ec_encoding_destroy(ctx.ctx_encoding);
	free(obs);
}
END_TEST

START_TEST(test_chunk_carriers_forward_selected_rpc_credentials)
{
	static const nfs_opnum4 ops[] = {
		OP_CHUNK_WRITE,	   OP_CHUNK_WRITE_REPAIR, OP_CHUNK_READ,
		OP_CHUNK_FINALIZE, OP_CHUNK_COMMIT,
	};
	struct authunix_parms auth = {
		.aup_machname = (char *)"ffv2",
		.aup_uid = 4001,
		.aup_gid = 5001,
	};

	for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		g_chunk_receipt_op = ops[i];
		g_chunk_receipt_case = CHUNK_RECEIPT_RPC_ERROR;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(call_chunk_receipt_op(ops[i], &auth), -EIO);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		ck_assert(g_rpc_auth_present);
		ck_assert(g_rpc_auth_ffv2);
		ck_assert_uint_eq(g_rpc_auth_uid, auth.aup_uid);
		ck_assert_uint_eq(g_rpc_auth_gid, auth.aup_gid);
	}
}
END_TEST

START_TEST(test_chunk_lifecycle_refuses_missing_data_stateid)
{
	uint8_t fh = 0x57;
	uint8_t verifier[8] = { 0 };

	g_rpc_send_calls = 0;
	ck_assert_int_eq(ds_chunk_finalize(g_ds_sess[0], &fh, 1, 0, 1, 1, 1, 0,
					   NULL, NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_chunk_commit(g_ds_sess[0], &fh, 1, 0, 1, 1, 1, 0,
					 NULL, verifier, NULL),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
}
END_TEST

/*
 * Mirror 1 is em_local=false: the hook condition fails, dispatch
 * falls through to ds_chunk_write -> mds_compound_send_with_auth.
 * The chokepoint stub records the call and returns -EIO; ec_chunk_write
 * surfaces -EIO without retrying (the loop exits early on != -ESTALE).
 * Counter stays at 0 -- no short-circuit fired.
 */
START_TEST(test_v2_passthrough_ec_gate)
{
	struct ec_layout layout = {
		.el_layout_type = LAYOUT4_FLEX_FILES_V2,
		.el_coding_type = FFV2_ENCODING_PASSTHROUGH,
		.el_k = 1,
		.el_m = 0,
		.el_nstripes = 1,
		.el_nlayout_mirrors = 1,
		.el_nmirrors = 1,
	};

	ck_assert_int_eq(ec_layout_validate_request(&layout, 1, 0,
						    EC_ENCODING_STRIPE),
			 -EOPNOTSUPP);
	/* The same geometry remains usable for ordinary FFv1 I/O. */
	layout.el_layout_type = LAYOUT4_FLEX_FILES;
	ck_assert_int_eq(ec_layout_validate_request(&layout, 1, 0,
						    EC_ENCODING_STRIPE),
			 0);
	/* Encoded FFv2 paths retain their existing one-mirror contract. */
	layout.el_layout_type = LAYOUT4_FLEX_FILES_V2;
	layout.el_coding_type = FFV2_ENCODING_RS_VANDERMONDE;
	layout.el_k = 4;
	layout.el_m = 2;
	layout.el_nmirrors = 6;
	ck_assert_int_eq(
		ec_layout_validate_request(&layout, 4, 2, EC_ENCODING_RS), 0);
}
END_TEST

START_TEST(test_v2_plain_helpers_refuse_legacy_ds_transport)
{
	uint8_t byte = 0x5A;
	size_t out_len = 17;

	/* NULL session/path make an accidental MDS or DS dispatch fail this
	 * test; the FFv2 refusal must precede either operation. */
	ck_assert_int_eq(plain_write(NULL, NULL, &byte, 1,
				     LAYOUT4_FLEX_FILES_V2),
			 -EINVAL);
	ck_assert_int_eq(plain_read(NULL, NULL, &byte, 1, &out_len,
				    LAYOUT4_FLEX_FILES_V2),
			 -EINVAL);
	ck_assert_uint_eq(out_len, 17);
	ck_assert_uint_eq(byte, 0x5A);
	ck_assert_int_eq(g_rpc_send_calls, 0);
}
END_TEST

static struct ec_context plain_mirror_write_ctx(void)
{
	struct ec_context ctx = { 0 };

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES_V2;
	ctx.ctx_layout.el_coding_type = FFV2_ENCODING_PASSTHROUGH;
	ctx.ctx_layout.el_flags = FFV2_FLAGS_WRITE_ONE_MIRROR;
	ctx.ctx_layout.el_nmirrors = 2;
	ctx.ctx_layout.el_nlayout_mirrors = 2;
	ctx.ctx_layout.el_mirrors = g_mirrors;
	ctx.ctx_ds_sess = g_ds_sess;
	for (size_t i = 0; i < 2; i++) {
		g_mirrors[i].em_fh[0] = 0x50 + i;
		g_mirrors[i].em_deviceid[0] = 0x60 + i;
		g_mirrors[i].em_flags = FFV2_DS_FLAGS_ACTIVE;
		g_mirrors[i].em_data_stateid_present = true;
		g_mirrors[i].em_synthetic_ids_valid = true;
		g_mirrors[i].em_tight_coupled = i == 0;
		g_mirrors[i].em_data_stateid.seqid = i == 0 ? 0x1234 : 0;
		g_mirrors[i].em_data_stateid.other[0] = i == 0 ? 1 : 0;
	}
	return ctx;
}

START_TEST(test_v2_plain_write_all_mirrors_and_chunks)
{
	struct ec_context ctx = plain_mirror_write_ctx();
	uint8_t data[4100];
	uint32_t failed = UINT32_MAX;

	memset(data, 0x31, 4096);
	memset(data + 4096, 0x32, 4);
	g_plain_reply_case = PLAIN_WRITE_MIRRORS;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, data, sizeof(data),
						   &failed),
			 0);
	ck_assert_int_eq(g_plain_mirror_write_calls, 4);
	ck_assert_uint_eq(failed, UINT32_MAX);
	ck_assert_int_eq(g_rpc_send_calls, 4);
}
END_TEST

START_TEST(test_v2_plain_write_stops_at_second_mirror_error)
{
	struct ec_context ctx = plain_mirror_write_ctx();
	uint8_t data[4100] = { 0 };
	uint32_t failed = UINT32_MAX;

	memset(data, 0x31, 4096);
	memset(data + 4096, 0x32, 4);
	g_plain_reply_case = PLAIN_WRITE_MIRRORS_FAIL_SECOND;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, data, sizeof(data),
						   &failed),
			 -EREMOTEIO);
	ck_assert_int_eq(g_plain_mirror_write_calls, 2);
	ck_assert_uint_eq(failed, 1);
	ck_assert_int_eq(g_rpc_send_calls, 2);
}
END_TEST

START_TEST(test_v2_plain_write_reports_failed_mirror)
{
	struct ec_context ctx = plain_mirror_write_ctx();
	uint8_t data[4100];
	char fh = 0x5A;

	memset(data, 0x31, 4096);
	memset(data + 4096, 0x32, 4);
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_file.mf_fh.nfs_fh4_val = &fh;
	ctx.ctx_file.mf_fh.nfs_fh4_len = 1;
	g_plain_reply_case = PLAIN_WRITE_MIRRORS_FAIL_SECOND;
	ck_assert_int_eq(ec_v2_plain_write_reported(&ctx, data, sizeof(data)),
			 -EREMOTEIO);
	ck_assert_int_eq(g_plain_mirror_write_calls, 2);
	ck_assert_int_eq(g_plain_layout_error_calls, 1);
	ck_assert_int_eq(g_rpc_send_calls, 3);
}
END_TEST

START_TEST(test_v2_plain_write_preflights_every_destination)
{
	struct ec_context ctx = plain_mirror_write_ctx();
	uint8_t data = 0x31;
	uint32_t failed = UINT32_MAX;

	g_plain_reply_case = PLAIN_WRITE_MIRRORS;
	g_mirrors[1].em_fh_len = 0;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, &data, 1, &failed),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	g_mirrors[1].em_fh_len = 1;
	g_mirrors[1].em_data_stateid_present = false;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, &data, 1, &failed),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	g_mirrors[1].em_data_stateid_present = true;
	g_mirrors[1].em_flags = FFV2_DS_FLAGS_UNAVAILABLE;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, &data, 1, &failed),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	g_mirrors[1].em_flags = FFV2_DS_FLAGS_ACTIVE;
	g_mirrors[1].em_synthetic_ids_valid = false;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, &data, 1, &failed),
			 -EACCES);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	g_mirrors[1].em_synthetic_ids_valid = true;
	ctx.ctx_layout.el_coding_type = FFV2_ENCODING_REPLICATED;
	ck_assert_int_eq(ec_v2_plain_write_mirrors(&ctx, &data, 1, &failed),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	ck_assert_uint_eq(failed, UINT32_MAX);
}
END_TEST

static char g_plain_mds_fh = 0x5A;

static struct ec_context plain_mirror_read_ctx(void)
{
	struct ec_context ctx = plain_mirror_write_ctx();

	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_file.mf_fh.nfs_fh4_val = &g_plain_mds_fh;
	ctx.ctx_file.mf_fh.nfs_fh4_len = 1;
	return ctx;
}

START_TEST(test_v2_plain_read_continuation_and_failover)
{
	static const struct {
		enum mirror_read_case mode;
		uint64_t size;
		bool change_after_first;
		int result;
		int read_calls;
		int size_calls;
		int reports;
		size_t out_len;
		int source;
	} cases[] = {
		{ MIRROR_READ_SHORT, 4, false, 0, 2, 1, 0, 4, 0 },
		{ MIRROR_READ_EOF, 2, false, 0, 1, 2, 0, 2, 0 },
		{ MIRROR_READ_EARLY_EOF, 4, false, 0, 2, 2, 1, 4, 1 },
		{ MIRROR_READ_RPC_FAIL, 4, false, 0, 2, 1, 1, 4, 1 },
		{ MIRROR_READ_ZERO, 4, false, 0, 4, 1, 0, 4, 1 },
		{ MIRROR_READ_CHANGE, 2, true, 0, 2, 3, 0, 2, 1 },
		{ MIRROR_READ_ALL_EARLY, 4, false, -EIO, 2, 3, 2, 99, -1 },
		{ MIRROR_READ_FULL_EOF, 4, false, 0, 1, 2, 0, 4, 0 },
		{ MIRROR_READ_FULL_EOF_CONFLICT, 2, false, 0, 2, 3, 1, 2, 1 },
	};
	struct ec_context ctx = plain_mirror_read_ctx();

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
		size_t out_len = 99;

		g_size_reply_case = SIZE_REPLY_CHANGE_GOOD;
		g_mirror_read_case = cases[i].mode;
		g_size_size_value = cases[i].size;
		g_size_change_after_first = cases[i].change_after_first;
		g_size_calls = 0;
		g_mirror_read_calls = 0;
		g_read_layout_error_calls = 0;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(ec_v2_plain_read_mirrors(
					 &ctx, data, sizeof(data), &out_len),
				 cases[i].result);
		ck_assert_int_eq(g_mirror_read_calls, cases[i].read_calls);
		ck_assert_int_eq(g_size_calls, cases[i].size_calls);
		ck_assert_int_eq(g_read_layout_error_calls, cases[i].reports);
		ck_assert_int_eq(g_rpc_send_calls, cases[i].read_calls +
							   cases[i].size_calls +
							   cases[i].reports);
		ck_assert_uint_eq(out_len, cases[i].out_len);
		if (cases[i].result == 0) {
			for (size_t j = 0; j < out_len; j++)
				ck_assert_uint_eq(data[j],
						  0x41 + cases[i].source);
		}
	}
}
END_TEST

START_TEST(test_v2_plain_read_preflight_and_size_error)
{
	struct ec_context ctx = plain_mirror_read_ctx();
	uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
	size_t out_len = 99;

	g_mirror_read_case = MIRROR_READ_RPC_FAIL;
	g_mirrors[0].em_flags = FFV2_DS_FLAGS_UNAVAILABLE;
	g_mirrors[1].em_flags = FFV2_DS_FLAGS_UNAVAILABLE;
	ck_assert_int_eq(ec_v2_plain_read_mirrors(&ctx, data, sizeof(data),
						  &out_len),
			 -ENODATA);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	g_mirrors[1].em_flags = FFV2_DS_FLAGS_ACTIVE;
	g_mirrors[1].em_synthetic_ids_valid = false;
	ck_assert_int_eq(ec_v2_plain_read_mirrors(&ctx, data, sizeof(data),
						  &out_len),
			 -EACCES);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	g_mirrors[1].em_synthetic_ids_valid = true;
	g_size_reply_case = SIZE_REPLY_CHANGE_RPC_ERROR;
	ck_assert_int_eq(ec_v2_plain_read_mirrors(&ctx, data, sizeof(data),
						  &out_len),
			 -EIO);
	ck_assert_int_eq(g_mirror_read_calls, 0);
	ck_assert_uint_eq(out_len, 99);
	for (size_t j = 0; j < sizeof(data); j++)
		ck_assert_uint_eq(data[j], 0xA5);
}
END_TEST

START_TEST(test_v2_plain_read_crosses_rpc_chunk_boundary)
{
	struct ec_context ctx = plain_mirror_read_ctx();
	uint8_t data[4100] = { 0 };
	size_t out_len = 99;

	g_size_reply_case = SIZE_REPLY_CHANGE_GOOD;
	g_size_size_value = sizeof(data);
	g_mirror_read_case = MIRROR_READ_CHUNK_BOUNDARY;
	ck_assert_int_eq(ec_v2_plain_read_mirrors(&ctx, data, sizeof(data),
						  &out_len),
			 0);
	ck_assert_uint_eq(out_len, sizeof(data));
	ck_assert_int_eq(g_mirror_read_calls, 2);
	ck_assert_int_eq(g_size_calls, 1);
	ck_assert_int_eq(g_read_layout_error_calls, 0);
	ck_assert_uint_eq(data[0], 0x41);
	ck_assert_uint_eq(data[4095], 0x41);
	ck_assert_uint_eq(data[4096], 0x41);
	ck_assert_uint_eq(data[4099], 0x41);
}
END_TEST

START_TEST(test_v42_plain_write_receipt)
{
	static const struct {
		enum plain_reply_case reply;
		int result;
	} cases[] = {
		{ PLAIN_WRITE_GOOD, 0 },
		{ PLAIN_WRITE_SHORT, -EIO },
		{ PLAIN_WRITE_WEAK, -EIO },
		{ PLAIN_WRITE_ERROR, -EREMOTEIO },
	};
	uint8_t fh = 0x5A;
	uint8_t data[4] = { 0x31, 0x32, 0x33, 0x34 };
	stateid4 stid = { .seqid = 0x1234 };

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		g_plain_reply_case = cases[i].reply;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(ds_v42_plain_write_once(g_ds_sess[0], &fh, 1,
							 &stid, 17, data,
							 sizeof(data), NULL),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
	}
	ck_assert_uint_eq(data[0], 0x31);
	g_plain_reply_case = PLAIN_WRITE_GOOD;
	g_plain_prior_error = 1; /* malformed prior SEQUENCE status */
	g_rpc_send_calls = 0;
	ck_assert_int_eq(ds_v42_plain_write_once(g_ds_sess[0], &fh, 1, &stid,
						 17, data, sizeof(data), NULL),
			 -EPROTO);
	ck_assert_int_eq(g_rpc_send_calls, 1);
}
END_TEST

START_TEST(test_v42_plain_read_receipt)
{
	static const struct {
		enum plain_reply_case reply;
		int result;
		uint32_t got;
		bool eof;
	} cases[] = {
		{ PLAIN_READ_FULL, 0, 4, false },
		{ PLAIN_READ_SHORT, 0, 2, false },
		{ PLAIN_READ_EOF, 0, 2, true },
		{ PLAIN_READ_OVERSIZE, -EPROTO, 99, true },
		{ PLAIN_READ_NULL_DATA, -EPROTO, 99, true },
		{ PLAIN_READ_BAD_EOF, -EPROTO, 99, true },
		{ PLAIN_READ_ERROR, -EREMOTEIO, 99, true },
		{ PLAIN_READ_TRUNCATED, -EPROTO, 99, true },
		{ PLAIN_RPC_ERROR, -EIO, 99, true },
	};
	uint8_t fh = 0x5A;
	stateid4 stid = { .seqid = 0x1234 };

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
		uint32_t got = 99;
		bool eof = true;

		g_plain_reply_case = cases[i].reply;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(ds_v42_plain_read_once(
					 g_ds_sess[0], &fh, 1, &stid, 17, data,
					 sizeof(data), &got, &eof, NULL),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		ck_assert_uint_eq(got, cases[i].got);
		ck_assert_int_eq(eof, cases[i].eof);
		for (size_t j = 0; j < sizeof(data); j++)
			ck_assert_uint_eq(data[j],
					  j < (cases[i].result == 0 ? got : 0) ?
						  0x42 :
						  0xA5);
	}
	{
		uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
		uint32_t got = 99;
		bool eof = true;

		g_plain_reply_case = PLAIN_READ_FULL;
		g_plain_prior_error = 2; /* malformed prior PUTFH status */
		g_rpc_send_calls = 0;
		ck_assert_int_eq(ds_v42_plain_read_once(
					 g_ds_sess[0], &fh, 1, &stid, 17, data,
					 sizeof(data), &got, &eof, NULL),
				 -EPROTO);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		ck_assert_uint_eq(got, 99);
		ck_assert_int_eq(eof, true);
		ck_assert_uint_eq(data[0], 0xA5);
	}
}
END_TEST

START_TEST(test_v42_plain_rpc_input_bounds)
{
	uint8_t fh = 0x5A;
	uint8_t data[4] = { 0 };
	uint32_t got = 99;
	bool eof = true;
	stateid4 stid = { .seqid = 0x1234 };

	ck_assert_int_eq(ds_v42_plain_write_once(g_ds_sess[0], &fh, 0, &stid,
						 17, data, sizeof(data), NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_v42_plain_write_once(g_ds_sess[0], &fh, 1, &stid,
						 UINT64_MAX, data, sizeof(data),
						 NULL),
			 -EINVAL);
	ck_assert_int_eq(ds_v42_plain_read_once(g_ds_sess[0], &fh, 1, &stid,
						UINT64_MAX, data, sizeof(data),
						&got, &eof, NULL),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
	ck_assert_uint_eq(got, 99);
	ck_assert_int_eq(eof, true);
}
END_TEST

START_TEST(test_mds_size_observation_receipt)
{
	static const struct {
		enum size_reply_case reply;
		int result;
	} cases[] = {
		{ SIZE_REPLY_GOOD, 0 },
		{ SIZE_REPLY_MISSING, -EPROTO },
		{ SIZE_REPLY_SHORT, -EPROTO },
		{ SIZE_REPLY_PRIOR_ERROR, -EPROTO },
		{ SIZE_REPLY_OP_ERROR, -EREMOTEIO },
		{ SIZE_REPLY_TRUNCATED, -EPROTO },
		{ SIZE_REPLY_RPC_ERROR, -EIO },
	};
	char fh = 0x5A;
	struct mds_file mf = { 0 };

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint64_t size = 99;

		g_size_reply_case = cases[i].reply;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(mds_file_get_size(g_ds_sess[0], &mf, &size),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		ck_assert(size ==
			  (cases[i].result == 0 ? 0x123456789abcdef0ULL : 99));
	}
	g_size_reply_case = SIZE_REPLY_NONE;
	g_rpc_send_calls = 0;
	ck_assert_int_eq(mds_file_get_size(NULL, &mf, NULL), -EINVAL);
	ck_assert_int_eq(mds_file_get_size(g_ds_sess[0], NULL, NULL), -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_mds_change_size_observation_receipt)
{
	static const struct {
		enum size_reply_case reply;
		int result;
	} cases[] = {
		{ SIZE_REPLY_CHANGE_GOOD, 0 },
		{ SIZE_REPLY_CHANGE_MISSING, -EPROTO },
		{ SIZE_REPLY_CHANGE_SHORT, -EPROTO },
		{ SIZE_REPLY_CHANGE_PRIOR_ERROR, -EPROTO },
		{ SIZE_REPLY_CHANGE_OP_ERROR, -EREMOTEIO },
		{ SIZE_REPLY_CHANGE_TRUNCATED, -EPROTO },
		{ SIZE_REPLY_CHANGE_RPC_ERROR, -EIO },
		{ SIZE_REPLY_CHANGE_EXTRA_MASK, -EPROTO },
	};
	char fh = 0x5A;
	struct mds_file mf = { 0 };

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint64_t change = 77, size = 99;

		g_size_reply_case = cases[i].reply;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(mds_file_get_change_size(g_ds_sess[0], &mf,
							  &change, &size),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		ck_assert(change ==
			  (cases[i].result == 0 ? 0x0102030405060708ULL : 77));
		ck_assert(size ==
			  (cases[i].result == 0 ? 0x123456789abcdef0ULL : 99));
	}
	g_size_reply_case = SIZE_REPLY_NONE;
	g_rpc_send_calls = 0;
	ck_assert_int_eq(mds_file_get_change_size(g_ds_sess[0], &mf, NULL,
						  NULL),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_mds_layoutreturn_receipt)
{
	static const struct {
		enum cleanup_reply_case reply;
		int result;
	} cases[] = {
		{ CLEANUP_REPLY_GOOD, 0 },
		{ CLEANUP_REPLY_TOP_ERROR, -EREMOTEIO },
		{ CLEANUP_REPLY_TRUNCATED, -EPROTO },
		{ CLEANUP_REPLY_PRIOR_ERROR, -EPROTO },
		{ CLEANUP_REPLY_OP_ERROR, -EREMOTEIO },
		{ CLEANUP_REPLY_WRONG_LABEL, -EPROTO },
		{ CLEANUP_REPLY_RPC_ERROR, -EIO },
	};
	char fh = 0x5A;
	struct mds_file mf = { 0 };
	struct ec_layout layout = { .el_layout_type = LAYOUT4_FLEX_FILES_V2 };

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		g_cleanup_reply_case = cases[i].reply;
		g_cleanup_op = OP_LAYOUTRETURN;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(mds_layout_return(g_ds_sess[0], &mf, NULL,
						   &layout),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
	}
}
END_TEST

START_TEST(test_mds_close_receipt_and_local_release)
{
	static const struct {
		enum cleanup_reply_case reply;
		int result;
	} cases[] = {
		{ CLEANUP_REPLY_GOOD, 0 },
		{ CLEANUP_REPLY_TOP_ERROR, -EREMOTEIO },
		{ CLEANUP_REPLY_TRUNCATED, -EPROTO },
		{ CLEANUP_REPLY_PRIOR_ERROR, -EPROTO },
		{ CLEANUP_REPLY_OP_ERROR, -EREMOTEIO },
		{ CLEANUP_REPLY_WRONG_LABEL, -EPROTO },
		{ CLEANUP_REPLY_RPC_ERROR, -EIO },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct mds_file mf = { 0 };

		mf.mf_fh.nfs_fh4_val = malloc(1);
		ck_assert_ptr_nonnull(mf.mf_fh.nfs_fh4_val);
		mf.mf_fh.nfs_fh4_val[0] = 0x5A;
		mf.mf_fh.nfs_fh4_len = 1;
		g_cleanup_reply_case = cases[i].reply;
		g_cleanup_op = OP_CLOSE;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(mds_file_close(g_ds_sess[0], &mf),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
		ck_assert_ptr_null(mf.mf_fh.nfs_fh4_val);
		ck_assert_uint_eq(mf.mf_fh.nfs_fh4_len, 0);
	}
}
END_TEST

START_TEST(test_mds_layouterror_receipt)
{
	static const struct {
		enum cleanup_reply_case reply;
		int result;
	} cases[] = {
		{ CLEANUP_REPLY_GOOD, 0 },
		{ CLEANUP_REPLY_TOP_ERROR, -EREMOTEIO },
		{ CLEANUP_REPLY_TRUNCATED, -EPROTO },
		{ CLEANUP_REPLY_PRIOR_ERROR, -EPROTO },
		{ CLEANUP_REPLY_OP_ERROR, -EREMOTEIO },
		{ CLEANUP_REPLY_WRONG_LABEL, -EPROTO },
		{ CLEANUP_REPLY_RPC_ERROR, -EIO },
	};
	char fh = 0x5A;
	struct mds_file mf = { 0 };
	struct ec_layout layout = {
		.el_nmirrors = 1,
		.el_mirrors = g_mirrors,
	};

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		g_cleanup_reply_case = cases[i].reply;
		g_cleanup_op = OP_LAYOUTERROR;
		g_rpc_send_calls = 0;
		ck_assert_int_eq(mds_layout_error(g_ds_sess[0], &mf, &layout, 0,
						  NFS4ERR_IO, OP_READ),
				 cases[i].result);
		ck_assert_int_eq(g_rpc_send_calls, 1);
	}
	g_rpc_send_calls = 0;
	ck_assert_int_eq(mds_layout_error(g_ds_sess[0], &mf, &layout, 1,
					  NFS4ERR_IO, OP_READ),
			 -EINVAL);
	ck_assert_int_eq(g_rpc_send_calls, 0);
}
END_TEST

START_TEST(test_v2_replicated_mirror_geometry)
{
	struct ec_layout layout = {
		.el_layout_type = LAYOUT4_FLEX_FILES_V2,
		.el_coding_type = FFV2_ENCODING_REPLICATED,
		.el_k = 2,
		.el_m = 0,
		.el_nstripes = 1,
		.el_nlayout_mirrors = 2,
		.el_nmirrors = 2,
	};

	ck_assert_int_eq(ec_layout_validate_request(&layout, 2, 0,
						    EC_ENCODING_REPLICATED),
			 0);
	layout.el_nlayout_mirrors = 1;
	ck_assert_int_eq(ec_layout_validate_request(&layout, 2, 0,
						    EC_ENCODING_REPLICATED),
			 -EINVAL);
	layout.el_nlayout_mirrors = 2;
	layout.el_coding_type = FFV2_ENCODING_RS_VANDERMONDE;
	layout.el_m = 1;
	layout.el_nmirrors = 3;
	ck_assert_int_eq(ec_layout_validate_request(&layout, 2, 1,
						    EC_ENCODING_RS),
			 -EINVAL);
	layout.el_nlayout_mirrors = 1;
	ck_assert_int_eq(
		ec_layout_validate_request(&layout, 2, 1, EC_ENCODING_RS), 0);
}
END_TEST

START_TEST(test_v2_replicated_valid_checksums_cannot_elect_copy)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	char fh = 0x5A;
	uint8_t output[16];

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_file = mf;
	ctx.ctx_k = 2;
	ctx.ctx_m = 0;
	ctx.ctx_layout.el_chunk_size = sizeof(output);
	ctx.ctx_layout.el_coding_type = FFV2_ENCODING_REPLICATED;
	ctx.ctx_encoding = ec_mirror_create(2);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_mirrors[0].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_mock_replica_payload = true;

	/* Both checksums cover the same payload: ordinary success. */
	memset(output, 0xA5, sizeof(output));
	ck_assert_int_eq(ec_read_stripe_with_file(
				 g_ds_sess[0], &mf, 0, output, sizeof(output),
				 2, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, sizeof(output), NULL,
				 NULL, &ctx),
			 0);
	ck_assert_uint_eq(g_read_calls, 2);
	ck_assert_int_eq(g_rpc_send_calls, 2);
	for (size_t i = 0; i < sizeof(output); i++)
		ck_assert_uint_eq(output[i], 0x3A);

	/* Each reply now has a valid checksum for different bytes. */
	g_mock_replica_diverge = true;
	g_read_calls = 0;
	g_rpc_send_calls = 0;
	memset(output, 0xA5, sizeof(output));
	ck_assert_int_eq(ec_read_stripe_with_file(
				 g_ds_sess[0], &mf, 0, output, sizeof(output),
				 2, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, sizeof(output), NULL,
				 NULL, &ctx),
			 -EIO);
	ck_assert_uint_eq(g_read_calls, 2);
	ck_assert_int_eq(g_rpc_send_calls, 2);
	for (size_t i = 0; i < sizeof(output); i++)
		ck_assert_uint_eq(output[i], 0xA5);

	/* A corrupt second checksum is rejected before the comparison. */
	g_mock_replica_corrupt_second = true;
	g_cleanup_reply_case = CLEANUP_REPLY_GOOD;
	g_cleanup_op = OP_LAYOUTERROR;
	g_read_calls = 0;
	g_rpc_send_calls = 0;
	memset(output, 0xA5, sizeof(output));
	ck_assert_int_eq(ec_read_stripe_with_file(
				 g_ds_sess[0], &mf, 0, output, sizeof(output),
				 2, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, sizeof(output), NULL,
				 NULL, &ctx),
			 0);
	ck_assert_uint_eq(g_read_calls, 2);
	ck_assert_int_eq(g_rpc_send_calls, 3); /* two reads, one report */
	for (size_t i = 0; i < sizeof(output); i++)
		ck_assert_uint_eq(output[i], 0x3A);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

START_TEST(test_rs_rmw_guard_requires_complete_single_block_reads)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	char fh = 0x5b;
	uint8_t output[32];

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_file = mf;
	ctx.ctx_k = 1;
	ctx.ctx_m = 1;
	ctx.ctx_layout.el_chunk_size = 16;
	ctx.ctx_encoding = ec_rs_create(1, 1);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_mirrors[0].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;

	/* The matched, single-block data-shard read carries a guard. */
	ck_assert_int_eq(ec_read_stripe_with_file(g_ds_sess[0], &mf, 0, output,
						  16, 1, 1, EC_ENCODING_RS,
						  LAYOUT4_FLEX_FILES_V2, 16,
						  NULL, NULL, &ctx),
			 0);
	ck_assert(ctx.ctx_read_owners_valid);

	/* A larger shard has two blocks but this context has one guard. */
	g_mock_read_chunk_count = 2;
	g_read_calls = 0;
	ck_assert_int_eq(ec_read_stripe_with_file(g_ds_sess[0], &mf, 0, output,
						  32, 1, 1, EC_ENCODING_RS,
						  LAYOUT4_FLEX_FILES_V2, 32,
						  NULL, NULL, &ctx),
			 0);
	ck_assert(!ctx.ctx_read_owners_valid);

	/* Parity may recover the data, but cannot supply its read guard. */
	g_mock_read_chunk_count = 1;
	g_mock_read_fail_call = 0;
	g_read_calls = 0;
	ck_assert_int_eq(ec_read_stripe_with_file(g_ds_sess[0], &mf, 0, output,
						  16, 1, 1, EC_ENCODING_RS,
						  LAYOUT4_FLEX_FILES_V2, 16,
						  NULL, NULL, &ctx),
			 0);
	ck_assert(!ctx.ctx_read_owners_valid);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

static int rmw_overlay_one_byte(uint8_t *stripe, size_t len, void *opaque)
{
	(void)opaque;
	ck_assert_uint_eq(len, 16);
	ck_assert_uint_eq(stripe[5], 0);
	stripe[5] = 0xab;
	g_rmw_overlay_calls++;
	return 0;
}

static int rmw_overlay_refuse(uint8_t *stripe, size_t len, void *opaque)
{
	(void)stripe;
	(void)len;
	(void)opaque;
	g_rmw_overlay_calls++;
	return -EIO;
}

START_TEST(test_guarded_rmw_context_carries_guard_and_verifier)
{
	struct ec_context ctx = build_ctx(false, false);
	struct mds_file mf = { 0 };
	char fh = 0x5c;
	uint8_t scratch[32];
	uint8_t verifier[8] = { 0 };
	bool verifier_set = false, write_attempted = false;
	unsigned int attempts = 0, failures = 0;

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	ctx.ctx_ms = g_ds_sess[0];
	ctx.ctx_file = mf;
	ctx.ctx_k = 1;
	ctx.ctx_m = 1;
	ctx.ctx_layout.el_chunk_size = 16;
	ctx.ctx_encoding = ec_rs_create(1, 1);
	ck_assert_ptr_nonnull(ctx.ctx_encoding);
	g_mirrors[0].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_write_reply_case = WRITE_REPLY_FULL;
	g_rmw_test_mode = true;

	ck_assert_int_eq(ec_rmw_stripe_with_context(
				 &ctx, g_ds_sess[0], &mf, 0, scratch, 16, 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 16,
				 NULL, NULL, rmw_overlay_one_byte, NULL,
				 verifier, &verifier_set, &attempts, &failures,
				 &write_attempted),
			 0);
	ck_assert_uint_eq(attempts, 1);
	ck_assert_uint_eq(failures, 0);
	ck_assert(write_attempted);
	ck_assert(verifier_set);
	ck_assert_uint_eq(verifier[0], 0x5a);
	ck_assert_uint_eq(g_rmw_overlay_calls, 1);
	ck_assert_uint_eq(g_rmw_write_calls, 2);
	ck_assert(g_rmw_guard_seen);
	ck_assert_uint_eq(g_rmw_guard_gens[0], 0x1234);
	ck_assert(!ctx.ctx_read_owners_valid);

	/* An unaccepted first write retries against a new read-time guard. */
	g_rmw_first_write_delay = true;
	g_read_calls = 0;
	g_rmw_overlay_calls = 0;
	g_rmw_write_calls = 0;
	g_rmw_data_write_calls = 0;
	verifier_set = false;
	write_attempted = false;
	ck_assert_int_eq(ec_rmw_stripe_with_context(
				 &ctx, g_ds_sess[0], &mf, 0, scratch, 16, 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 16,
				 NULL, NULL, rmw_overlay_one_byte, NULL,
				 verifier, &verifier_set, &attempts, &failures,
				 &write_attempted),
			 0);
	ck_assert_uint_eq(attempts, 2);
	ck_assert_uint_eq(failures, 0);
	ck_assert_uint_eq(g_rmw_overlay_calls, 2);
	ck_assert_uint_eq(g_rmw_write_calls, 3);
	ck_assert_uint_eq(g_rmw_data_write_calls, 2);
	ck_assert_uint_eq(g_rmw_guard_gens[0], 0x1234);
	ck_assert_uint_eq(g_rmw_guard_gens[1], 0x1235);
	ck_assert(write_attempted);
	ck_assert(verifier_set);
	g_rmw_first_write_delay = false;
	g_read_calls = 0;
	g_rmw_overlay_calls = 0;
	g_rmw_write_calls = 0;
	write_attempted = true;
	ck_assert_int_eq(ec_rmw_stripe_with_context(
				 &ctx, g_ds_sess[0], &mf, 0, scratch, 16, 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 16,
				 NULL, NULL, rmw_overlay_refuse, NULL, verifier,
				 &verifier_set, &attempts, &failures,
				 &write_attempted),
			 -EIO);
	ck_assert_uint_eq(g_rmw_overlay_calls, 1);
	ck_assert_uint_eq(g_rmw_write_calls, 0);
	ck_assert(!write_attempted);
	ck_assert(!ctx.ctx_read_owners_valid);

	/* Once a write is attempted, a failure is returned as uncertain. */
	g_rmw_write_error = true;
	g_read_calls = 0;
	g_rmw_overlay_calls = 0;
	g_rmw_write_calls = 0;
	g_rmw_data_write_calls = 0;
	verifier_set = false;
	ck_assert_int_eq(ec_rmw_stripe_with_context(
				 &ctx, g_ds_sess[0], &mf, 0, scratch, 16, 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 16,
				 NULL, NULL, rmw_overlay_one_byte, NULL,
				 verifier, &verifier_set, &attempts, &failures,
				 &write_attempted),
			 -EIO);
	ck_assert_uint_eq(attempts, 1);
	ck_assert_uint_eq(g_rmw_overlay_calls, 1);
	ck_assert_uint_eq(g_rmw_write_calls, 1);
	ck_assert(write_attempted);
	ck_assert(!verifier_set);
	g_rmw_write_error = false;

	/* Neither a multi-block nor a reconstructed prefix is write-ready. */
	g_mock_read_chunk_count = 2;
	g_read_calls = 0;
	g_rmw_overlay_calls = 0;
	g_rmw_write_calls = 0;
	g_rmw_guard_seen = false;
	write_attempted = true;
	verifier_set = true;
	ck_assert_int_eq(ec_rmw_stripe_with_context(
				 &ctx, g_ds_sess[0], &mf, 0, scratch, 32, 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 32,
				 NULL, NULL, rmw_overlay_one_byte, NULL,
				 verifier, &verifier_set, &attempts, &failures,
				 &write_attempted),
			 -EIO);
	ck_assert_uint_eq(attempts, 1);
	ck_assert_uint_eq(g_rmw_overlay_calls, 0);
	ck_assert_uint_eq(g_rmw_write_calls, 0);
	ck_assert(!write_attempted);
	ck_assert(!verifier_set);

	g_mock_read_chunk_count = 1;
	g_mock_read_fail_call = 0;
	g_read_calls = 0;
	ck_assert_int_eq(ec_rmw_stripe_with_context(
				 &ctx, g_ds_sess[0], &mf, 0, scratch, 16, 1, 1,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 16,
				 NULL, NULL, rmw_overlay_one_byte, NULL,
				 verifier, &verifier_set, &attempts, &failures,
				 &write_attempted),
			 -EIO);
	ck_assert_uint_eq(attempts, 1);
	ck_assert_uint_eq(g_rmw_overlay_calls, 0);
	ck_assert_uint_eq(g_rmw_write_calls, 0);
	ck_assert(!write_attempted);
	ec_encoding_destroy(ctx.ctx_encoding);
}
END_TEST

START_TEST(test_dispatch_remote_mirror_skips_stub)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16];

	memset(payload, 0xCD, sizeof(payload));
	g_mirrors[0].em_local = false; /* unused this test */
	g_mirrors[1].em_local = false;

	int ret = ec_chunk_write(&ctx, 1, TEST_BLOCK_OFFSET, TEST_CHUNK_SZ,
				 payload, sizeof(payload), 0, 0xCAFE, NULL);
	ck_assert_int_eq(ret, -EIO);

	ck_assert_int_eq(g_sc_write_calls, 0);
	ck_assert_int_eq(g_rpc_send_calls, 1);
	ck_assert_uint_eq(pls_counter(), 0);
}
END_TEST

/*
 * The load-bearing short-circuit case: a layout with 2 mirrors, 1 local +
 * 1 remote.  Drive both mirrors in a single test; assert the
 * counter advances by exactly 1 (the local one) and that both
 * arms fired (1 stub call + 1 RPC call).  The order here mirrors
 * what the higher-level encoding walk in ec_pipeline.c would do --
 * each per-mirror call is an independent dispatch decision.
 */
START_TEST(test_dispatch_two_mirrors_partial_shortcircuit)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t payload[16];

	memset(payload, 0xEF, sizeof(payload));
	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_local = true; /* short-circuit */
	g_mirrors[1].em_local = false; /* RPC fallback */

	int ret0 = ec_chunk_write(&ctx, 0, TEST_BLOCK_OFFSET, TEST_CHUNK_SZ,
				  payload, sizeof(payload), 0, 0x1111, NULL);
	int ret1 = ec_chunk_write(&ctx, 1, TEST_BLOCK_OFFSET, TEST_CHUNK_SZ,
				  payload, sizeof(payload), 0, 0x1111, NULL);

	ck_assert_int_eq(ret0, 0);
	ck_assert_int_eq(ret1, -EIO);

	ck_assert_int_eq(g_sc_write_calls, 1);
	ck_assert_int_eq(g_rpc_send_calls, 1);
	/*
	 * Exactly one bump: only the em_local=true mirror routed
	 * through ps_listener_record_shortcircuit.  This is the
	 * specific claim the per-mirror counter is supposed to
	 * support: it is bumped whenever the ec_pipeline dispatch hook
	 * routes a per-mirror CHUNK read/write through the local VFS
	 * short-circuit.
	 */
	ck_assert_uint_eq(pls_counter(), 1);

	/* The stub recorded mirror 0's arguments (last call wins). */
	ck_assert_uint_eq(g_sc_write_record.fh[0], MIRROR0_FH_BYTE);
	ck_assert_uint_eq(g_sc_write_record.uid, MIRROR0_UID);
}
END_TEST

/*
 * ec_demo path: ctx_pls == NULL even with em_local=true.  The
 * dispatch hook guards `ctx->ctx_pls && ctx->ctx_pls->pls_sc_write_fn`
 * so the short-circuit never fires; dispatch falls through to
 * RPC.  No listener available to bump, no segfault on the NULL
 * deref.  ec_demo never installs a listener -- this test is the
 * regression gate for that path.
 */
START_TEST(test_dispatch_null_pls_skips_stub)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t payload[16];

	memset(payload, 0x12, sizeof(payload));
	g_mirrors[0].em_local = true;

	int ret = ec_chunk_write(&ctx, 0, TEST_BLOCK_OFFSET, TEST_CHUNK_SZ,
				 payload, sizeof(payload), 0, 0x2222, NULL);
	ck_assert_int_eq(ret, -EIO);

	ck_assert_int_eq(g_sc_write_calls, 0);
	ck_assert_int_eq(g_rpc_send_calls, 1);
	/* No listener to read; pls_counter() requires DISPATCH_LISTENER_ID,
	 * which IS registered by setup -- the counter must still be 0 because
	 * the dispatch hook never reached ps_listener_record_shortcircuit. */
	ck_assert_uint_eq(pls_counter(), 0);
}
END_TEST

/*
 * Install-ordering defensive case: ctx_pls is non-NULL but
 * pls_sc_write_fn is NULL (the install hook ran late or not at
 * all on this listener).  The hook's third guard catches this
 * and falls through to RPC.  Without this guard, the dispatch
 * would crash on the function-pointer call.
 */
START_TEST(test_dispatch_null_sc_fn_skips_stub)
{
	struct ec_context ctx =
		build_ctx(true, false); /* pls set, stubs NOT installed */
	uint8_t payload[16];

	memset(payload, 0x34, sizeof(payload));
	g_mirrors[0].em_local = true;

	int ret = ec_chunk_write(&ctx, 0, TEST_BLOCK_OFFSET, TEST_CHUNK_SZ,
				 payload, sizeof(payload), 0, 0x3333, NULL);
	ck_assert_int_eq(ret, -EIO);

	ck_assert_int_eq(g_sc_write_calls, 0);
	ck_assert_int_eq(g_rpc_send_calls, 1);
	ck_assert_uint_eq(pls_counter(), 0);
}
END_TEST

/*
 * Read-side dispatch mirrors the write-side hook at
 * ec_pipeline.c:321-329.  Same 2-mirror geometry: idx 0 local +
 * idx 1 remote.  The read hook also bumps the SAME counter
 * (pls_shortcircuit_total is shared across read + write per
 * ps_state.h:290 comment), so a successful partial-2-mirror read
 * advances the counter by 1 just like the write test.  This is
 * the regression gate against an asymmetric refactor that
 * accidentally drops the read-side ps_listener_record_shortcircuit
 * call.
 */
START_TEST(test_dispatch_read_path_mirrors_write)
{
	struct ec_context ctx = build_ctx(true, true);
	uint8_t shard0[TEST_CHUNK_SZ];
	uint8_t shard1[TEST_CHUNK_SZ];
	uint32_t nread0 = 0, nread1 = 0;

	ctx.ctx_layout.el_layout_type = LAYOUT4_FLEX_FILES;
	g_mirrors[0].em_local = true;
	g_mirrors[1].em_local = false;

	int ret0 = ec_chunk_read(&ctx, 0, TEST_BLOCK_OFFSET, /* nblk */ 1,
				 shard0, TEST_CHUNK_SZ, TEST_CHUNK_SZ, &nread0,
				 NULL, NULL);
	int ret1 = ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 1, shard1,
				 TEST_CHUNK_SZ, TEST_CHUNK_SZ, &nread1, NULL,
				 NULL);

	ck_assert_int_eq(ret0, 0);
	ck_assert_int_eq(ret1, -EIO);

	ck_assert_int_eq(g_sc_read_calls, 1);
	ck_assert_int_eq(g_rpc_send_calls, 1);
	ck_assert_uint_eq(pls_counter(), 1);

	ck_assert_uint_eq(g_sc_read_record.fh[0], MIRROR0_FH_BYTE);
	ck_assert_uint_eq(g_sc_read_record.uid, MIRROR0_UID);
	ck_assert_uint_eq(g_sc_read_record.byte_off,
			  (uint64_t)TEST_BLOCK_OFFSET * TEST_CHUNK_SZ);
	ck_assert_uint_eq(g_sc_read_record.buf_len, (size_t)1 * TEST_CHUNK_SZ);
	/*
	 * recording_sc_read sets *nread = buf_len on success; mirror
	 * the production helper's behaviour so the higher-level
	 * encoding walk sees the right number of bytes.
	 */
	ck_assert_uint_eq(nread0, 1);
}
END_TEST

START_TEST(test_projection_final_chunk_requires_exact_bytes)
{
	struct mds_session ds = { 0 };
	uint8_t fh = 1;
	uint8_t data[32] = { 0 };
	uint32_t nread = 0;

	g_mock_read_status = NFS4_OK;
	g_mock_read_chunk_len = 8;
	ck_assert_int_eq(ds_chunk_read(&ds, &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 1);

	g_mock_read_chunk_len = 7;
	ck_assert_int_eq(ds_chunk_read(&ds, &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);

	g_mock_read_chunk_len = 9;
	ck_assert_int_eq(ds_chunk_read(&ds, &fh, 1, 0, 1, data, 16,
				       CHECKSUM_ALG_CRC32, 8, &nread, NULL,
				       NULL, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);

	g_mock_read_chunk_count = 2;
	g_mock_read_chunk_len = 8;
	ck_assert_int_eq(ds_chunk_read(&ds, &fh, 1, 0, 2, data, 16,
				       CHECKSUM_ALG_CRC32, 24, &nread, NULL,
				       NULL, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 2);

	g_mock_read_chunk_len = 7;
	ck_assert_int_eq(ds_chunk_read(&ds, &fh, 1, 0, 2, data, 16,
				       CHECKSUM_ALG_CRC32, 24, &nread, NULL,
				       NULL, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(nread, 0);

	g_mock_read_chunk_len = 16;
	g_mock_read_chunk_count = 1;
	ck_assert_int_eq(ds_chunk_read(&ds, &fh, 1, 0, 2, data, 16,
				       CHECKSUM_ALG_CRC32, 24, &nread, NULL,
				       NULL, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 1);
}
END_TEST

START_TEST(test_chunk_read_continues_positive_prefix)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t shard[24];
	chunk_owner4 owners[2] = { 0 };
	chunk_guard4 guards[2] = { 0 };
	uint32_t nread = 99;

	memset(shard, 0xa5, sizeof(shard));
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_read_reply_case = READ_REPLY_PREFIX;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 2, shard, 16,
				       sizeof(shard), &nread, owners, guards),
			 0);
	ck_assert_uint_eq(nread, 2);
	ck_assert_uint_eq(g_read_calls, 2);
	ck_assert(g_read_requests[0].offset == TEST_BLOCK_OFFSET);
	ck_assert_uint_eq(g_read_requests[0].count, 2);
	ck_assert(g_read_requests[1].offset == TEST_BLOCK_OFFSET + 1);
	ck_assert_uint_eq(g_read_requests[1].count, 1);
	for (size_t i = 0; i < sizeof(shard); i++)
		ck_assert_uint_eq(shard[i], i < 16 ? 0x31 : 0x32);
	ck_assert_uint_eq(owners[0].co_id, 100);
	ck_assert_uint_eq(owners[1].co_id, 101);
	ck_assert_uint_eq(guards[0].cg_gen_id, 200);
	ck_assert_uint_eq(guards[1].cg_gen_id, 201);
}
END_TEST

START_TEST(test_chunk_read_retries_zero_then_continues)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t shard[24];
	uint32_t nread = 99;

	memset(shard, 0xa5, sizeof(shard));
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_read_reply_case = READ_REPLY_ZERO_THEN_PREFIX;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 2, shard, 16,
				       sizeof(shard), &nread, NULL, NULL),
			 0);
	ck_assert_uint_eq(nread, 2);
	ck_assert_uint_eq(g_read_calls, 3);
	ck_assert(g_read_requests[0].offset == TEST_BLOCK_OFFSET);
	ck_assert(g_read_requests[1].offset == TEST_BLOCK_OFFSET);
	ck_assert(g_read_requests[2].offset == TEST_BLOCK_OFFSET + 1);
	ck_assert_uint_eq(g_read_requests[0].count, 2);
	ck_assert_uint_eq(g_read_requests[1].count, 2);
	ck_assert_uint_eq(g_read_requests[2].count, 1);
	for (size_t i = 0; i < sizeof(shard); i++)
		ck_assert_uint_eq(shard[i], i < 16 ? 0x32 : 0x33);
}
END_TEST

START_TEST(test_chunk_read_zero_progress_is_bounded)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t shard[24];
	uint32_t nread = 99;

	memset(shard, 0xa5, sizeof(shard));
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_read_reply_case = READ_REPLY_ZERO_ALWAYS;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 2, shard, 16,
				       sizeof(shard), &nread, NULL, NULL),
			 -EAGAIN);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_read_calls, 5);
	for (size_t i = 0; i < sizeof(shard); i++)
		ck_assert_uint_eq(shard[i], 0xa5);
	for (size_t i = 0; i < g_read_calls; i++) {
		ck_assert(g_read_requests[i].offset == TEST_BLOCK_OFFSET);
		ck_assert_uint_eq(g_read_requests[i].count, 2);
	}
}
END_TEST

START_TEST(test_chunk_read_partial_shard_is_not_published)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t shard[24];
	chunk_owner4 owners[2];
	chunk_guard4 guards[2];
	uint32_t nread = 99;

	memset(shard, 0xa5, sizeof(shard));
	memset(owners, 0xa5, sizeof(owners));
	memset(guards, 0xa5, sizeof(guards));
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_read_reply_case = READ_REPLY_PREFIX_THEN_ZERO_ALWAYS;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 2, shard, 16,
				       sizeof(shard), &nread, owners, guards),
			 -EAGAIN);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_read_calls, 6);
	for (size_t i = 0; i < sizeof(shard); i++)
		ck_assert_uint_eq(shard[i], 0xa5);
	for (size_t i = 0; i < sizeof(owners); i++)
		ck_assert_uint_eq(((uint8_t *)owners)[i], 0xa5);
	for (size_t i = 0; i < sizeof(guards); i++)
		ck_assert_uint_eq(((uint8_t *)guards)[i], 0xa5);
	for (size_t i = 1; i < g_read_calls; i++) {
		ck_assert(g_read_requests[i].offset == TEST_BLOCK_OFFSET + 1);
		ck_assert_uint_eq(g_read_requests[i].count, 1);
	}
}
END_TEST

START_TEST(test_chunk_read_short_eof_is_terminal)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t shard[24];
	uint32_t nread = 99;

	memset(shard, 0xa5, sizeof(shard));
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_read_reply_case = READ_REPLY_EOF_SHORT;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 2, shard, 16,
				       sizeof(shard), &nread, NULL, NULL),
			 -ENODATA);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_read_calls, 1);
	ck_assert(g_read_requests[0].offset == TEST_BLOCK_OFFSET);
	ck_assert_uint_eq(g_read_requests[0].count, 2);
	for (size_t i = 0; i < sizeof(shard); i++)
		ck_assert_uint_eq(shard[i], 0xa5);
}
END_TEST

START_TEST(test_chunk_read_zero_eof_is_terminal)
{
	struct ec_context ctx = build_ctx(false, false);
	uint8_t shard[24];
	uint32_t nread = 99;

	memset(shard, 0xa5, sizeof(shard));
	g_mirrors[1].em_checksum_algorithm = CHECKSUM_ALG_CRC32;
	g_mock_read_status = NFS4_OK;
	g_read_reply_case = READ_REPLY_ZERO_EOF;
	ck_assert_int_eq(ec_chunk_read(&ctx, 1, TEST_BLOCK_OFFSET, 2, shard, 16,
				       sizeof(shard), &nread, NULL, NULL),
			 -ENODATA);
	ck_assert_uint_eq(nread, 0);
	ck_assert_uint_eq(g_read_calls, 1);
	ck_assert(g_read_requests[0].offset == TEST_BLOCK_OFFSET);
	ck_assert_uint_eq(g_read_requests[0].count, 2);
	for (size_t i = 0; i < sizeof(shard); i++)
		ck_assert_uint_eq(shard[i], 0xa5);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

static Suite *ec_pipeline_dispatch_suite(void)
{
	Suite *s = suite_create("ec_pipeline_dispatch");
	TCase *tc = tcase_create("partial_2_mirrors");

	tcase_add_checked_fixture(tc, dispatch_setup, dispatch_teardown);
	tcase_add_test(tc, test_dispatch_local_mirror_writes_via_stub);
	tcase_add_test(tc, test_v2_local_chunk_io_uses_rpc_not_raw_hook);
	tcase_add_test(tc,
		       test_v2_loose_chunk_refuses_missing_synthetic_identity);
	tcase_add_test(tc, test_local_write_requires_assigned_v2_client_id);
	tcase_add_test(tc, test_local_read_refuses_unrepresentable_byte_offset);
	tcase_add_test(tc, test_chunk_resolution_refuses_unnegotiated_mds);
	tcase_add_test(tc, test_chunk_read_span_bounds_before_dispatch);
	tcase_add_test(tc, test_chunk_read_static_maxima_before_rpc);
	tcase_add_test(tc, test_chunk_write_plan_boundaries);
	tcase_add_test(tc, test_chunk_write_zero_payload_uses_empty_result);
	tcase_add_test(tc, test_chunk_read_zero_count_uses_empty_result);
	tcase_add_test(tc, test_chunk_write_refuses_unrepresentable_local_span);
	tcase_add_test(tc, test_v2_chunk_io_uses_paired_data_token);
	tcase_add_test(tc, test_repair_selects_paired_data_token_or_refuses);
	tcase_add_test(tc, test_repair_carrier_checks_chunk_plan_before_rpc);
	tcase_add_test(tc,
		       test_chunk_mutations_refuse_unassigned_layout_client_id);
	tcase_add_test(tc,
		       test_chunk_write_reply_requires_all_chunks_and_owners);
	tcase_add_test(
		tc, test_chunk_write_observation_preserves_valid_mixed_result);
	tcase_add_test(tc, test_ps_shard_write_wrapper_preserves_receipt);
	tcase_add_test(tc, test_repair_reply_requires_all_chunks);
	tcase_add_test(tc, test_v2_file_info_stateid_matches_selected_coupling);
	tcase_add_test(tc, test_v2_tight_io_refuses_missing_data_token);
	tcase_add_test(tc, test_v1_tight_io_keeps_common_stateid);
	tcase_add_test(tc, test_dispatch_remote_mirror_skips_stub);
	tcase_add_test(tc, test_v2_passthrough_ec_gate);
	tcase_add_test(tc, test_v2_plain_helpers_refuse_legacy_ds_transport);
	tcase_add_test(tc, test_v2_plain_write_all_mirrors_and_chunks);
	tcase_add_test(tc, test_v2_plain_write_stops_at_second_mirror_error);
	tcase_add_test(tc, test_v2_plain_write_reports_failed_mirror);
	tcase_add_test(tc, test_v2_plain_write_preflights_every_destination);
	tcase_add_test(tc, test_v2_plain_read_continuation_and_failover);
	tcase_add_test(tc, test_v2_plain_read_preflight_and_size_error);
	tcase_add_test(tc, test_v2_plain_read_crosses_rpc_chunk_boundary);
	tcase_add_test(tc, test_v42_plain_write_receipt);
	tcase_add_test(tc, test_v42_plain_read_receipt);
	tcase_add_test(tc, test_v42_plain_rpc_input_bounds);
	tcase_add_test(tc, test_mds_size_observation_receipt);
	tcase_add_test(tc, test_mds_change_size_observation_receipt);
	tcase_add_test(tc, test_mds_layoutreturn_receipt);
	tcase_add_test(tc, test_mds_close_receipt_and_local_release);
	tcase_add_test(tc, test_mds_layouterror_receipt);
	tcase_add_test(tc, test_v2_replicated_mirror_geometry);
	tcase_add_test(tc,
		       test_v2_replicated_valid_checksums_cannot_elect_copy);
	tcase_add_test(tc,
		       test_rs_rmw_guard_requires_complete_single_block_reads);
	tcase_add_test(tc, test_guarded_rmw_context_carries_guard_and_verifier);
	tcase_add_test(tc, test_dispatch_two_mirrors_partial_shortcircuit);
	tcase_add_test(tc, test_dispatch_null_pls_skips_stub);
	tcase_add_test(tc, test_dispatch_null_sc_fn_skips_stub);
	tcase_add_test(tc, test_dispatch_read_path_mirrors_write);
	tcase_add_test(tc, test_rpc_read_per_chunk_status);
	tcase_add_test(tc, test_rpc_read_publishes_only_validated_reply);
	tcase_add_test(
		tc, test_rpc_read_refuses_non_boolean_eof_before_publication);
	tcase_add_test(tc, test_rpc_read_full_hole_short_projection);
	tcase_add_test(tc, test_chunk_receipt_exact_three_op_shape);
	tcase_add_test(tc, test_chunk_lifecycle_requires_every_result_slot);
	tcase_add_test(tc, test_chunk_rollback_accepted_subset_receipt);
	tcase_add_test(tc, test_stripe_refuses_refresh_after_prior_shard_write);
	tcase_add_test(tc,
		       test_stripe_rolls_back_exact_mixed_and_prior_accepts);
	tcase_add_test(tc, test_stripe_rolls_back_after_finalize_failure);
	tcase_add_test(tc, test_whole_file_retry_accounts_for_earlier_stripes);
	tcase_add_test(tc, test_whole_file_discharge_walk_keeps_stripe_owners);
	tcase_add_test(tc,
		       test_chunk_carriers_forward_selected_rpc_credentials);
	tcase_add_test(tc, test_chunk_lifecycle_refuses_missing_data_stateid);
	tcase_add_test(tc, test_projection_final_chunk_requires_exact_bytes);
	tcase_add_test(tc, test_chunk_read_continues_positive_prefix);
	tcase_add_test(tc, test_chunk_read_retries_zero_then_continues);
	tcase_add_test(tc, test_chunk_read_zero_progress_is_bounded);
	tcase_add_test(tc, test_chunk_read_partial_shard_is_not_published);
	tcase_add_test(tc, test_chunk_read_short_eof_is_terminal);
	tcase_add_test(tc, test_chunk_read_zero_eof_is_terminal);
	tcase_add_test(tc, test_stripe_read_stops_on_terminal_payload);
	tcase_add_test(tc,
		       test_proxy_operation_status_preserves_terminal_payload);
	suite_add_tcase(s, tc);
	return s;
}

int main(void)
{
	int failed;
	SRunner *sr = srunner_create(ec_pipeline_dispatch_suite());

	srunner_run_all(sr, CK_NORMAL);
	failed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return failed == 0 ? 0 : 1;
}
