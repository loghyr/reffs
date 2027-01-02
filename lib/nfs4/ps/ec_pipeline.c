/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * Erasure-coded I/O for the EC demo client.
 *
 * Combines the MDS session, layout, DS I/O, and Reed-Solomon encoding
 * into high-level write/read/verify operations.
 *
 * Write path:
 *   1. Open file on MDS, get layout (LAYOUTGET + GETDEVICEINFO)
 *   2. Pad input to multiple of k * shard_len
 *   3. For each stripe: RS-encode k data --> m parity, write k+m to DSes
 *   4. LAYOUTRETURN, CLOSE
 *
 * Read path:
 *   1. Open file on MDS, get layout
 *   2. For each stripe: read available shards, RS-decode, reassemble
 *   3. LAYOUTRETURN, CLOSE
 */

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nfsv42_xdr.h"
#include "ec_client.h"
#include "ffv2_status.h"
#include "chunk_result.h"
#include "ps_local_addr.h"
#include "ps_state.h"
#include "reffs/ec.h"

#include <time.h>

__attribute__((format(printf, 1, 2))) static void ec_log(const char *fmt, ...)
{
	struct timespec ts;
	va_list ap;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(stderr, "[%ld.%03ld] ", (long)ts.tv_sec % 1000,
		ts.tv_nsec / 1000000);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

/*
 * EC_SHARD_SIZE_DEFAULT is exported by ec_client.h so callers that
 * want the historical 4 KiB benchmark geometry have a named
 * constant.  ec_write_encoding / ec_read_encoding take shard_size as a
 * parameter; only the back-compat ec_write / ec_read wrappers
 * below pin to the default.
 *
 * Per-RPC chunk cap on the plain (non-EC) path.  This is the
 * NFSv3 READ/WRITE round-trip size, not a stripe shard, and is
 * unrelated to the EC pipeline's shard_size knob.
 */
#define PLAIN_RPC_CHUNK (4 * 1024)

int ec_stripe_round_up(size_t length, size_t stripe_size, size_t *stripe_count,
		       size_t *padded_length)
{
	size_t count;

	if (!stripe_size || !stripe_count)
		return -EINVAL;
	count = length / stripe_size + (length % stripe_size != 0);
	if (padded_length && count > SIZE_MAX / stripe_size)
		return -EOVERFLOW;
	*stripe_count = count;
	if (padded_length)
		*padded_length = count * stripe_size;
	return 0;
}

int ec_checked_chunk_read_size(size_t shard_bytes, uint32_t chunk_size,
			       size_t *allocated_bytes, uint32_t *block_count)
{
	size_t count;

	if (!shard_bytes || !chunk_size || !allocated_bytes || !block_count)
		return -EINVAL;
	if (shard_bytes > UINT32_MAX)
		return -EOVERFLOW; /* CHUNK expected_bytes is uint32_t */
	count = shard_bytes / chunk_size + (shard_bytes % chunk_size != 0);
	if (count > UINT32_MAX || count > SIZE_MAX / chunk_size)
		return -EOVERFLOW;
	*allocated_bytes = count * chunk_size;
	*block_count = (uint32_t)count;
	return 0;
}

bool ec_shard_mask_has(uint64_t mask, size_t index)
{
	return index < 64 && (mask & (1ULL << index)) != 0;
}

int ec_checked_block_plan(size_t stripe_count, size_t ds_stride,
			  uint32_t chunk_size, uint32_t *blocks_per_stripe,
			  uint32_t *total_blocks)
{
	size_t per_stripe;

	if (!ds_stride || !chunk_size || !blocks_per_stripe || !total_blocks)
		return -EINVAL;
	per_stripe = ds_stride / chunk_size + (ds_stride % chunk_size != 0);
	if (per_stripe > UINT32_MAX || stripe_count > UINT32_MAX / per_stripe)
		return -EOVERFLOW;
	*blocks_per_stripe = (uint32_t)per_stripe;
	*total_blocks = (uint32_t)(stripe_count * per_stripe);
	return 0;
}

int ec_checked_block_base(uint64_t stripe_no, size_t ds_stride,
			  uint32_t chunk_size, uint32_t *blocks_per_stripe,
			  uint64_t *base_block, uint32_t *owner_id)
{
	uint32_t per_stripe, one_stripe_total;
	int ret;

	if (!blocks_per_stripe || !base_block || !owner_id)
		return -EINVAL;
	ret = ec_checked_block_plan(1, ds_stride, chunk_size, &per_stripe,
				    &one_stripe_total);
	if (ret)
		return ret;
	if (stripe_no > UINT32_MAX / per_stripe)
		return -EOVERFLOW;
	*blocks_per_stripe = per_stripe;
	*base_block = stripe_no * per_stripe;
	*owner_id = (uint32_t)*base_block;
	return 0;
}

int ec_checked_read_block_offset(uint64_t stripe_no, size_t ds_stride,
				 uint32_t chunk_size, uint64_t *block_offset)
{
	size_t per_stripe;
	uint64_t base;

	if (!ds_stride || !chunk_size || !block_offset)
		return -EINVAL;
	per_stripe = ds_stride / chunk_size + (ds_stride % chunk_size != 0);
	if (stripe_no > UINT64_MAX / per_stripe)
		return -EOVERFLOW;
	base = stripe_no * per_stripe;
	if (base > UINT64_MAX / chunk_size)
		return -EOVERFLOW;
	*block_offset = base;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Resolve all mirrors to DS connections                                */
/* ------------------------------------------------------------------ */

/* Hard cap matching the largest geometry today's harness produces (k=8,
 * m=8 = 16).  When the geometry knob exceeds this, the RMW guard array
 * collapses to "no guard" rather than corrupting -- per-build assert
 * keeps the cap honest. */
#define EC_CTX_MAX_MIRRORS 16

static _Atomic uint64_t ec_next_cohort_id = 1;

static bool ec_data_stateid_is_special(const stateid4 *stateid)
{
	bool all_zero = true;
	bool all_ones = true;

	for (size_t i = 0; i < sizeof(stateid->other); i++) {
		all_zero &= (unsigned char)stateid->other[i] == 0;
		all_ones &= (unsigned char)stateid->other[i] == 0xff;
	}
	return all_zero || all_ones;
}

bool ec_v2_data_stateid_matches_coupling(const stateid4 *stateid,
					 bool trusted_stateid)
{
	bool all_zero = true;

	if (!stateid)
		return false;
	if (trusted_stateid)
		return !ec_data_stateid_is_special(stateid);
	for (size_t i = 0; i < sizeof(stateid->other); i++)
		all_zero &= stateid->other[i] == 0;
	return stateid->seqid == 0 && all_zero;
}

static uint64_t ec_alloc_cohort_id(void)
{
	uint64_t cohort = atomic_fetch_add_explicit(&ec_next_cohort_id, 1,
						    memory_order_relaxed);

	return cohort ? cohort :
			atomic_fetch_add_explicit(&ec_next_cohort_id, 1,
						  memory_order_relaxed);
}

struct ec_context {
	struct mds_session *ctx_ms;
	struct mds_file ctx_file;
	struct ec_layout ctx_layout;
	struct ec_device *ctx_devs;
	struct ds_conn *ctx_conns; /* NFSv3 DS connections (v1) */
	/*
	 * Array of pointers, one per mirror.  See the matching
	 * declaration in ec_pipeline_internal.h for the lock-step
	 * binary-layout contract and the dedup rationale.
	 */
	struct mds_session **ctx_ds_sess;
	struct ec_encoding *ctx_encoding;
	uint32_t ctx_k;
	uint32_t ctx_m;
	uint64_t ctx_cohort_id;
	/*
	 * Phase 5 short-circuit: caller-provided PS listener state.
	 * NULL for ec_demo and standalone callers; non-NULL only on
	 * the PS pipeline path.  Threaded through ec_resolve_mirrors
	 * to ps_local_addr_match() so each mirror's em_local flag is
	 * set correctly.
	 */
	struct ps_listener_state *ctx_pls;
	bool ctx_plain_read; /* FFv2 PASSTHROUGH eligible-copy resolution */
	bool ctx_replicated_read; /* pure FFv2 read may use an available copy */
	/*
	 * RMW-prefix-read guard capture.  When the RMW prefix
	 * read in ec_write_encoding_range captures per-shard chunk_owner4
	 * values via ec_read_stripe_with_file, they land here.  The
	 * matching ec_write_stripe_with_file picks up the paired
	 * ctx_read_guards entry and presents it as a cwa_guard on the
	 * corresponding data-shard CHUNK_WRITE so the server can
	 * CAS-check.  The guard used to be read out of the owner's
	 * co_guard; it is a separate wire field now.
	 *
	 * Valid only when ctx_read_owners_valid is true; producer
	 * (ec_read_stripe_with_file shared-ctx path) sets the flag,
	 * consumer (ec_write_stripe_with_file shared-ctx path) clears
	 * it after threading the guards through.  Fixed-size array
	 * keeps the struct shallow-copyable across the shared-ctx
	 * pattern's `ctx = *shared_ctx` step; geometry exceeding
	 * EC_CTX_MAX_MIRRORS leaves the flag false (no complete guard set);
	 * FFv2 range RMW refuses before write in that case.
	 *
	 * The captured owners themselves have no reader yet -- the write
	 * path needs only the guard.  They are retained for the cohort
	 * read/write transaction identity, which carries the read-time
	 * co_cohort_id into the
	 * matching write so an RMW keeps one transaction identity.  Until
	 * then only ctx_read_owners_valid is load-bearing; do not read
	 * this array expecting it to be consumed anywhere today.
	 */
	chunk_owner4 ctx_read_owners[EC_CTX_MAX_MIRRORS];
	/*
	 * The per-chunk CAS state that came back with those owners.
	 * Separate array because the guard is a separate wire field:
	 * the owner names the writer and its transaction, the guard is
	 * the data server's generation counter.  This is what a later
	 * cwa_guard presents.
	 *
	 * MUST stay layout-identical with the mirror in
	 * ec_pipeline_internal.h -- that boundary is resolved by binary
	 * layout, not by the compiler.
	 */
	chunk_guard4 ctx_read_guards[EC_CTX_MAX_MIRRORS];
	bool ctx_read_owners_valid;
};

/* Scope the synthetic AUTH_SYS override to the selected FFv2 mirror.
 * A failed or absent layout credential must not fall back to the
 * session's default identity.  The caller owns auth until its RPC ends. */
static int ec_chunk_auth(const struct ec_context *ctx,
			 const struct ec_mirror *em,
			 struct authunix_parms *auth,
			 const struct authunix_parms **creds)
{
	*creds = NULL;
	if (ctx->ctx_layout.el_layout_type != LAYOUT4_FLEX_FILES_V2 ||
	    em->em_tight_coupled)
		return 0;
	if (!em->em_synthetic_ids_valid)
		return -EACCES;
	*auth = (struct authunix_parms){
		.aup_machname = (char *)"ffv2",
		.aup_uid = em->em_uid,
		.aup_gid = em->em_gid,
	};
	*creds = auth;
	return 0;
}

int ec_repair_data_stateid(const struct ec_context *ctx, int mirror_idx,
			   const stateid4 **out)
{
	const struct ec_mirror *em;

	if (!ctx || !out || mirror_idx < 0 ||
	    (uint32_t)mirror_idx >= ctx->ctx_layout.el_nmirrors ||
	    !ctx->ctx_layout.el_mirrors)
		return -EINVAL;
	*out = NULL;
	em = &ctx->ctx_layout.el_mirrors[mirror_idx];
	if (ctx->ctx_layout.el_layout_type != LAYOUT4_FLEX_FILES_V2) {
		*out = &ctx->ctx_layout.el_stateid;
		return 0;
	}
	/* The current DS repair handler rejects anonymous stateids. */
	if (!em->em_tight_coupled)
		return -EOPNOTSUPP;
	if (!em->em_data_stateid_present ||
	    ec_data_stateid_is_special(&em->em_data_stateid))
		return -EINVAL;
	*out = &em->em_data_stateid;
	return 0;
}

/*
 * Forward declaration so ec_resolve_mirrors' failure unwind can
 * reach the cleanup helper (defined below).
 */
static void ec_disconnect_all(struct ec_context *ctx);

/*
 * Find an existing connection to the same DS host, or return -1.
 */
static int find_existing_conn(struct ec_context *ctx, uint32_t idx)
{
	for (uint32_t j = 0; j < idx; j++) {
		if (strcmp(ctx->ctx_devs[j].ed_host,
			   ctx->ctx_devs[idx].ed_host) == 0 &&
		    ctx->ctx_devs[j].ed_port == ctx->ctx_devs[idx].ed_port)
			return (int)j;
	}
	return -1;
}

int ec_resolve_mirrors(struct ec_context *ctx)
{
	uint32_t n = ctx->ctx_layout.el_nmirrors;
	bool use_v2 = (ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2);
	bool chunk_io = use_v2 && ctx->ctx_layout.el_coding_type !=
					  FFV2_ENCODING_PASSTHROUGH;
	bool plain_read = ctx->ctx_plain_read && use_v2 &&
			  ctx->ctx_layout.el_coding_type ==
				  FFV2_ENCODING_PASSTHROUGH;
	bool replicated_read = ctx->ctx_replicated_read && use_v2 &&
			       ctx->ctx_layout.el_coding_type ==
				       FFV2_ENCODING_REPLICATED;
	bool copy_read = plain_read || replicated_read;
	uint32_t connected = 0;
	bool saw_eligible = false;
	int last_connection_error = -ENOTCONN;

	/* A device tuple alone does not establish MDS trust negotiation. */
	if (chunk_io && !mds_session_trusted_data_ready(ctx->ctx_ms, 0))
		return -EACCES;

	ctx->ctx_devs = calloc(n, sizeof(struct ec_device));
	if (!ctx->ctx_devs)
		return -ENOMEM;

	if (use_v2) {
		/*
		 * Array of pointers; each unique session is calloc'd
		 * below.  Combined-mode duplicates (multiple mirrors on
		 * the same DS host:port) share the same pointer so a
		 * single ms_call_mutex + slot_seqid serialises all per-
		 * mirror compounds on that NFSv4.1 session, instead of
		 * three independent counters aliasing into the server's
		 * DRC cache (which silently no-op'd writes/reads on the
		 * 2nd and 3rd mirror).
		 */
		ctx->ctx_ds_sess = calloc(n, sizeof(struct mds_session *));
		if (!ctx->ctx_ds_sess) {
			free(ctx->ctx_devs);
			ctx->ctx_devs = NULL;
			return -ENOMEM;
		}
	} else {
		ctx->ctx_conns = calloc(n, sizeof(struct ds_conn));
		if (!ctx->ctx_conns) {
			free(ctx->ctx_devs);
			ctx->ctx_devs = NULL;
			return -ENOMEM;
		}
	}

	/*
	 * Mid-loop failures unwind through `out_err` so partially
	 * allocated unique sessions (heap-allocated, deduplicated by
	 * pointer) and ctx_devs / ctx_conns get reclaimed.  Routing
	 * direct returns would leak every successful per-mirror
	 * mds_session_create that ran before the first failure --
	 * ASAN-visible.  Keeping all cleanup on this path also avoids
	 * leaking one session for every mirror after the first failure.
	 */
	int ret = 0;

	for (uint32_t i = 0; i < n; i++) {
		struct ec_mirror *em = &ctx->ctx_layout.el_mirrors[i];

		if (plain_read && em->em_flags != FFV2_DS_FLAGS_ACTIVE)
			continue;
		if (copy_read)
			saw_eligible = true;
		ret = mds_getdeviceinfo(ctx->ctx_ms, em->em_deviceid,
					ctx->ctx_layout.el_layout_type,
					&ctx->ctx_devs[i]);
		if (ret) {
			if (copy_read && ret != -ENOMEM) {
				last_connection_error = ret;
				continue;
			}
			goto out_err;
		}

		/*
		 * Propagate the tight-coupling flag from the device to the
		 * mirror.  V2 CHUNK I/O then uses the paired file-info data
		 * stateid instead of the anonymous stateid.
		 */
		em->em_tight_coupled = ctx->ctx_devs[i].ed_tight_coupled;
		/* Validate the selected file-info pair before opening a DS session. */
		if (use_v2 &&
		    (!em->em_data_stateid_present ||
		     !ec_v2_data_stateid_matches_coupling(
			     &em->em_data_stateid, em->em_tight_coupled))) {
			ret = -EINVAL;
			goto out_err;
		}
		if (use_v2 && !em->em_tight_coupled &&
		    !em->em_synthetic_ids_valid) {
			ret = -EACCES;
			goto out_err;
		}

		/*
		 * Phase 5 short-circuit decision.  Always runs the match
		 * call (it returns false on NULL pls so non-PS callers see
		 * a no-op).  Numeric-address compare against the listener's
		 * pls_local_addrs[] table -- DNS-free hot path; hostnames
		 * fall back to the RPC path because the match primitive
		 * uses AI_NUMERICHOST.
		 */
		em->em_local = ps_local_addr_match(ctx->ctx_pls,
						   ctx->ctx_devs[i].ed_host);

		if (use_v2) {
			/* NFSv4.2 session to each DS -- unique owner per mirror. */
			int existing = find_existing_conn(ctx, i);

			if (existing >= 0 && ctx->ctx_ds_sess[existing]) {
				/*
				 * Pointer dedup: share the SAME session
				 * struct, so ms_call_mutex + ms_slot_seqid
				 * are also shared and the server sees a
				 * single monotonic seqid stream on this
				 * sessionid.
				 */
				ctx->ctx_ds_sess[i] =
					ctx->ctx_ds_sess[existing];
			} else {
				char ds_id[32];
				char host_arg[280];

				ctx->ctx_ds_sess[i] =
					calloc(1, sizeof(struct mds_session));
				if (!ctx->ctx_ds_sess[i]) {
					ret = -ENOMEM;
					goto out_err;
				}
				snprintf(ds_id, sizeof(ds_id), "ds%u-%u", i,
					 getpid());
				mds_session_set_owner(ctx->ctx_ds_sess[i],
						      ds_id);
				if (chunk_io)
					ctx->ctx_ds_sess[i]->ms_exchgid_flags =
						EXCHGID4_FLAG_USE_PNFS_DS |
						EXCHGID4_FLAG_USE_TRUST_STATEID;
				/*
				 * Pass "host:port" when the layout's uaddr
				 * encoded a non-zero port -- mds_session_clnt_open
				 * bypasses portmap and connects directly to
				 * <host>:<port>.  Required for cross-host setups
				 * where DSes pack onto a single host network with
				 * register_with_rpcbind=false (shadow's rpcbind
				 * has no NFS service registered there).
				 */
				if (ctx->ctx_devs[i].ed_port > 0)
					snprintf(host_arg, sizeof(host_arg),
						 "%s:%u",
						 ctx->ctx_devs[i].ed_host,
						 ctx->ctx_devs[i].ed_port);
				else
					snprintf(host_arg, sizeof(host_arg),
						 "%s",
						 ctx->ctx_devs[i].ed_host);
				ret = mds_session_create(ctx->ctx_ds_sess[i],
							 host_arg);
				if (ret) {
					/* create already unwound its own transport and
					 * mutex; the outer array owns only this struct. */
					free(ctx->ctx_ds_sess[i]);
					ctx->ctx_ds_sess[i] = NULL;
				}
				if (ret && copy_read && ret != -ENOMEM) {
					last_connection_error = ret;
					if (plain_read)
						(void)mds_layout_error(
							ctx->ctx_ms,
							&ctx->ctx_file,
							&ctx->ctx_layout, i,
							NFS4ERR_IO, OP_READ);
					continue;
				}
			}
			/* Reused sessions must satisfy the same pair. */
			if (!ret && chunk_io &&
			    !mds_session_trusted_data_ready(
				    ctx->ctx_ds_sess[i],
				    EXCHGID4_FLAG_USE_PNFS_DS)) {
				ret = -EACCES;
				goto out_err;
			}
			if (!ret)
				connected++;
		} else {
			/*
			 * NFSv3: share one connection per unique DS.
			 * TIRPC's clnt_create may reuse/conflict when
			 * multiple CLIENTs target the same host:port.
			 */
			int existing = find_existing_conn(ctx, i);

			if (existing >= 0) {
				ctx->ctx_conns[i] = ctx->ctx_conns[existing];
			} else {
				ret = ds_connect(
					&ctx->ctx_conns[i], &ctx->ctx_devs[i],
					em->em_uid, em->em_gid,
					ctx->ctx_ms ?
						ctx->ctx_ms->ms_source_ip :
						NULL);
			}
		}
		if (ret)
			goto out_err;
	}

	if (copy_read && !connected) {
		ret = saw_eligible ? last_connection_error : -ENODATA;
		goto out_err;
	}
	return 0;

out_err:
	/*
	 * ec_disconnect_all is NULL-safe per-slot and dedup-aware
	 * (slot j < i sharing a pointer with slot i owns the destroy),
	 * so it cleanly reclaims whatever was allocated before the
	 * failing iteration.  Also frees ctx_devs / ctx_conns.
	 */
	ec_disconnect_all(ctx);
	return ret;
}

/*
 * Report a DS I/O error to the MDS.  Best-effort -- failure to
 * send the error report is not itself an error.
 */
static void ec_report_ds_error(struct ec_context *ctx, int mirror_idx,
			       nfs_opnum4 opnum)
{
	mds_layout_error(ctx->ctx_ms, &ctx->ctx_file, &ctx->ctx_layout,
			 (uint32_t)mirror_idx, NFS4ERR_IO, opnum);
}

/*
 * ec_chunk_write -- CHUNK_WRITE with BAD_STATEID retry for tight coupling.
 *
 * When the DS returns NFS4ERR_BAD_STATEID (trust entry expired or revoked),
 * report LAYOUTERROR to the MDS and retry with exponential backoff.
 * After 3 failed attempts, return -ESTALE so the caller can LAYOUTRETURN.
 */
/*
 * Non-static so ec_pipeline_dispatch_test (lib/nfs4/ps/tests/)
 * can drive the Phase 5 short-circuit dispatch hook below
 * without standing up a full LAYOUTGET stack.  See
 * ec_pipeline_internal.h for the test-only declaration.
 */
int ec_chunk_write_observed(struct ec_context *ctx, int mirror_idx,
			    uint64_t block_offset, uint32_t chunk_sz,
			    const uint8_t *src, uint32_t wsz,
			    uint64_t cohort_id, uint32_t owner_id,
			    const chunk_guard4 *guard,
			    struct ps_chunk_write_observation *observation)
{
	struct ec_mirror *em = &ctx->ctx_layout.el_mirrors[mirror_idx];
	uint32_t nchunks;
	int ret;

	if (observation)
		memset(observation, 0, sizeof(*observation));
	ret = ds_chunk_write_plan(block_offset, chunk_sz, wsz, owner_id,
				  &nchunks);
	if (ret)
		return ret;
	if (ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2 &&
	    (em->em_client_id == CHUNK_GUARD_CLIENT_ID_NONE ||
	     em->em_client_id == CHUNK_GUARD_CLIENT_ID_MDS))
		return -EINVAL;
	const stateid4 *stid = em->em_tight_coupled ?
				       (ctx->ctx_layout.el_layout_type ==
							LAYOUT4_FLEX_FILES_V2 ?
						&em->em_data_stateid :
						&ctx->ctx_layout.el_stateid) :
				       NULL;

	if (em->em_tight_coupled &&
	    ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2 &&
	    (!em->em_data_stateid_present ||
	     ec_data_stateid_is_special(&em->em_data_stateid)))
		return -EINVAL;
	struct authunix_parms auth;
	const struct authunix_parms *creds;
	int auth_ret = ec_chunk_auth(ctx, em, &auth, &creds);

	if (auth_ret)
		return auth_ret;

	/*
	 * Legacy v1 short-circuit: when the mirror lives on this same PS,
	 * the byte offset for db_write is `block_offset * chunk_sz`
	 * (the same arithmetic the local DS CHUNK_WRITE handler runs
	 * before calling data_block_write).  owner_id and stid are
	 * unused on this path -- the local sb's i_db_rwlock already
	 * serialises concurrent writers; trust-stateid is handled by
	 * the caller when required.
	 *
	 * Indirected through pls_sc_write_fn so this TU (linked into
	 * libreffs_nfs4_ps.la and pulled in by ec_demo) does not
	 * statically reference ps_shortcircuit_write -- the install
	 * hook lives in libreffs_nfs4_ps_sb.la and only reffsd / the
	 * PS unit tests link that.  FFv2 must use the CHUNK RPC path even
	 * for a local DS: this raw block hook has no checksum, guard/CAS,
	 * or CHUNK lifecycle semantics.
	 */
	if (ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES &&
	    em->em_local && ctx->ctx_pls && ctx->ctx_pls->pls_sc_write_fn) {
		if (block_offset > UINT64_MAX / chunk_sz)
			return -EOVERFLOW;
		uint64_t byte_off = block_offset * (uint64_t)chunk_sz;

		if (byte_off > (uint64_t)INT64_MAX - (uint64_t)(wsz - 1))
			return -EOVERFLOW;
		ps_listener_record_shortcircuit(ctx->ctx_pls);
		return ctx->ctx_pls->pls_sc_write_fn(em->em_fh, em->em_fh_len,
						     byte_off, src, wsz,
						     em->em_uid, em->em_gid,
						     stid);
	}

	for (int attempt = 0; attempt < 3; attempt++) {
		int ret;

		ret = ds_chunk_write_observed(
			ctx->ctx_ds_sess[mirror_idx], em->em_fh, em->em_fh_len,
			block_offset, chunk_sz, src, wsz, cohort_id, owner_id,
			em->em_client_id, em->em_checksum_algorithm, stid,
			guard, creds, observation);
		if (ret != -ESTALE)
			return ret;

		/*
		 * DS rejected our layout stateid (trust entry expired or
		 * revoked).  Report the error to the MDS and retry after
		 * a brief delay.  50ms, 100ms, 200ms backoff.
		 */
		mds_layout_error(ctx->ctx_ms, &ctx->ctx_file, &ctx->ctx_layout,
				 (uint32_t)mirror_idx, NFS4ERR_BAD_STATEID,
				 OP_CHUNK_WRITE);
		struct timespec delay = { 0, (long)(50 * 1000000) << attempt };

#ifdef __APPLE__
		/* Darwin lacks clock_nanosleep(3).  For a relative sleep
		 * (flags=0) on any clock, nanosleep() is equivalent. */
		nanosleep(&delay, NULL);
#else
		clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
#endif
	}

	return -ESTALE;
}

int ec_chunk_write(struct ec_context *ctx, int mirror_idx,
		   uint64_t block_offset, uint32_t chunk_sz, const uint8_t *src,
		   uint32_t wsz, uint64_t cohort_id, uint32_t owner_id,
		   const chunk_guard4 *guard)
{
	return ec_chunk_write_observed(ctx, mirror_idx, block_offset, chunk_sz,
				       src, wsz, cohort_id, owner_id, guard,
				       NULL);
}

/*
 * ec_chunk_read -- CHUNK_READ with BAD_STATEID retry for tight coupling.
 *
 * Non-static for the same dispatch-test reason as ec_chunk_write
 * above; see ec_pipeline_internal.h.
 */
int ec_chunk_read(struct ec_context *ctx, int mirror_idx, uint64_t block_offset,
		  uint32_t nblk, uint8_t *shard, uint32_t rd_chunk_sz,
		  uint32_t expected_bytes, uint32_t *nread,
		  chunk_owner4 *out_owners, chunk_guard4 *out_guards)
{
	struct ec_mirror *em;

	if (!ctx || !nread || !shard || mirror_idx < 0 ||
	    (uint32_t)mirror_idx >= ctx->ctx_layout.el_nmirrors ||
	    !ctx->ctx_layout.el_mirrors)
		return -EINVAL;
	*nread = 0;
	if (ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2 &&
	    (!ctx->ctx_ds_sess || !ctx->ctx_ds_sess[mirror_idx]))
		return -ENOTCONN;
	em = &ctx->ctx_layout.el_mirrors[mirror_idx];
	if (!rd_chunk_sz || !expected_bytes ||
	    nblk != ((uint64_t)expected_bytes + rd_chunk_sz - 1) / rd_chunk_sz)
		return -EINVAL;
	if (block_offset > UINT64_MAX - (uint64_t)(nblk - 1))
		return -EOVERFLOW;
	const stateid4 *stid = em->em_tight_coupled ?
				       (ctx->ctx_layout.el_layout_type ==
							LAYOUT4_FLEX_FILES_V2 ?
						&em->em_data_stateid :
						&ctx->ctx_layout.el_stateid) :
				       NULL;

	if (em->em_tight_coupled &&
	    ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2 &&
	    (!em->em_data_stateid_present ||
	     ec_data_stateid_is_special(&em->em_data_stateid)))
		return -EINVAL;
	struct authunix_parms auth;
	const struct authunix_parms *creds;
	int auth_ret = ec_chunk_auth(ctx, em, &auth, &creds);

	if (auth_ret)
		return auth_ret;

	/*
	 * Legacy v1 short-circuit.  Mirrors the write-side hook:
	 * byte_offset = block_offset * rd_chunk_sz. Request only the
	 * expected projection bytes, then convert the local byte count
	 * to the CHUNK count contract used by every EC caller.  FFv2
	 * requires the DS CHUNK reply's checksum validation and cannot
	 * use this raw block-read hook.
	 */
	if (ctx->ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES &&
	    em->em_local && ctx->ctx_pls && ctx->ctx_pls->pls_sc_read_fn) {
		if (block_offset > UINT64_MAX / rd_chunk_sz)
			return -EOVERFLOW;
		uint64_t byte_off = block_offset * (uint64_t)rd_chunk_sz;
		uint32_t bytes_read = 0;
		int ret;

		if (byte_off >
		    (uint64_t)INT64_MAX - (uint64_t)(expected_bytes - 1))
			return -EOVERFLOW;
		ps_listener_record_shortcircuit(ctx->ctx_pls);
		ret = ctx->ctx_pls->pls_sc_read_fn(
			em->em_fh, em->em_fh_len, byte_off, expected_bytes,
			shard, &bytes_read, em->em_uid, em->em_gid, stid);
		if (ret)
			return ret;
		if (bytes_read != expected_bytes)
			return -EIO;
		*nread = nblk;
		return 0;
	}

	/* A successful reply may contain a positive prefix.  Consume only
	 * that prefix, then request the remaining suffix at its own block
	 * offset.  Only publish a complete shard to the encoding callers.
	 * Positive progress is bounded by nblk; at most five no-progress
	 * replies (including transient errors) are allowed overall. */
	if (nblk > CHUNK_MAX_CHUNKS_PER_OP ||
	    expected_bytes > CHUNK_MAX_PAYLOAD_BYTES)
		return -E2BIG;
	uint8_t *staged_shard = malloc(expected_bytes);
	chunk_owner4 *staged_owners =
		out_owners ? calloc(nblk, sizeof(*staged_owners)) : NULL;
	chunk_guard4 *staged_guards =
		out_guards ? calloc(nblk, sizeof(*staged_guards)) : NULL;
	int ret = 0;

	if (!staged_shard || (out_owners && !staged_owners) ||
	    (out_guards && !staged_guards)) {
		ret = -ENOMEM;
		goto out_staged;
	}
	uint32_t completed = 0;
	unsigned int stalls = 0;

	while (completed < nblk) {
		uint32_t got = 0;
		size_t byte_offset = (size_t)completed * rd_chunk_sz;
		ret = ds_chunk_read(
			ctx->ctx_ds_sess[mirror_idx], em->em_fh, em->em_fh_len,
			block_offset + completed, nblk - completed,
			staged_shard + byte_offset, rd_chunk_sz,
			em->em_checksum_algorithm, expected_bytes - byte_offset,
			&got, stid,
			staged_owners ? staged_owners + completed : NULL,
			staged_guards ? staged_guards + completed : NULL,
			creds);

		if (!ret && got) {
			completed += got;
			continue;
		}
		if (!ret)
			ret = -EAGAIN; /* Zero-entry success cannot advance. */
		if (ret != -ESTALE && ret != -EAGAIN)
			goto out_staged;
		if (ret == -ESTALE)
			mds_layout_error(ctx->ctx_ms, &ctx->ctx_file,
					 &ctx->ctx_layout, (uint32_t)mirror_idx,
					 NFS4ERR_BAD_STATEID, OP_CHUNK_READ);
		if (++stalls >= 5)
			goto out_staged;

		long base_ms = 50L << (stalls - 1);
		if (base_ms > 500)
			base_ms = 500;
		long sleep_ms = base_ms + (rand() & 0x3f);
		struct timespec delay = { 0, sleep_ms * 1000000L };

#ifdef __APPLE__
		/* Darwin lacks clock_nanosleep(3). */
		nanosleep(&delay, NULL);
#else
		clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
#endif
	}
	memcpy(shard, staged_shard, expected_bytes);
	if (out_owners)
		memcpy(out_owners, staged_owners, nblk * sizeof(*out_owners));
	if (out_guards)
		memcpy(out_guards, staged_guards, nblk * sizeof(*out_guards));
	*nread = completed;
	ret = 0;
out_staged:
	free(staged_guards);
	free(staged_owners);
	free(staged_shard);
	return ret;
}

static struct ec_encoding *
ec_create_encoding(int k, int m, enum ec_encoding_type encoding_type)
{
	switch (encoding_type) {
	case EC_ENCODING_RS:
		return ec_rs_create(k, m);
	case EC_ENCODING_MOJETTE_SYS:
		return ec_mojette_sys_create(k, m);
	case EC_ENCODING_MOJETTE_NONSYS:
		return ec_mojette_nonsys_create(k, m);
	case EC_ENCODING_STRIPE:
		return ec_stripe_create(k);
	case EC_ENCODING_REPLICATED:
		/*
		 * Wire-side: FFV2_ENCODING_REPLICATED, N replicas, no
		 * parity.  Encode replicates data[0] verbatim,
		 * decode picks any present shard.  The pipeline
		 * branches on encoding_type == EC_ENCODING_REPLICATED in
		 * ec_write_encoding_with_file / ec_read_encoding_with_file
		 * to lay every data_shards[i] at the same stripe
		 * offset and to emit one shard's worth per stripe
		 * on output.
		 */
		return ec_mirror_create(k);
#ifdef REFFS_ENABLE_PRIVATE_ENCODINGS
	case EC_ENCODING_SNAPRAID:
		/*
		 * Wire-side: FFV2_ENCODING_HAMMERSPACE_SNAPRAID_CAUCHY
		 * (private range 0x8001).  Removed from the FFv2 draft
		 * standards-track registry on 2026-07-30 due to
		 * StreamScale US 8,683,296 exposure; retained here
		 * behind --enable-private-encodings for bench and
		 * internal comparison work.  Extended Cauchy matrix in
		 * GF(2^8) with primitive polynomial 0x1d (see
		 * lib/ec/snapraid-raid/NOTICE.md for the polynomial
		 * discussion and lib/ec/snapraid.c for the ec_encoding
		 * wrapper).  Uniform shard sizes, so the pipeline treats
		 * it the same as EC_ENCODING_RS on the non-mirror /
		 * non-nonsys branches.  Caps: k <= 251, m <= 6.
		 */
		return ec_snapraid_create(k, m);
#endif
	case EC_ENCODING_XOR:
		/*
		 * Wire-side: FFV2_ENCODING_XOR_PARITY.  Systematic
		 * single-parity: k data + 1 XOR-parity shard.  No
		 * field-polynomial dependency.  m is always 1 -- the
		 * caller's m argument is ignored (see ec_xor_create).
		 * The wire encoding is FFV2_ENCODING_XOR_PARITY
		 * (registered value 0x6).
		 */
		return ec_xor_create(k);
	case EC_ENCODING_LINUX_MD:
		/*
		 * Wire-side: FFV2_ENCODING_LINUX_MD_RAID (registered value
		 * 0x7).  Linux md/raid6 P+Q double-parity from the
		 * vendored library at lib/ec/linux-md-raid/.  m is
		 * always 2 -- the caller's m argument is ignored
		 * (see ec_linux_md_create).  Field GF(2^8) with
		 * primitive polynomial 0x1d, same as RS_VANDERMONDE
		 * and SNAPRAID_CAUCHY.
		 */
		return ec_linux_md_create(k);
#ifdef REFFS_ENABLE_PRIVATE_ENCODINGS
	case EC_ENCODING_ISA_L:
		/*
		 * Wire-side: FFV2_ENCODING_HAMMERSPACE_ISA_L_RS
		 * (private range 0x8002).  Removed from the FFv2 draft
		 * standards-track registry on 2026-07-30 (same
		 * StreamScale rationale as SnapRAID above); retained
		 * here behind --enable-private-encodings for bench and
		 * internal comparison work.  Intel ISA-L Reed-Solomon
		 * (Vandermonde) from the vendored portable-C subset at
		 * lib/ec/isa-l-erasure/.  Field GF(2^8) with primitive
		 * polynomial 0x1d.  Matrix construction is ISA-L-specific
		 * (generator 2^(i*j)) -- NOT bit-compat with
		 * RS_VANDERMONDE (0x4) despite the shared field.
		 * Caps: k + m <= 254.
		 */
		return ec_isa_l_create(k, m);
#endif
	default:
		return NULL;
	}
}

/* A fixed-geometry codec must agree with the caller before LAYOUTGET. */
static bool ec_codec_geometry_matches(const struct ec_encoding *encoding, int k,
				      int m)
{
	return encoding->ec_k == k && encoding->ec_m == m;
}

/* Caller geometry must agree with the v2 layout before resolving any DS. */
static uint32_t ec_wire_encoding(enum ec_encoding_type encoding_type)
{
	switch (encoding_type) {
	case EC_ENCODING_RS:
		return FFV2_ENCODING_RS_VANDERMONDE;
	case EC_ENCODING_MOJETTE_SYS:
		return FFV2_ENCODING_MOJETTE_SYSTEMATIC;
	case EC_ENCODING_MOJETTE_NONSYS:
		return FFV2_ENCODING_MOJETTE_NON_SYSTEMATIC;
	case EC_ENCODING_STRIPE:
		return FFV2_ENCODING_PASSTHROUGH;
	case EC_ENCODING_REPLICATED:
		return FFV2_ENCODING_REPLICATED;
	case EC_ENCODING_XOR:
		return FFV2_ENCODING_XOR_PARITY;
	case EC_ENCODING_LINUX_MD:
		return FFV2_ENCODING_LINUX_MD_RAID;
#ifdef REFFS_ENABLE_PRIVATE_ENCODINGS
	case EC_ENCODING_SNAPRAID:
		return FFV2_ENCODING_HAMMERSPACE_SNAPRAID_CAUCHY;
	case EC_ENCODING_ISA_L:
		return FFV2_ENCODING_HAMMERSPACE_ISA_L_RS;
#endif
	default:
		return 0;
	}
}

int ec_layout_validate_request(const struct ec_layout *layout, int k, int m,
			       enum ec_encoding_type encoding_type)
{
	if (k < 0 || m < 0 || k > INT_MAX - m)
		return -EINVAL;
	if (layout->el_layout_type != LAYOUT4_FLEX_FILES_V2)
		return layout->el_nmirrors >= (uint32_t)(k + m) ? 0 : -EINVAL;
	uint32_t wire_type = ec_wire_encoding(encoding_type);

	/* FFv2 PASSTHROUGH uses ordinary NFS I/O, never CHUNK RPCs. */
	if (wire_type == FFV2_ENCODING_PASSTHROUGH)
		return -EOPNOTSUPP;
	if (wire_type == FFV2_ENCODING_REPLICATED && (k == 0 || m != 0))
		return -EINVAL;
	uint32_t expected_mirrors =
		wire_type == FFV2_ENCODING_REPLICATED ? (uint32_t)k : 1;

	if (wire_type == 0 || layout->el_coding_type != wire_type ||
	    layout->el_k != (uint32_t)k || layout->el_m != (uint32_t)m ||
	    layout->el_nstripes != 1 ||
	    layout->el_nlayout_mirrors != expected_mirrors ||
	    layout->el_nmirrors != (uint32_t)(k + m))
		return -EINVAL;
	return 0;
}

/*
 * Return the write size for shard i.  For encodings with variable shard
 * sizes (Mojette non-systematic), parity shards may be larger than
 * data shards.
 */
static size_t shard_write_size(struct ec_encoding *encoding, int shard_idx,
			       size_t data_shard_len)
{
	if (encoding->ec_shard_size)
		return encoding->ec_shard_size(encoding, shard_idx,
					       data_shard_len);
	return data_shard_len;
}

/* FFv2 has no authority for electing between two readable but different
 * REPLICATED copies.  A missing copy is fine; disagreement is not. */
static int ec_replicated_read_consistent(uint8_t *const *shards,
					 const bool *present, int copies,
					 size_t shard_size)
{
	int first = -1;

	for (int i = 0; i < copies; i++) {
		if (!present[i])
			continue;
		if (!shards[i])
			return -EINVAL;
		if (first >= 0 &&
		    memcmp(shards[first], shards[i], shard_size) != 0)
			return -EIO;
		first = i;
	}
	return 0;
}

static void ec_disconnect_all(struct ec_context *ctx)
{
	uint32_t n = ctx->ctx_layout.el_nmirrors;

	/*
	 * Iterate backward: ec_resolve_mirrors shallow-copies a
	 * resolved entry to higher indexes when find_existing_conn()
	 * finds the same host:port at a lower index, so duplicates
	 * always live AFTER their canonical entry.  Walking backward
	 * means every alias's dup-check sees its canonical at a lower
	 * j (still alive, not yet destroyed) and skips; only the
	 * canonical -- which has no earlier match -- reaches the
	 * actual destroy at index 0.  A forward walk would NULL the
	 * canonical's clnt mid-loop and then the alias's dup-check
	 * against NULL would falsely succeed, calling
	 * clnt_destroy / mds_session_destroy a second time on the
	 * already-freed CLIENT (#60).
	 */
	if (ctx->ctx_ds_sess) {
		for (uint32_t i = n; i-- > 0;) {
			if (!ctx->ctx_ds_sess[i])
				continue;
			/*
			 * Pointer dedup: combined-mode mirrors share a
			 * single heap-allocated mds_session via pointer
			 * copy in ec_resolve_mirrors.  Destroy each
			 * unique session exactly once -- the slot at
			 * index j (j < i) that aliases us still owns
			 * the destroy, so skip here.
			 */
			bool dup = false;

			for (uint32_t j = 0; j < i; j++) {
				if (ctx->ctx_ds_sess[j] ==
				    ctx->ctx_ds_sess[i]) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				mds_session_destroy(ctx->ctx_ds_sess[i]);
				free(ctx->ctx_ds_sess[i]);
			}
			ctx->ctx_ds_sess[i] = NULL;
		}
		free(ctx->ctx_ds_sess);
		ctx->ctx_ds_sess = NULL;
	}

	if (ctx->ctx_conns) {
		for (uint32_t i = n; i-- > 0;) {
			bool dup = false;

			for (uint32_t j = 0; j < i; j++) {
				if (ctx->ctx_conns[j].dc_clnt ==
				    ctx->ctx_conns[i].dc_clnt) {
					dup = true;
					break;
				}
			}
			if (!dup)
				ds_disconnect(&ctx->ctx_conns[i]);
		}
		free(ctx->ctx_conns);
		ctx->ctx_conns = NULL;
	}

	free(ctx->ctx_devs);
	ctx->ctx_devs = NULL;
}

/* ------------------------------------------------------------------ */
/* Plain (non-EC) write                                                */
/* ------------------------------------------------------------------ */

/* The FFv2 PASSTHROUGH layout names one DS per mirror.  Writing every
 * mirror is valid even when WRITE_ONE_MIRROR would permit fewer writes.
 * Validate all destinations before the first mutation; a later DS failure
 * still leaves a partial multi-mirror write and must be reported upstream. */
int ec_v2_plain_write_mirrors(struct ec_context *ctx, const uint8_t *data,
			      size_t data_len, uint32_t *failed_mirror)
{
	struct ec_layout *layout;

	if (!ctx || (!data && data_len) || !failed_mirror)
		return -EINVAL;
	layout = &ctx->ctx_layout;
	if (layout->el_layout_type != LAYOUT4_FLEX_FILES_V2 ||
	    layout->el_coding_type != FFV2_ENCODING_PASSTHROUGH ||
	    !layout->el_nmirrors ||
	    layout->el_nmirrors != layout->el_nlayout_mirrors ||
	    !layout->el_mirrors || !ctx->ctx_ds_sess)
		return -EINVAL;
	for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
		const struct ec_mirror *em = &layout->el_mirrors[i];

		if (!ctx->ctx_ds_sess[i] || !em->em_fh_len ||
		    em->em_fh_len > NFS4_FHSIZE ||
		    em->em_flags != FFV2_DS_FLAGS_ACTIVE ||
		    !em->em_data_stateid_present ||
		    !ec_v2_data_stateid_matches_coupling(&em->em_data_stateid,
							 em->em_tight_coupled))
			return -EINVAL;
		if (!em->em_tight_coupled && !em->em_synthetic_ids_valid)
			return -EACCES;
	}
	for (size_t off = 0; off < data_len;) {
		uint32_t chunk = data_len - off > PLAIN_RPC_CHUNK ?
					 PLAIN_RPC_CHUNK :
					 (uint32_t)(data_len - off);

		for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
			const struct ec_mirror *em = &layout->el_mirrors[i];
			struct authunix_parms auth = {
				.aup_machname = (char *)"ffv2",
				.aup_uid = em->em_uid,
				.aup_gid = em->em_gid,
			};
			const struct authunix_parms *creds =
				em->em_tight_coupled ? NULL : &auth;
			int ret = ds_v42_plain_write_once(
				ctx->ctx_ds_sess[i], em->em_fh, em->em_fh_len,
				&em->em_data_stateid, (uint64_t)off, data + off,
				chunk, creds);

			if (ret) {
				*failed_mirror = i;
				return ret;
			}
		}
		off += chunk;
	}
	return 0;
}

int ec_v2_plain_write_reported(struct ec_context *ctx, const uint8_t *data,
			       size_t data_len)
{
	uint32_t failed_mirror = UINT32_MAX;
	int ret =
		ec_v2_plain_write_mirrors(ctx, data, data_len, &failed_mirror);

	if (ret && failed_mirror != UINT32_MAX)
		(void)mds_layout_error(ctx->ctx_ms, &ctx->ctx_file,
				       &ctx->ctx_layout, failed_mirror,
				       NFS4ERR_IO, OP_WRITE);
	return ret;
}

static int plain_write_v2(struct mds_session *ms, const char *path,
			  const uint8_t *data, size_t data_len)
{
	struct ec_context ctx = { .ctx_ms = ms };
	int cleanup_ret;
	int ret;

	if (!ms || !path || (!data && data_len))
		return -EINVAL;
	ret = mds_file_open(ms, path, &ctx.ctx_file, NULL);
	if (ret)
		return ret;
	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_RW,
			     LAYOUT4_FLEX_FILES_V2, NULL, &ctx.ctx_layout);
	if (ret)
		goto out_close;
	if (ctx.ctx_layout.el_coding_type != FFV2_ENCODING_PASSTHROUGH) {
		ret = -EOPNOTSUPP;
		goto out_layout;
	}
	ret = ec_resolve_mirrors(&ctx);
	if (ret)
		goto out_layout;
	ret = ec_v2_plain_write_reported(&ctx, data, data_len);
	ec_disconnect_all(&ctx);
out_layout:
	cleanup_ret =
		mds_layout_return(ms, &ctx.ctx_file, NULL, &ctx.ctx_layout);
	if (!ret)
		ret = cleanup_ret;
	ec_layout_free(&ctx.ctx_layout);
out_close:
	cleanup_ret = mds_file_close(ms, &ctx.ctx_file);
	if (!ret)
		ret = cleanup_ret;
	return ret;
}

int plain_write(struct mds_session *ms, const char *path, const uint8_t *data,
		size_t data_len, layouttype4 layout_type)
{
	struct mds_file mf;
	struct ec_layout layout;
	int ret;

	if (layout_type == LAYOUT4_FLEX_FILES_V2)
		return plain_write_v2(ms, path, data, data_len);

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret)
		return ret;

	ret = mds_layout_get(ms, &mf, LAYOUTIOMODE4_RW, layout_type, NULL,
			     &layout);
	if (ret)
		goto out_close;

	if (layout.el_nmirrors < 1) {
		ret = -EINVAL;
		goto out_layout;
	}

	/* Resolve the first mirror. */
	struct ec_device dev;

	ret = mds_getdeviceinfo(ms, layout.el_mirrors[0].em_deviceid,
				layout.el_layout_type, &dev);
	if (ret)
		goto out_layout;

	struct ds_conn dc;

	/* DS auth uses synthetic uid/gid from the layout (fencing creds). */
	ret = ds_connect(&dc, &dev, layout.el_mirrors[0].em_uid,
			 layout.el_mirrors[0].em_gid, ms->ms_source_ip);
	if (ret)
		goto out_layout;

	/*
	 * Write in PLAIN_RPC_CHUNK-sized RPCs.  This is the NFSv3
	 * write loop on a single mirror; unrelated to the EC
	 * pipeline's per-stripe shard_size.
	 */
	size_t off = 0;

	while (off < data_len) {
		uint32_t chunk = (uint32_t)(data_len - off);

		if (chunk > PLAIN_RPC_CHUNK)
			chunk = PLAIN_RPC_CHUNK;
		ret = ds_write(&dc, layout.el_mirrors[0].em_fh,
			       layout.el_mirrors[0].em_fh_len, (uint64_t)off,
			       data + off, chunk);
		if (ret)
			break;
		off += chunk;
	}

	ds_disconnect(&dc);
out_layout:
	mds_layout_return(ms, &mf, NULL, &layout);
	ec_layout_free(&layout);
out_close:
	mds_file_close(ms, &mf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Plain (non-EC) read                                                 */
/* ------------------------------------------------------------------ */

/* Resolved FFv2 PASSTHROUGH read only.  The public route still needs a
 * resolver that can skip unavailable copies without opening them.  out_len
 * is published only on success; callers must ignore buf after an error. */
int ec_v2_plain_read_mirrors(struct ec_context *ctx, uint8_t *buf,
			     size_t buf_len, size_t *out_len)
{
	struct ec_layout *layout;
	uint64_t before_change, before_size;
	bool eligible = false;
	int last_error = -ENODATA;
	int ret;

	if (!ctx || !buf || !out_len || !ctx->ctx_ms)
		return -EINVAL;
	layout = &ctx->ctx_layout;
	if (layout->el_layout_type != LAYOUT4_FLEX_FILES_V2 ||
	    layout->el_coding_type != FFV2_ENCODING_PASSTHROUGH ||
	    !layout->el_nmirrors ||
	    layout->el_nmirrors != layout->el_nlayout_mirrors ||
	    !layout->el_mirrors || !ctx->ctx_ds_sess)
		return -EINVAL;
	for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
		const struct ec_mirror *em = &layout->el_mirrors[i];

		if (em->em_flags != FFV2_DS_FLAGS_ACTIVE ||
		    !ctx->ctx_ds_sess[i])
			continue;
		eligible = true;
		if (!em->em_fh_len || em->em_fh_len > NFS4_FHSIZE ||
		    !em->em_data_stateid_present ||
		    !ec_v2_data_stateid_matches_coupling(&em->em_data_stateid,
							 em->em_tight_coupled))
			return -EINVAL;
		if (!em->em_tight_coupled && !em->em_synthetic_ids_valid)
			return -EACCES;
	}
	if (!eligible)
		return -ENODATA;
	if (!buf_len) {
		*out_len = 0;
		return 0;
	}
	ret = mds_file_get_change_size(ctx->ctx_ms, &ctx->ctx_file,
				       &before_change, &before_size);
	if (ret)
		return ret;
	for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
		const struct ec_mirror *em = &layout->el_mirrors[i];
		size_t total = 0;
		unsigned int zero_progress = 0;
		bool report = false;

		if (em->em_flags != FFV2_DS_FLAGS_ACTIVE ||
		    !ctx->ctx_ds_sess[i])
			continue;
		while (total < buf_len) {
			uint32_t want = buf_len - total > PLAIN_RPC_CHUNK ?
						PLAIN_RPC_CHUNK :
						(uint32_t)(buf_len - total);
			uint32_t got = 0;
			bool eof = false;
			struct authunix_parms auth = {
				.aup_machname = (char *)"ffv2",
				.aup_uid = em->em_uid,
				.aup_gid = em->em_gid,
			};
			const struct authunix_parms *creds =
				em->em_tight_coupled ? NULL : &auth;

			ret = ds_v42_plain_read_once(
				ctx->ctx_ds_sess[i], em->em_fh, em->em_fh_len,
				&em->em_data_stateid, (uint64_t)total,
				buf + total, want, &got, &eof, creds);
			if (ret) {
				last_error = ret;
				report = true;
				break;
			}
			total += got;
			if (eof) {
				uint64_t after_change, after_size;

				ret = mds_file_get_change_size(ctx->ctx_ms,
							       &ctx->ctx_file,
							       &after_change,
							       &after_size);
				if (ret)
					return ret;
				if (before_change == after_change &&
				    before_size == after_size &&
				    total == after_size) {
					*out_len = total;
					return 0;
				}
				last_error =
					before_change == after_change &&
							before_size ==
								after_size ?
						-EIO :
						-EAGAIN;
				report = last_error == -EIO;
				before_change = after_change;
				before_size = after_size;
				break;
			}
			if (total == buf_len) {
				*out_len = total;
				return 0;
			}
			if (!got && ++zero_progress == 3) {
				/* A bounded non-EOF stall is not a DS I/O error. */
				last_error = -EAGAIN;
				break;
			}
			if (got)
				zero_progress = 0;
		}
		if (report)
			(void)mds_layout_error(ctx->ctx_ms, &ctx->ctx_file,
					       layout, i, NFS4ERR_IO, OP_READ);
	}
	return last_error;
}

static int plain_read_v2(struct mds_session *ms, const char *path, uint8_t *buf,
			 size_t buf_len, size_t *out_len)
{
	struct ec_context ctx = { .ctx_ms = ms, .ctx_plain_read = true };
	size_t read_len = 0;
	int cleanup_ret;
	int ret;

	if (!ms || !path || !buf || !out_len)
		return -EINVAL;
	ret = mds_file_open(ms, path, &ctx.ctx_file, NULL);
	if (ret)
		return ret;
	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_READ,
			     LAYOUT4_FLEX_FILES_V2, NULL, &ctx.ctx_layout);
	if (ret)
		goto out_close;
	if (ctx.ctx_layout.el_coding_type != FFV2_ENCODING_PASSTHROUGH) {
		ret = -EOPNOTSUPP;
		goto out_layout;
	}
	ret = ec_resolve_mirrors(&ctx);
	if (ret)
		goto out_layout;
	ret = ec_v2_plain_read_mirrors(&ctx, buf, buf_len, &read_len);
	ec_disconnect_all(&ctx);
out_layout:
	cleanup_ret =
		mds_layout_return(ms, &ctx.ctx_file, NULL, &ctx.ctx_layout);
	if (!ret)
		ret = cleanup_ret;
	ec_layout_free(&ctx.ctx_layout);
out_close:
	cleanup_ret = mds_file_close(ms, &ctx.ctx_file);
	if (!ret)
		ret = cleanup_ret;
	if (!ret)
		*out_len = read_len;
	return ret;
}

int plain_read(struct mds_session *ms, const char *path, uint8_t *buf,
	       size_t buf_len, size_t *out_len, layouttype4 layout_type)
{
	struct mds_file mf;
	struct ec_layout layout;
	int ret;

	if (layout_type == LAYOUT4_FLEX_FILES_V2)
		return plain_read_v2(ms, path, buf, buf_len, out_len);

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret)
		return ret;

	ret = mds_layout_get(ms, &mf, LAYOUTIOMODE4_READ, layout_type, NULL,
			     &layout);
	if (ret)
		goto out_close;

	if (layout.el_nmirrors < 1) {
		ret = -EINVAL;
		goto out_layout;
	}

	struct ec_device dev;

	ret = mds_getdeviceinfo(ms, layout.el_mirrors[0].em_deviceid,
				layout.el_layout_type, &dev);
	if (ret)
		goto out_layout;

	struct ds_conn dc;

	/* DS auth uses synthetic uid/gid from the layout (fencing creds). */
	ret = ds_connect(&dc, &dev, layout.el_mirrors[0].em_uid,
			 layout.el_mirrors[0].em_gid, ms->ms_source_ip);
	if (ret)
		goto out_layout;

	/* Read in PLAIN_RPC_CHUNK-sized RPCs (single-mirror plain path). */
	size_t total = 0;

	while (total < buf_len) {
		uint32_t want = (uint32_t)(buf_len - total);
		uint32_t nread = 0;

		if (want > PLAIN_RPC_CHUNK)
			want = PLAIN_RPC_CHUNK;
		ret = ds_read(&dc, layout.el_mirrors[0].em_fh,
			      layout.el_mirrors[0].em_fh_len, (uint64_t)total,
			      buf + total, want, &nread);
		if (ret)
			break;
		total += nread;
		if (nread < want)
			break; /* EOF */
	}

	if (ret == 0 && out_len)
		*out_len = total;

	ds_disconnect(&dc);
out_layout:
	mds_layout_return(ms, &mf, NULL, &layout);
	ec_layout_free(&layout);
out_close:
	mds_file_close(ms, &mf);
	return ret;
}

/*
 * Outer retry on -ESTALE from ec_chunk_write/_read.
 *
 * ec_chunk_write retries NFS4ERR_BAD_STATEID three times with
 * 50/100/200 ms backoff and on exhaustion returns -ESTALE.  When
 * the trust entry has actually been revoked (a concurrent revocation
 * scenario), the inner retry alone cannot recover -- the stateid
 * stays revoked until the client gets a fresh layout from the
 * MDS.  ec_layout_refresh is the outer retry the inner path was
 * designed to feed into: free the stale layout, back off briefly,
 * re-LAYOUTGET, re-resolve mirrors, and let the caller retry the
 * failed stripe with the new stateid.  Bounded retry (3 attempts)
 * prevents a layout ping-pong with a competing writer; on
 * exhaustion the original -ESTALE propagates and the write fails
 * cleanly, preserving the fail-closed behavior.
 */
#define EC_OUTER_RETRY_MAX 3

/*
 * Bound on per-stripe NFS4ERR_DELAY retries in the full-stripe write path
 * (ec_write_encoding_with_file).  The MDS chunk-collision gate
 * (chunk.c axis-i PENDING-from-other-writer, axis-ii CAS) returns
 * NFS4ERR_DELAY when concurrent writers race on the same chunk; the
 * client must back off and retry rather than treating it as fatal.
 * Bound matches EC_RMW_RETRY_MAX in the sub-stripe RMW path below so
 * both write paths give up at the same point under sustained contention.
 */
#define EC_DELAY_RETRY_MAX 10

/* Earlier accepted shards remain owned by this attempt until discharge. */
bool ec_write_stripe_retry_safe(size_t earlier_stripes,
				unsigned int successful_shards)
{
	return !earlier_stripes && !successful_shards;
}

static int ec_layout_refresh(struct ec_context *ctx, struct mds_session *ms,
			     layouttype4 layout_type, layoutiomode4 iomode,
			     const struct authunix_parms *creds, int attempt)
{
	struct timespec delay = { 0, (long)(100 * 1000000) << (attempt - 1) };
	struct ec_layout fresh = { 0 };
	int ret;

#ifdef __APPLE__
	nanosleep(&delay, NULL);
#else
	clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
#endif

	/* Recovery must use the same caller authority as the initial layout. */
	ret = mds_layout_get(ms, &ctx->ctx_file, iomode, layout_type, creds,
			     &fresh);
	if (ret) {
		ec_log("ec_layout_refresh: LAYOUTGET failed: %d\n", ret);
		return ret;
	}
	/* Existing DS sessions may be reused only for the same ordered pool. */
	bool same = fresh.el_layout_type == ctx->ctx_layout.el_layout_type &&
		    fresh.el_nmirrors == ctx->ctx_layout.el_nmirrors &&
		    fresh.el_coding_type == ctx->ctx_layout.el_coding_type &&
		    fresh.el_k == ctx->ctx_layout.el_k &&
		    fresh.el_m == ctx->ctx_layout.el_m &&
		    fresh.el_nstripes == ctx->ctx_layout.el_nstripes &&
		    fresh.el_nlayout_mirrors ==
			    ctx->ctx_layout.el_nlayout_mirrors;

	if (same) {
		for (uint32_t i = 0; i < fresh.el_nmirrors; i++) {
			if (memcmp(fresh.el_mirrors[i].em_deviceid,
				   ctx->ctx_layout.el_mirrors[i].em_deviceid,
				   sizeof(deviceid4)) != 0) {
				same = false;
				break;
			}
		}
	}
	if (!same) {
		ec_log("ec_layout_refresh: layout shape or DS pool changed\n");
		(void)mds_layout_return(ms, &ctx->ctx_file, creds, &fresh);
		ec_layout_free(&fresh);
		return -EINVAL;
	}
	ec_layout_free(&ctx->ctx_layout);
	ctx->ctx_layout = fresh;

	/*
	 * Reuse the existing DS sessions (and their slot-sequence-ID
	 * state) -- a fresh ec_resolve_mirrors would calloc-overwrite
	 * ctx_ds_sess and reset every session to seqid=1, while the
	 * server side still has sl_seqid at the value reached during
	 * the prior failed CHUNK_WRITEs.  Mismatch surfaces as
	 * NFS4ERR_SEQ_MISORDERED on the very first op of the retry's
	 * COMPOUND and the trust check never runs.
	 *
	 * The bench-stack assumption is that the DS pool is stable
	 * across LAYOUTGET retries -- mirrors[i].em_deviceid resolves
	 * to the same DS as before -- so reusing ctx_devs (and the
	 * sessions hung off it) is safe.  Just propagate
	 * em_tight_coupled onto the new layout's mirrors so the
	 * stateid choice in ec_chunk_write/_read uses the right path.
	 */
	for (uint32_t i = 0; i < ctx->ctx_layout.el_nmirrors; i++) {
		struct ec_mirror *em = &ctx->ctx_layout.el_mirrors[i];

		em->em_tight_coupled = ctx->ctx_devs[i].ed_tight_coupled;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* EC Write                                                            */
/* ------------------------------------------------------------------ */

/* Discharge only writes whose CHUNK_WRITE acceptance is known.  A current
 * mixed reply uses its exact indices; completed shards use their checked
 * full request plan.  The caller must retain the original layout and DS
 * sessions until this walk finishes. */
int ec_rollback_whole_file_known(struct ec_context *ctx,
				 size_t completed_stripes,
				 unsigned int successful_shards,
				 int failed_mirror, uint32_t blocks_per_stripe,
				 uint32_t chunk_sz, size_t shard_size,
				 struct ps_chunk_write_observation *observation)
{
	uint32_t *indices;
	int cleanup_error = 0;
	int mirrors;

	if (!ctx || !ctx->ctx_ds_sess || !ctx->ctx_layout.el_mirrors ||
	    !ctx->ctx_encoding || !observation || !blocks_per_stripe ||
	    !chunk_sz || !shard_size)
		return -EINVAL;
	mirrors = ctx->ctx_k + ctx->ctx_m;
	if (mirrors <= 0 || (uint32_t)mirrors > ctx->ctx_layout.el_nmirrors ||
	    successful_shards > (unsigned int)mirrors ||
	    failed_mirror >= mirrors || failed_mirror < -1 ||
	    (failed_mirror >= 0 &&
	     successful_shards >= (unsigned int)mirrors) ||
	    completed_stripes >
		    UINT32_MAX / blocks_per_stripe -
			    (successful_shards || failed_mirror >= 0))
		return -EINVAL;
	indices = observation->accepted_indices;
	if (failed_mirror >= 0 && !observation->valid) {
		ec_log("ec_write: mirror %d has no accepted-set receipt; "
		       "discharge uncertain\n",
		       failed_mirror);
		cleanup_error = -EIO;
	}
	for (size_t s = completed_stripes +
			(successful_shards || failed_mirror >= 0);
	     s > 0; s--) {
		size_t stripe = s - 1;
		int last_mirror = stripe == completed_stripes ?
					  (int)successful_shards :
					  mirrors - 1;
		uint64_t base = (uint64_t)stripe * blocks_per_stripe;
		uint32_t first_owner = (uint32_t)base;

		for (int i = last_mirror; i >= 0; i--) {
			struct ec_mirror *em;
			struct authunix_parms auth;
			const struct authunix_parms *rollback_creds;
			uint32_t requested, accepted;
			int mirror, cleanup_ret;

			if (stripe == completed_stripes &&
			    i == (int)successful_shards) {
				if (failed_mirror < 0 || !observation->valid ||
				    !observation->accepted_count)
					continue;
				mirror = failed_mirror;
				requested = observation->requested_count;
				accepted = observation->accepted_count;
			} else {
				mirror = i;
				cleanup_ret = ds_chunk_write_plan(
					base, chunk_sz,
					(uint32_t)shard_write_size(
						ctx->ctx_encoding, mirror,
						shard_size),
					first_owner, &requested);
				if (cleanup_ret) {
					ec_log("ec_write: stripe %zu mirror %d "
					       "rollback plan failed: %d\n",
					       stripe, mirror, cleanup_ret);
					cleanup_error = -EIO;
					continue;
				}
				accepted = requested;
				for (uint32_t j = 0; j < accepted; j++)
					indices[j] = j;
			}
			em = &ctx->ctx_layout.el_mirrors[mirror];
			cleanup_ret =
				ec_chunk_auth(ctx, em, &auth, &rollback_creds);
			if (!cleanup_ret)
				cleanup_ret = ds_chunk_rollback_accepted(
					ctx->ctx_ds_sess[mirror], em->em_fh,
					em->em_fh_len, base, requested,
					ctx->ctx_cohort_id, em->em_client_id,
					first_owner, indices, accepted,
					&em->em_data_stateid, rollback_creds);
			if (cleanup_ret) {
				ec_log("ec_write: stripe %zu mirror %d "
				       "rollback failed: %d\n",
				       stripe, mirror, cleanup_ret);
				cleanup_error = -EIO;
			}
		}
	}
	return cleanup_error;
}

int ec_write_encoding_with_file(struct mds_session *ms, struct mds_file *mf,
				const uint8_t *data, size_t data_len, int k,
				int m, enum ec_encoding_type encoding_type,
				layouttype4 layout_type, size_t shard_size,
				const struct authunix_parms *creds,
				struct ps_listener_state *pls)
{
	struct ec_context ctx;
	size_t stripe_data, padded_len, nstripes;
	struct ps_chunk_write_observation *write_observation = NULL;
	size_t completed_stripes = 0;
	unsigned int successful_shards = 0;
	int failed_mirror = -1;
	bool commit_started = false;
	int ret;

	if (!mf) {
		ec_log("ec_write_with_file: NULL mds_file\n");
		return -EINVAL;
	}

	if (shard_size == 0 || (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX) {
		/*
		 * Mojette grids index columns as uint64_t.  A non-multiple
		 * of 8 leaves a fractional column at the tail and breaks
		 * the encoding.  RS uses bytes directly but the same
		 * constraint costs nothing.  The upper bound bounds
		 * stripe_data = k * shard_size against (size_t) overflow
		 * for caller-passed garbage.
		 */
		return -EINVAL;
	}

	/*
	 * MIRROR semantics inside this function: every data_shards[i]
	 * points at the SAME stripe offset and every mirror replica
	 * receives the same bytes via CHUNK_WRITE / ds_write.  The
	 * encoder (ec_mirror_create) is the no-op for the aliased-
	 * buffer case; the actual replication is the per-mirror fan-
	 * out loop below.  stripe_data and the data_shards stride
	 * pick up the per-encoding branch immediately below.
	 */
	const bool is_mirror = (encoding_type == EC_ENCODING_REPLICATED);

	memset(&ctx, 0, sizeof(ctx));
	ctx.ctx_ms = ms;
	ctx.ctx_k = k;
	ctx.ctx_m = m;
	ctx.ctx_cohort_id = ec_alloc_cohort_id();
	ctx.ctx_pls = pls;
	ctx.ctx_file = *mf; /* caller owns the underlying mf; we shallow-copy */

	ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
	if (!ctx.ctx_encoding)
		return -ENOMEM;
	if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
		ret = -EINVAL;
		goto out_encoding;
	}
	stripe_data = is_mirror ? shard_size : (size_t)k * shard_size;
	ret = ec_stripe_round_up(data_len, stripe_data, &nstripes, &padded_len);
	if (ret)
		goto out_encoding;

	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_RW, layout_type,
			     creds, &ctx.ctx_layout);
	if (ret) {
		ec_log("ec_write: LAYOUTGET failed: %d\n", ret);
		goto out_encoding;
	}

	ec_log("ec_write: LAYOUTGET ok: %u mirrors, type=%u\n",
	       ctx.ctx_layout.el_nmirrors, ctx.ctx_layout.el_layout_type);

	ret = ec_layout_validate_request(&ctx.ctx_layout, k, m, encoding_type);
	if (ret) {
		ec_log("ec_write: layout encoding/geometry mismatch\n");
		goto out_layout;
	}

	/* Resolve device IDs --> DS addresses, connect. */
	ret = ec_resolve_mirrors(&ctx);
	if (ret) {
		ec_log("ec_write: resolve_mirrors failed: %d\n", ret);
		goto out_layout;
	}
	ec_log("ec_write: resolved %u mirrors\n", ctx.ctx_layout.el_nmirrors);

	/*
	 * Pad data to a multiple of stripe_data.  For striping encodings
	 * each stripe encodes k shards of shard_size bytes, so
	 * stripe_data = k * shard_size.  For MIRROR each "stripe" is
	 * one chunk's worth of bytes replicated to N data servers, so
	 * stripe_data = shard_size.
	 */
	uint8_t *padded = calloc(1, padded_len);

	if (!padded) {
		ret = -ENOMEM;
		goto out_conns;
	}
	memcpy(padded, data, data_len);

	/*
	 * Some encodings fix their own parity count.  linux-md-raid is
	 * RAID6: it always generates the P and Q syndrome, so ec_m is 2
	 * whatever the caller asked for.  Sizing the parity array from
	 * the caller's m while the encoder writes ec_m shards runs off
	 * the end -- a 4+1 request reached linux_md_encode's parity[1]
	 * and read a pointer past a one-element allocation.
	 *
	 * Growing the array instead would not help: the layout carries
	 * k+m data servers, so there is nowhere to put the extra shard.
	 * A geometry the encoding cannot satisfy is a caller error, so
	 * say so rather than encode into memory that is not there.
	 */
	if (ctx.ctx_encoding && ctx.ctx_encoding->ec_m != m) {
		ec_log("ec_write: %s fixes m=%d, caller asked for m=%d\n",
		       ctx.ctx_encoding->ec_name ? ctx.ctx_encoding->ec_name :
						   "encoding",
		       ctx.ctx_encoding->ec_m, m);
		free(padded);
		ret = -EINVAL;
		goto out_conns;
	}

	/* Allocate shard pointer arrays. */
	uint8_t **data_shards = calloc(k, sizeof(uint8_t *));
	uint8_t **parity_shards = m ? calloc(m, sizeof(uint8_t *)) : NULL;

	if (!data_shards || (m && !parity_shards)) {
		free(data_shards);
		free(parity_shards);
		free(padded);
		ret = -ENOMEM;
		goto out_conns;
	}

	for (int i = 0; i < m; i++) {
		size_t psz =
			shard_write_size(ctx.ctx_encoding, k + i, shard_size);

		parity_shards[i] = calloc(1, psz);
		if (!parity_shards[i]) {
			for (int j = 0; j < i; j++)
				free(parity_shards[j]);
			free(data_shards);
			free(parity_shards);
			free(padded);
			ret = -ENOMEM;
			goto out_conns;
		}
	}

	/*
	 * For non-systematic encodings, encode overwrites data[].
	 * Allocate separate buffers so we don't corrupt padded[].
	 */
	bool nonsys = (encoding_type == EC_ENCODING_MOJETTE_NONSYS);
	uint8_t **enc_data = data_shards;

	if (nonsys) {
		enc_data = calloc(k, sizeof(uint8_t *));
		if (!enc_data) {
			ret = -ENOMEM;
			goto out_parity;
		}
		for (int i = 0; i < k; i++) {
			size_t dsz = shard_write_size(ctx.ctx_encoding, i,
						      shard_size);

			enc_data[i] = calloc(1, dsz);
			if (!enc_data[i]) {
				for (int j = 0; j < i; j++)
					free(enc_data[j]);
				free(enc_data);
				ret = -ENOMEM;
				goto out_parity;
			}
		}
	}

	/* Encode and write each stripe. */
	uint32_t chunk_sz = ctx.ctx_layout.el_chunk_size;

	if (chunk_sz == 0)
		chunk_sz = (uint32_t)shard_size;

	/*
	 * DS file offset stride per stripe.  For encodings with variable
	 * shard sizes (Mojette non-systematic), the largest projection
	 * determines the stride so that consecutive stripes don't
	 * overlap on disk.
	 */
	size_t ds_stride = shard_size;

	for (int i = 0; i < k + m; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		if (sz > ds_stride)
			ds_stride = sz;
	}
	uint32_t blocks_per_stripe = 0;
	uint32_t total_blocks = 0;

	if (ctx.ctx_ds_sess) {
		ret = ec_checked_block_plan(nstripes, ds_stride, chunk_sz,
					    &blocks_per_stripe, &total_blocks);
		if (ret)
			goto out_nonsys;
		write_observation = calloc(1, sizeof(*write_observation));
		if (!write_observation) {
			ret = -ENOMEM;
			goto out_nonsys;
		}
	}

	for (size_t s = 0; s < nstripes; s++) {
		int outer_retry = 0;
		int delay_retry = 0;

retry_stripe:
		successful_shards = 0;
		failed_mirror = -1;
		/*
		 * Point data shards into the padded buffer.  Striping
		 * encodings (RS / Mojette / STRIPE) give each shard a
		 * disjoint shard_size slice of the stripe.  MIRROR
		 * points every shard at the same shard_size slice;
		 * the replication happens when we fan out the writes
		 * to N mirrors below.
		 */
		for (int i = 0; i < k; i++)
			data_shards[i] =
				padded + s * stripe_data +
				(is_mirror ? 0 : (size_t)i * shard_size);

		if (nonsys) {
			for (int i = 0; i < k; i++)
				memcpy(enc_data[i], data_shards[i], shard_size);
		}

		ret = ctx.ctx_encoding->ec_encode(
			ctx.ctx_encoding, nonsys ? enc_data : data_shards,
			parity_shards, shard_size);
		if (ret) {
			ec_log("ec_write: encode failed: %d\n", ret);
			break;
		}

		/* Write data shards to mirrors 0..k-1. */
		for (int i = 0; i < k; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			uint32_t wsz = (uint32_t)shard_write_size(
				ctx.ctx_encoding, i, shard_size);
			uint8_t *src = nonsys ? enc_data[i] : data_shards[i];

			ec_log("ec_write: stripe %zu data[%d] "
			       "fh_len=%u wsz=%u\n",
			       s, i, em->em_fh_len, wsz);
			if (ctx.ctx_ds_sess) {
				/* Whole-file path: no RMW, no guard. */
				ret = ec_chunk_write_observed(
					&ctx, i,
					(uint64_t)s * blocks_per_stripe,
					chunk_sz, src, wsz, ctx.ctx_cohort_id,
					(uint32_t)(s * blocks_per_stripe), NULL,
					write_observation);
			} else {
				ret = ds_write(&ctx.ctx_conns[i], em->em_fh,
					       em->em_fh_len, s * ds_stride,
					       src, wsz);
			}
			if (ret) {
				failed_mirror = i;
				ec_log("ec_write: data[%d] FAILED: %d\n", i,
				       ret);
				ec_report_ds_error(&ctx, i, OP_WRITE);
				break;
			}
			ec_log("ec_write: data[%d] ok\n", i);
			successful_shards++;
		}
		if (ret == -ESTALE &&
		    ec_write_stripe_retry_safe(s, successful_shards) &&
		    outer_retry < EC_OUTER_RETRY_MAX) {
			outer_retry++;
			ec_log("ec_write: stripe %zu data STALE, "
			       "outer retry %d/%d (re-LAYOUTGET)\n",
			       s, outer_retry, EC_OUTER_RETRY_MAX);
			ret = ec_layout_refresh(&ctx, ms, layout_type,
						LAYOUTIOMODE4_RW, creds,
						outer_retry);
			if (ret == 0)
				goto retry_stripe;
			ec_log("ec_write: stripe %zu refresh failed: %d, "
			       "giving up\n",
			       s, ret);
			ret = -ESTALE;
			break;
		}
		if (ret == -EAGAIN &&
		    ec_write_stripe_retry_safe(s, successful_shards) &&
		    delay_retry < EC_DELAY_RETRY_MAX) {
			/*
			 * MDS chunk-collision gate signalled NFS4ERR_DELAY
			 * on a concurrent-writer race.  Back off with
			 * exponential delay + jitter (mirrors the
			 * sub-stripe RMW pattern in ec_write_encoding_range)
			 * and retry the whole stripe.
			 */
			long base_ms = 50L << delay_retry;
			if (base_ms > 500)
				base_ms = 500;
			long jitter_ms = rand() & 0x3f;
			long sleep_ms = base_ms + jitter_ms;
			struct timespec delay = { 0, sleep_ms * 1000000L };
			delay_retry++;
			ec_log("ec_write: stripe %zu data DELAY, retry "
			       "%d/%d (sleep %ldms)\n",
			       s, delay_retry, EC_DELAY_RETRY_MAX, sleep_ms);
#ifdef __APPLE__
			nanosleep(&delay, NULL);
#else
			clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
#endif
			goto retry_stripe;
		}
		if (!ec_write_stripe_retry_safe(s, successful_shards) &&
		    (ret == -ESTALE || ret == -EAGAIN))
			ret = -EIO;
		if (ret)
			break;

		/* Write parity shards to mirrors k..k+m-1. */
		for (int i = 0; i < m; i++) {
			struct ec_mirror *em =
				&ctx.ctx_layout.el_mirrors[k + i];
			uint32_t wsz = (uint32_t)shard_write_size(
				ctx.ctx_encoding, k + i, shard_size);

			ec_log("ec_write: stripe %zu parity[%d] "
			       "fh_len=%u wsz=%u\n",
			       s, i, em->em_fh_len, wsz);
			if (ctx.ctx_ds_sess) {
				/* Whole-file path: no RMW, no guard. */
				ret = ec_chunk_write_observed(
					&ctx, k + i,
					(uint64_t)s * blocks_per_stripe,
					chunk_sz, parity_shards[i], wsz,
					ctx.ctx_cohort_id,
					(uint32_t)(s * blocks_per_stripe), NULL,
					write_observation);
			} else {
				ret = ds_write(&ctx.ctx_conns[k + i], em->em_fh,
					       em->em_fh_len, s * ds_stride,
					       parity_shards[i], wsz);
			}
			if (ret) {
				failed_mirror = k + i;
				ec_log("ec_write: parity[%d] FAILED: %d\n", i,
				       ret);
				ec_report_ds_error(&ctx, k + i, OP_WRITE);
				break;
			}
			ec_log("ec_write: parity[%d] ok\n", i);
			successful_shards++;
		}
		if (ret == -ESTALE &&
		    ec_write_stripe_retry_safe(s, successful_shards) &&
		    outer_retry < EC_OUTER_RETRY_MAX) {
			outer_retry++;
			ec_log("ec_write: stripe %zu parity STALE, "
			       "outer retry %d/%d (re-LAYOUTGET)\n",
			       s, outer_retry, EC_OUTER_RETRY_MAX);
			ret = ec_layout_refresh(&ctx, ms, layout_type,
						LAYOUTIOMODE4_RW, creds,
						outer_retry);
			if (ret == 0)
				goto retry_stripe;
			ec_log("ec_write: stripe %zu refresh failed: %d, "
			       "giving up\n",
			       s, ret);
			ret = -ESTALE;
			break;
		}
		if (ret == -EAGAIN &&
		    ec_write_stripe_retry_safe(s, successful_shards) &&
		    delay_retry < EC_DELAY_RETRY_MAX) {
			long base_ms = 50L << delay_retry;
			if (base_ms > 500)
				base_ms = 500;
			long jitter_ms = rand() & 0x3f;
			long sleep_ms = base_ms + jitter_ms;
			struct timespec delay = { 0, sleep_ms * 1000000L };
			delay_retry++;
			ec_log("ec_write: stripe %zu parity DELAY, retry "
			       "%d/%d (sleep %ldms)\n",
			       s, delay_retry, EC_DELAY_RETRY_MAX, sleep_ms);
#ifdef __APPLE__
			nanosleep(&delay, NULL);
#else
			clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
#endif
			goto retry_stripe;
		}
		if (!ec_write_stripe_retry_safe(s, successful_shards) &&
		    (ret == -ESTALE || ret == -EAGAIN))
			ret = -EIO;
		if (ret)
			break;
		completed_stripes = s + 1;
	}

	/* Every successful stripe is now represented by completed_stripes. */
	if (!ret)
		successful_shards = 0;
	/* FINALIZE + COMMIT for CHUNK ops (v2). */
	if (ret == 0 && ctx.ctx_ds_sess) {
		/*
		 * Per-stripe block stride is the checked ceiling of
		 * ds_stride / chunk_sz. This range covers the file space
		 * the largest parity shard occupies; sparse-writing shards (data
		 * shards under Mojette systematic, which write 1 block
		 * per stride; parity[0] which writes 3 of 4) leave holes
		 * within this range.  chunk_store_transition skips
		 * EMPTY blocks so the FINALIZE/COMMIT is correct for
		 * sparse layouts as well as RS's contiguous layout.
		 */
		for (int i = 0; i < k + m && ret == 0; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			struct authunix_parms auth;
			const struct authunix_parms *creds;

			ret = ec_chunk_auth(&ctx, em, &auth, &creds);
			if (ret)
				break;
			ret = ds_chunk_finalize(ctx.ctx_ds_sess[i], em->em_fh,
						em->em_fh_len, 0, total_blocks,
						ctx.ctx_cohort_id,
						em->em_client_id, 0,
						&em->em_data_stateid, creds);
		}
		for (int i = 0; i < k + m && ret == 0; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			struct authunix_parms auth;
			const struct authunix_parms *creds;

			ret = ec_chunk_auth(&ctx, em, &auth, &creds);
			if (ret)
				break;
			commit_started = true;
			ret = ds_chunk_commit(ctx.ctx_ds_sess[i], em->em_fh,
					      em->em_fh_len, 0, total_blocks,
					      ctx.ctx_cohort_id,
					      em->em_client_id, 0,
					      &em->em_data_stateid, NULL,
					      creds);
		}
	}

out_nonsys:
	if (ret && ctx.ctx_ds_sess && write_observation && !commit_started &&
	    (completed_stripes || successful_shards ||
	     (failed_mirror >= 0 && write_observation->valid &&
	      write_observation->accepted_count))) {
		int cleanup_ret = ec_rollback_whole_file_known(
			&ctx, completed_stripes, successful_shards,
			failed_mirror, blocks_per_stripe, chunk_sz, shard_size,
			write_observation);

		if (cleanup_ret)
			ret = -EIO;
	}
	free(write_observation);
	if (nonsys) {
		for (int i = 0; i < k; i++)
			free(enc_data[i]);
		free(enc_data);
	}

out_parity:
	for (int i = 0; i < m; i++)
		free(parity_shards[i]);
	free(parity_shards);
	free(data_shards);
	free(padded);

out_conns:
	ec_disconnect_all(&ctx);
out_layout:
	mds_layout_return(ms, &ctx.ctx_file, creds, &ctx.ctx_layout);
	ec_layout_free(&ctx.ctx_layout);
out_encoding:
	ec_encoding_destroy(ctx.ctx_encoding);
	return ret;
}

/*
 * Per-stripe write primitive.
 *
 * Encodes and writes exactly one fully-dirty stripe at file-level
 * stripe number `stripe_no` using its own LAYOUTGET / FINALIZE /
 * COMMIT / LAYOUTRETURN cycle.  The DS-side block offset is
 * derived from `stripe_no` so two concurrent PSes writing
 * disjoint stripes of the same upstream file do not stomp on each
 * other's bytes -- that is the 4a multi-writer-shared-file fix.
 *
 * Caller MUST pass exactly k * shard_size bytes in
 * stripe_bytes -- partial-stripe RMW is handled outside this
 * primitive.  The structure intentionally
 * mirrors ec_write_encoding_with_file's per-stripe inner loop body
 * to keep the failure modes (encode error, DS write error,
 * NFS4ERR_BAD_STATEID retry via ec_chunk_write, ESTALE outer
 * retry via ec_layout_refresh) identical.  A refactor that
 * factors the shared inner loop into a helper is tracked in the
 * 4b.8 wrap-up; for now the duplication is contained.
 */
int ec_write_stripe_with_file(struct mds_session *ms, struct mds_file *mf,
			      uint64_t stripe_no, const uint8_t *stripe_bytes,
			      size_t stripe_len, int k, int m,
			      enum ec_encoding_type encoding_type,
			      layouttype4 layout_type, size_t shard_size,
			      const struct authunix_parms *creds,
			      uint8_t mds_verf_out[8], bool *mds_verf_set_out,
			      struct ps_listener_state *pls, void *ctx_in_out)
{
	/* Shared-context fast path: if the
	 * caller passes a populated ctx, skip the per-call encoding /
	 * LAYOUTGET / ec_resolve_mirrors and the matching
	 * ec_disconnect_all + LAYOUTRETURN.  Re-uses DS sessions across
	 * stripes within one ec_write_encoding_range call.  Local `ctx` is
	 * a working copy: we copy IN from the shared ctx (if any) at
	 * the top and copy OUT to it (if any) at the bottom so any
	 * mid-flight ec_layout_refresh propagates.
	 */
	struct ec_context *shared_ctx = (struct ec_context *)ctx_in_out;
	struct ec_context ctx;
	uint8_t **data_shards = NULL;
	uint8_t **parity_shards = NULL;
	uint8_t **enc_data = NULL;
	bool nonsys;
	uint32_t chunk_sz;
	uint32_t blocks_per_stripe = 0, owner_id = 0;
	uint64_t base_block = 0;
	size_t ds_stride;
	int outer_retry = 0;
	/* The caller cannot re-LAYOUTGET over an accepted shard. */
	unsigned int successful_shards = 0;
	int failed_mirror = -1;
	bool commit_started = false;
	struct ps_chunk_write_observation *write_observation = NULL;
	int ret;

	if (shared_ctx)
		ctx = *shared_ctx; /* shallow-copy populated state */

	if (!mf || !stripe_bytes) {
		ec_log("ec_write_stripe: NULL mf / stripe_bytes\n");
		return -EINVAL;
	}

	if (shard_size == 0 || (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX) {
		/*
		 * Same constraint as ec_write_encoding_with_file: Mojette
		 * grids index columns as uint64_t and the upper bound
		 * defends against caller-passed garbage when computing
		 * stripe_data = k * shard_size.
		 */
		return -EINVAL;
	}

	if (k <= 0 || m < 0)
		return -EINVAL;
	const bool is_mirror = encoding_type == EC_ENCODING_REPLICATED;
	if (m == 0 && encoding_type != EC_ENCODING_STRIPE && !is_mirror)
		return -EINVAL;
	size_t logical_stripe = is_mirror ? shard_size : (size_t)k * shard_size;
	if (stripe_len != logical_stripe) {
		/*
		 * The PS direct-write walker invokes this only for entries
		 * with every byte accepted into its buffer. A mismatch is a
		 * programmer error
		 * upstream -- the buffer's geometry diverged from what
		 * the caller passed.  REPLICATED carries one logical
		 * shard_size block; striped profiles carry k blocks.
		 */
		ec_log("ec_write_stripe: stripe_len %zu != logical %zu\n",
		       stripe_len, logical_stripe);
		return -EINVAL;
	}

	if (!shared_ctx) {
		memset(&ctx, 0, sizeof(ctx));
		ctx.ctx_ms = ms;
		ctx.ctx_k = k;
		ctx.ctx_m = m;
		ctx.ctx_pls = pls;
		ctx.ctx_file = *mf; /* shallow copy; caller owns mf */

		ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
		if (!ctx.ctx_encoding)
			return -ENOMEM;
		if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
			ret = -EINVAL;
			goto out_encoding;
		}

		ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_RW,
				     layout_type, creds, &ctx.ctx_layout);
		if (ret) {
			ec_log("ec_write_stripe: LAYOUTGET failed: %d\n", ret);
			goto out_encoding;
		}

		ret = ec_layout_validate_request(&ctx.ctx_layout, k, m,
						 encoding_type);
		if (ret) {
			ec_log("ec_write_stripe: layout encoding/geometry mismatch\n");
			goto out_layout;
		}

		ret = ec_resolve_mirrors(&ctx);
		if (ret) {
			ec_log("ec_write_stripe: resolve_mirrors failed: %d\n",
			       ret);
			goto out_layout;
		}
	}
	ctx.ctx_cohort_id = ec_alloc_cohort_id();

	data_shards = calloc(k, sizeof(uint8_t *));
	parity_shards = m ? calloc(m, sizeof(uint8_t *)) : NULL;
	if (!data_shards || (m && !parity_shards)) {
		ret = -ENOMEM;
		goto out_shards;
	}

	for (int i = 0; i < m; i++) {
		size_t psz =
			shard_write_size(ctx.ctx_encoding, k + i, shard_size);

		parity_shards[i] = calloc(1, psz);
		if (!parity_shards[i]) {
			ret = -ENOMEM;
			goto out_shards;
		}
	}

	nonsys = (encoding_type == EC_ENCODING_MOJETTE_NONSYS);
	if (nonsys) {
		enc_data = calloc(k, sizeof(uint8_t *));
		if (!enc_data) {
			ret = -ENOMEM;
			goto out_shards;
		}
		for (int i = 0; i < k; i++) {
			size_t dsz = shard_write_size(ctx.ctx_encoding, i,
						      shard_size);

			enc_data[i] = calloc(1, dsz);
			if (!enc_data[i]) {
				ret = -ENOMEM;
				goto out_shards;
			}
		}
	}

	chunk_sz = ctx.ctx_layout.el_chunk_size;
	if (chunk_sz == 0)
		chunk_sz = (uint32_t)shard_size;

	ds_stride = shard_size;
	for (int i = 0; i < k + m; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		if (sz > ds_stride)
			ds_stride = sz;
	}
	if (ctx.ctx_ds_sess) {
		ret = ec_checked_block_base(stripe_no, ds_stride, chunk_sz,
					    &blocks_per_stripe, &base_block,
					    &owner_id);
		if (ret)
			goto out_shards;
		write_observation = calloc(1, sizeof(*write_observation));
		if (!write_observation) {
			ret = -ENOMEM;
			goto out_shards;
		}
	}

retry_stripe:
	successful_shards = 0;
	failed_mirror = -1;
	/* Point data shards into stripe_bytes (the encode call only
	 * reads from data_shards; the nonsys copy below provides a
	 * separate mutable buffer for encodings that overwrite their input).
	 */
	for (int i = 0; i < k; i++)
		data_shards[i] = (uint8_t *)stripe_bytes +
				 (is_mirror ? 0 : (size_t)i * shard_size);

	if (nonsys) {
		for (int i = 0; i < k; i++)
			memcpy(enc_data[i], data_shards[i], shard_size);
	}

	ret = ctx.ctx_encoding->ec_encode(ctx.ctx_encoding,
					  nonsys ? enc_data : data_shards,
					  parity_shards, shard_size);
	if (ret) {
		ec_log("ec_write_stripe: encode failed: %d\n", ret);
		goto out_shards;
	}

	/* Write data shards to mirrors 0..k-1 at the stripe's DS offset.
	 * If the shared ctx captured guards from a matching
	 * ec_read_stripe_with_file (the RMW prefix read), present each
	 * shard's read-time chunk_guard4 as a cwa_guard on the
	 * CHUNK_WRITE so the server CAS-checks the generation it
	 * assigned.  -EAGAIN bubbles up
	 * (mapped from NFS4ERR_DELAY) and the outer RMW retry redoes
	 * the read with fresh state. */
	for (int i = 0; i < k; i++) {
		struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
		uint32_t wsz = (uint32_t)shard_write_size(ctx.ctx_encoding, i,
							  shard_size);
		uint8_t *src = nonsys ? enc_data[i] : data_shards[i];
		const chunk_guard4 *guard = NULL;

		if (shared_ctx && ctx.ctx_read_owners_valid &&
		    i < EC_CTX_MAX_MIRRORS)
			guard = &ctx.ctx_read_guards[i];

		if (ctx.ctx_ds_sess) {
			ret = ec_chunk_write_observed(&ctx, i, base_block,
						      chunk_sz, src, wsz,
						      ctx.ctx_cohort_id,
						      owner_id, guard,
						      write_observation);
		} else {
			ret = ds_write(&ctx.ctx_conns[i], em->em_fh,
				       em->em_fh_len, stripe_no * ds_stride,
				       src, wsz);
		}
		if (ret) {
			failed_mirror = i;
			ec_log("ec_write_stripe: stripe %llu data[%d] "
			       "FAILED: %d\n",
			       (unsigned long long)stripe_no, i, ret);
			ec_report_ds_error(&ctx, i, OP_WRITE);
			break;
		}
		successful_shards++;
	}
	/* A guarded RMW cannot reuse its read-time guard after a layout
	 * refresh; the caller must start a new read/merge transaction. */
	if (ret == -ESTALE &&
	    ec_write_stripe_retry_safe(0, successful_shards) &&
	    !(shared_ctx && ctx.ctx_read_owners_valid) &&
	    outer_retry < EC_OUTER_RETRY_MAX) {
		outer_retry++;
		ec_log("ec_write_stripe: stripe %llu data STALE, "
		       "outer retry %d/%d (re-LAYOUTGET)\n",
		       (unsigned long long)stripe_no, outer_retry,
		       EC_OUTER_RETRY_MAX);
		ret = ec_layout_refresh(&ctx, ms, layout_type, LAYOUTIOMODE4_RW,
					creds, outer_retry);
		if (ret == 0)
			goto retry_stripe;
		ret = -ESTALE;
		goto out_shards;
	}
	if (!ec_write_stripe_retry_safe(0, successful_shards) &&
	    (ret == -ESTALE || ret == -EAGAIN))
		ret = -EIO;
	if (ret)
		goto out_shards;

	/* Write parity shards to mirrors k..k+m-1.  Parity is NEVER
	 * guarded: the writer didn't read parity to encode (parity is
	 * computed from data), so there's no read-time version to
	 * present.  Data-shard guards above already catch the cross-
	 * writer RMW conflict and bail before parity writes happen,
	 * so parity-level last-write-wins doesn't matter -- the only
	 * way we reach parity writes is when the data writes all
	 * succeeded (one writer wins the CAS, the other gets -EAGAIN
	 * and bails before its parity goes out). */
	for (int i = 0; i < m; i++) {
		struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[k + i];
		uint32_t wsz = (uint32_t)shard_write_size(ctx.ctx_encoding,
							  k + i, shard_size);

		if (ctx.ctx_ds_sess) {
			ret = ec_chunk_write_observed(
				&ctx, k + i, base_block, chunk_sz,
				parity_shards[i], wsz, ctx.ctx_cohort_id,
				owner_id, NULL, write_observation);
		} else {
			ret = ds_write(&ctx.ctx_conns[k + i], em->em_fh,
				       em->em_fh_len, stripe_no * ds_stride,
				       parity_shards[i], wsz);
		}
		if (ret) {
			failed_mirror = k + i;
			ec_log("ec_write_stripe: stripe %llu parity[%d] "
			       "FAILED: %d\n",
			       (unsigned long long)stripe_no, i, ret);
			ec_report_ds_error(&ctx, k + i, OP_WRITE);
			break;
		}
		successful_shards++;
	}
	if (ret == -ESTALE &&
	    ec_write_stripe_retry_safe(0, successful_shards) &&
	    outer_retry < EC_OUTER_RETRY_MAX) {
		outer_retry++;
		ec_log("ec_write_stripe: stripe %llu parity STALE, "
		       "outer retry %d/%d (re-LAYOUTGET)\n",
		       (unsigned long long)stripe_no, outer_retry,
		       EC_OUTER_RETRY_MAX);
		ret = ec_layout_refresh(&ctx, ms, layout_type, LAYOUTIOMODE4_RW,
					creds, outer_retry);
		if (ret == 0)
			goto retry_stripe;
		ret = -ESTALE;
		goto out_shards;
	}
	if (!ec_write_stripe_retry_safe(0, successful_shards) &&
	    (ret == -ESTALE || ret == -EAGAIN))
		ret = -EIO;
	if (ret)
		goto out_shards;

	/*
	 * FINALIZE + COMMIT for just this stripe's blocks (v2 only).
	 * blocks_per_stripe matches ec_write_encoding_with_file's
	 * per-stripe block stride; the [base_block, base_block +
	 * blocks_per_stripe) range covers the file space the parity-
	 * largest shard occupies, with sparse encodings leaving holes
	 * that chunk_store_transition skips.
	 */
	if (ctx.ctx_ds_sess) {
		uint8_t first_verf[8];
		bool captured_verf = false;

		for (int i = 0; i < k + m && ret == 0; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			struct authunix_parms auth;
			const struct authunix_parms *creds;

			ret = ec_chunk_auth(&ctx, em, &auth, &creds);
			if (ret)
				break;
			ret = ds_chunk_finalize(ctx.ctx_ds_sess[i], em->em_fh,
						em->em_fh_len, base_block,
						blocks_per_stripe,
						ctx.ctx_cohort_id,
						em->em_client_id, owner_id,
						&em->em_data_stateid, creds);
		}
		for (int i = 0; i < k + m && ret == 0; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			struct authunix_parms auth;
			const struct authunix_parms *creds;

			ret = ec_chunk_auth(&ctx, em, &auth, &creds);
			if (ret)
				break;
			/*
			 * Capture the writeverf from mirror 0 only.  The loop exits on the
			 * first error (ret != 0 in the for-condition);
			 * if mirror 0 errors no verifier is captured.
			 * Otherwise mirror 0's writeverf is the sample
			 * we keep and we pass NULL for mirrors
			 * 1..k+m-1 to skip the per-call copy.  One
			 * verifier per stripe-flush is sufficient: it is
			 * monotonic per upstream boot epoch and is fed by the
			 * FILE_SYNC4 inline flush path into the WRITE-reply
			 * composer.
			 */
			commit_started = true;
			ret = ds_chunk_commit(
				ctx.ctx_ds_sess[i], em->em_fh, em->em_fh_len,
				base_block, blocks_per_stripe,
				ctx.ctx_cohort_id, em->em_client_id, owner_id,
				&em->em_data_stateid,
				captured_verf ? NULL : first_verf, creds);
			if (ret == 0 && !captured_verf)
				captured_verf = true;
		}

		if (ret == 0 && captured_verf && mds_verf_out &&
		    mds_verf_set_out) {
			memcpy(mds_verf_out, first_verf, 8);
			*mds_verf_set_out = true;
		}
	}

out_shards:
	/* A failed write may still have an exact accepted subset.  Discharge
	 * that subset before the earlier, fully accepted shards.  After COMMIT
	 * starts, some shards may already be durable and cannot be rolled back.
	 */
	if (ret && ctx.ctx_ds_sess && write_observation && !commit_started &&
	    (successful_shards ||
	     (failed_mirror >= 0 && write_observation->valid &&
	      write_observation->accepted_count))) {
		uint32_t *indices = write_observation->accepted_indices;
		int cleanup_error = 0;

		if (failed_mirror >= 0 && !write_observation->valid)
			ec_log("ec_write_stripe: stripe %llu mirror %d "
			       "has no accepted-set receipt; discharge uncertain\n",
			       (unsigned long long)stripe_no, failed_mirror);

		for (int i = (int)successful_shards; i >= 0; i--) {
			struct ec_mirror *em;
			struct authunix_parms auth;
			const struct authunix_parms *rollback_creds;
			uint32_t requested, accepted;
			int mirror, cleanup_ret;

			if (i == (int)successful_shards) {
				if (failed_mirror < 0 ||
				    !write_observation->valid ||
				    !write_observation->accepted_count)
					continue;
				mirror = failed_mirror;
				requested = write_observation->requested_count;
				accepted = write_observation->accepted_count;
			} else {
				size_t wsz;

				mirror = i;
				wsz = shard_write_size(ctx.ctx_encoding, mirror,
						       shard_size);
				cleanup_ret = ds_chunk_write_plan(
					base_block, chunk_sz, (uint32_t)wsz,
					owner_id, &requested);
				if (cleanup_ret) {
					ec_log("ec_write_stripe: stripe %llu mirror %d "
					       "rollback plan failed: %d\n",
					       (unsigned long long)stripe_no,
					       mirror, cleanup_ret);
					cleanup_error = -EIO;
					continue;
				}
				accepted = requested;
				for (uint32_t j = 0; j < accepted; j++)
					indices[j] = j;
			}
			em = &ctx.ctx_layout.el_mirrors[mirror];
			cleanup_ret =
				ec_chunk_auth(&ctx, em, &auth, &rollback_creds);
			if (!cleanup_ret)
				cleanup_ret = ds_chunk_rollback_accepted(
					ctx.ctx_ds_sess[mirror], em->em_fh,
					em->em_fh_len, base_block, requested,
					ctx.ctx_cohort_id, em->em_client_id,
					owner_id, indices, accepted,
					&em->em_data_stateid, rollback_creds);
			if (cleanup_ret) {
				ec_log("ec_write_stripe: stripe %llu mirror %d "
				       "rollback failed: %d\n",
				       (unsigned long long)stripe_no, mirror,
				       cleanup_ret);
				cleanup_error = -EIO;
			}
		}
		if (cleanup_error)
			ret = cleanup_error;
	}
	free(write_observation);
	if (enc_data) {
		for (int i = 0; i < k; i++)
			free(enc_data[i]);
		free(enc_data);
	}
	if (parity_shards) {
		for (int i = 0; i < m; i++)
			free(parity_shards[i]);
		free(parity_shards);
	}
	free(data_shards);
	if (!shared_ctx)
		ec_disconnect_all(&ctx);
out_layout:
	if (!shared_ctx) {
		int return_ret = mds_layout_return(ms, &ctx.ctx_file, creds,
						   &ctx.ctx_layout);

		if (!ret && return_ret)
			ret = return_ret;
		ec_layout_free(&ctx.ctx_layout);
	}
out_encoding:
	if (!shared_ctx)
		ec_encoding_destroy(ctx.ctx_encoding);
	if (shared_ctx)
		*shared_ctx = ctx; /* propagate any mid-flight changes
				    * (e.g., ec_layout_refresh) */
	return ret;
}

int ec_read_stripe_with_file(struct mds_session *ms, struct mds_file *mf,
			     uint64_t stripe_no, uint8_t *stripe_bytes,
			     size_t stripe_len, int k, int m,
			     enum ec_encoding_type encoding_type,
			     layouttype4 layout_type, size_t shard_size,
			     const struct authunix_parms *creds,
			     struct ps_listener_state *pls, void *ctx_in_out)
{
	/* See ec_write_stripe_with_file for the shared-ctx contract. */
	struct ec_context *shared_ctx = (struct ec_context *)ctx_in_out;
	struct ec_context ctx;
	uint8_t **shards = NULL;
	bool *present = NULL;
	uint32_t rd_chunk_sz;
	uint64_t base_block = 0;
	size_t ds_stride;
	int total;
	int outer_retry = 0;
	int guarded_data_shards = 0;
	int ret;

	if (shared_ctx)
		ctx = *shared_ctx;

	if (!mf || !stripe_bytes) {
		ec_log("ec_read_stripe: NULL mf / stripe_bytes\n");
		return -EINVAL;
	}

	if (k <= 0 || m < 0 ||
	    (m == 0 && encoding_type != EC_ENCODING_STRIPE &&
	     encoding_type != EC_ENCODING_REPLICATED))
		return -EINVAL;
	const bool is_mirror = encoding_type == EC_ENCODING_REPLICATED;

	if (shard_size == 0 || (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX)
		return -EINVAL;

	if (stripe_len != (is_mirror ? shard_size : (size_t)k * shard_size)) {
		/*
		 * Same defensive contract as ec_write_stripe_with_file: the
		 * caller MUST allocate one shard_size for REPLICATED or
		 * k*shard_size for striped profiles.  A mismatch is an RMW
		 * walker upstream -- the buffer's geometry diverged from
		 * what the caller passed.
		 */
		ec_log("ec_read_stripe: stripe_len %zu != logical %zu\n",
		       stripe_len,
		       is_mirror ? shard_size : (size_t)k * shard_size);
		return -EINVAL;
	}

	if (!shared_ctx) {
		memset(&ctx, 0, sizeof(ctx));
		ctx.ctx_ms = ms;
		ctx.ctx_k = k;
		ctx.ctx_m = m;
		ctx.ctx_pls = pls;
		ctx.ctx_file = *mf; /* shallow copy; caller owns mf */
		ctx.ctx_replicated_read = is_mirror;

		ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
		if (!ctx.ctx_encoding)
			return -ENOMEM;
		if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
			ret = -EINVAL;
			goto out_encoding;
		}

		ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_READ,
				     layout_type, creds, &ctx.ctx_layout);
		if (ret) {
			ec_log("ec_read_stripe: LAYOUTGET failed: %d\n", ret);
			goto out_encoding;
		}

		ret = ec_layout_validate_request(&ctx.ctx_layout, k, m,
						 encoding_type);
		if (ret) {
			ec_log("ec_read_stripe: layout encoding/geometry mismatch\n");
			goto out_layout;
		}

		ret = ec_resolve_mirrors(&ctx);
		if (ret) {
			ec_log("ec_read_stripe: resolve_mirrors failed: %d\n",
			       ret);
			goto out_layout;
		}
	}

	rd_chunk_sz = ctx.ctx_layout.el_chunk_size;
	if (rd_chunk_sz == 0)
		rd_chunk_sz = (uint32_t)shard_size;

	total = k + m;
	shards = calloc(total, sizeof(uint8_t *));
	present = calloc(total, sizeof(bool));
	if (!shards || !present) {
		ret = -ENOMEM;
		goto out_shards;
	}

	for (int i = 0; i < total; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		/*
		 * v2 CHUNK reads return whole blocks; round up to a chunk
		 * boundary like ec_read_encoding_with_file does.
		 */
		if (ctx.ctx_ds_sess) {
			uint32_t nblk;

			ret = ec_checked_chunk_read_size(sz, rd_chunk_sz, &sz,
							 &nblk);
			if (ret)
				goto out_shards;
		}

		shards[i] = calloc(1, sz);
		if (!shards[i]) {
			ret = -ENOMEM;
			goto out_shards;
		}
	}

	/* DS offset stride matches the write side. */
	ds_stride = shard_size;
	for (int i = 0; i < total; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		if (sz > ds_stride)
			ds_stride = sz;
	}
	if (ctx.ctx_ds_sess) {
		ret = ec_checked_read_block_offset(stripe_no, ds_stride,
						   rd_chunk_sz, &base_block);
		if (ret)
			goto out_shards;
	}

retry_stripe_read:
	{
		bool stale_seen = false;
		guarded_data_shards = 0;

		for (int i = 0; i < total; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			uint32_t nread = 0;
			uint32_t rsz = (uint32_t)shard_write_size(
				ctx.ctx_encoding, i, shard_size);
			uint32_t err_opnum = OP_READ;

			if (ctx.ctx_ds_sess) {
				uint32_t nblk = rsz / rd_chunk_sz +
						(rsz % rd_chunk_sz != 0);
				/*
			 * Capture the first block's chunk_owner4 per shard
			 * when we have a shared ctx and the geometry fits.
			 * That captured version becomes the cwa_guard the
			 * matching ec_write_stripe_with_file presents on
			 * the corresponding data-shard CHUNK_WRITE. A multi-block
			 * shard cannot be guarded by this one-guard-per-shard context.
			 */
				chunk_owner4 owner_capture = { 0 };
				chunk_guard4 guard_capture = { 0 };
				chunk_owner4 *capture_arg = NULL;

				if (shared_ctx && nblk == 1 &&
				    i < EC_CTX_MAX_MIRRORS && i < k)
					capture_arg = &owner_capture;

				err_opnum = OP_CHUNK_READ;
				ret = ec_chunk_read(
					&ctx, i, base_block, nblk, shards[i],
					rd_chunk_sz, rsz, &nread, capture_arg,
					capture_arg ? &guard_capture : NULL);
				present[i] = (ret == 0 && nread == nblk);
				if (ret == FFV2_ERR_PAYLOAD_LOST)
					goto out_shards;

				if (capture_arg && present[i]) {
					ctx.ctx_read_owners[i] = owner_capture;
					ctx.ctx_read_guards[i] = guard_capture;
					guarded_data_shards++;
				}
			} else {
				ret = ds_read(&ctx.ctx_conns[i], em->em_fh,
					      em->em_fh_len,
					      stripe_no * ds_stride, shards[i],
					      rsz, &nread);
				present[i] = (ret == 0 && nread == rsz);
			}
			if (ret == -ESTALE)
				stale_seen = true;
			if (!present[i])
				ec_report_ds_error(&ctx, i, err_opnum);
		}

		if (is_mirror &&
		    ctx.ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2) {
			ret = ec_replicated_read_consistent(shards, present,
							    total, shard_size);
			if (ret)
				goto out_shards;
		}
		ret = ctx.ctx_encoding->ec_decode(ctx.ctx_encoding, shards,
						  present, shard_size);
		if (ret && stale_seen && outer_retry < EC_OUTER_RETRY_MAX) {
			outer_retry++;
			ec_log("ec_read_stripe: stripe %llu decode failed "
			       "with stale shards, outer retry %d/%d "
			       "(re-LAYOUTGET)\n",
			       (unsigned long long)stripe_no, outer_retry,
			       EC_OUTER_RETRY_MAX);
			ret = ec_layout_refresh(&ctx, ms, layout_type,
						LAYOUTIOMODE4_READ, creds,
						outer_retry);
			if (ret == 0)
				goto retry_stripe_read;
			ec_log("ec_read_stripe: stripe %llu refresh failed: "
			       "%d\n",
			       (unsigned long long)stripe_no, ret);
			ret = -ESTALE;
			goto out_shards;
		}
		if (ret) {
			ec_log("ec_read_stripe: stripe %llu decode failed: %d\n",
			       (unsigned long long)stripe_no, ret);
			goto out_shards;
		}
	}

	/* A replicated logical stripe collapses to one source block. */
	for (int i = 0; i < (is_mirror ? 1 : k); i++)
		memcpy(stripe_bytes + (size_t)i * shard_size, shards[i],
		       shard_size);

	/*
	 * Read completed cleanly -- flag the captured ctx_read_owners as
	 * valid so the matching ec_write_stripe_with_file (shared-ctx
	 * path) can present each shard's read-time version as a CAS
	 * guard on the corresponding CHUNK_WRITE.  Only meaningful for
	 * the shared-ctx caller (ec_write_encoding_range RMW prefix read).
	 */
	if (shared_ctx) {
		ctx.ctx_read_owners_valid = ctx.ctx_ds_sess &&
					    k <= EC_CTX_MAX_MIRRORS &&
					    guarded_data_shards == k;
		if (is_mirror && ctx.ctx_ds_sess) {
			if (k > EC_CTX_MAX_MIRRORS)
				ctx.ctx_read_owners_valid = false;
			for (int i = 0; i < k; i++)
				if (!present[i])
					ctx.ctx_read_owners_valid = false;
			/* The read path already refused divergent successful
			 * replicas.  Keep the RMW guard-ready flag closed unless
			 * every copy also supplied its own read-time guard. */
			if (ctx.ctx_read_owners_valid)
				for (int i = 1; i < k; i++)
					if (memcmp(shards[0], shards[i],
						   shard_size) != 0)
						ctx.ctx_read_owners_valid =
							false;
		}
	}

out_shards:
	if (shards) {
		for (int i = 0; i < total; i++)
			free(shards[i]);
		free(shards);
	}
	free(present);
	if (!shared_ctx)
		ec_disconnect_all(&ctx);
out_layout:
	if (!shared_ctx) {
		mds_layout_return(ms, &ctx.ctx_file, creds, &ctx.ctx_layout);
		ec_layout_free(&ctx.ctx_layout);
	}
out_encoding:
	if (!shared_ctx)
		ec_encoding_destroy(ctx.ctx_encoding);
	if (shared_ctx)
		*shared_ctx = ctx; /* propagate any ec_layout_refresh */
	return ret;
}

int ec_write_encoding(struct mds_session *ms, const char *path,
		      const uint8_t *data, size_t data_len, int k, int m,
		      enum ec_encoding_type encoding_type,
		      layouttype4 layout_type, size_t shard_size)
{
	struct mds_file mf;
	int ret;

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret) {
		ec_log("ec_write: OPEN failed: %d\n", ret);
		return ret;
	}

	/*
	 * Back-compat wrapper for ec_demo / direct callers: no per-call
	 * cred override, the session's default auth is used.  PS callers
	 * go through ec_write_encoding_with_file directly so they can pass
	 * the end client's creds.  Mirror of ec_read_encoding at the bottom
	 * of this file.
	 */
	ret = ec_write_encoding_with_file(ms, &mf, data, data_len, k, m,
					  encoding_type, layout_type,
					  shard_size, NULL, NULL);

	mds_file_close(ms, &mf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Read                                                                */
/* ------------------------------------------------------------------ */

int ec_read_encoding_with_file(struct mds_session *ms, struct mds_file *mf,
			       uint8_t *buf, size_t buf_len, size_t *out_len,
			       int k, int m,
			       enum ec_encoding_type encoding_type,
			       layouttype4 layout_type, uint64_t skip_ds_mask,
			       size_t shard_size,
			       const struct authunix_parms *creds,
			       struct ps_listener_state *pls)
{
	struct ec_context ctx;
	size_t stripe_data, nstripes;
	int ret;
	/* Count only bits in the valid range [0, k+m). */
	uint64_t valid_mask;
	int nskip;

	if (k < 1 || m < 0 || m >= 255 || k > 255 - m)
		return -EINVAL;
	valid_mask = (k + m < 64) ? (1ULL << (k + m)) - 1 : ~0ULL;
	nskip = __builtin_popcountll(skip_ds_mask & valid_mask);

	if (!mf) {
		ec_log("ec_read_with_file: NULL mds_file\n");
		return -EINVAL;
	}

	/*
	 * Loss tolerance is encoding-shaped:
	 *   - MIRROR replicates data[0] across all k mirrors; any single
	 *     surviving shard reconstructs.  Tolerate up to k-1 losses.
	 *   - Every other encoding is erasure-coded (RS / Mojette / STRIPE)
	 *     and follows the usual "tolerate at most m losses" rule.
	 * Using one rule for both shapes (the old `nskip > m` gate)
	 * rejected legitimate degraded reads on MIRROR layouts where
	 * m == 0 by construction.
	 */
	int max_loss = (encoding_type == EC_ENCODING_REPLICATED) ? (k - 1) : m;

	if (nskip > max_loss) {
		ec_log("ec_read: skip_ds_mask has %d bits set, "
		       "need <= %d for encoding=%d (k=%d, m=%d)\n",
		       nskip, max_loss, (int)encoding_type, k, m);
		return -EINVAL;
	}

	ec_log("ec_read: encoding=%d k=%d m=%d shard_size=%zu skip_mask=0x%llx nskip=%d\n",
	       (int)encoding_type, k, m, shard_size,
	       (unsigned long long)skip_ds_mask, nskip);

	if (shard_size == 0 || (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX)
		return -EINVAL;

	/*
	 * MIRROR semantics: every replica holds the same chunk
	 * payload at the same file offset.  The pipeline reads from
	 * every present replica and the mirror_decode picks any one
	 * to populate the missing slots; the output-copy step
	 * downstream collapses the N identical shards to a single
	 * stripe-sized run in `buf`.
	 */
	const bool is_mirror = (encoding_type == EC_ENCODING_REPLICATED);

	memset(&ctx, 0, sizeof(ctx));
	ctx.ctx_ms = ms;
	ctx.ctx_k = k;
	ctx.ctx_m = m;
	ctx.ctx_pls = pls;
	ctx.ctx_file = *mf; /* caller owns the underlying mf; we shallow-copy */
	ctx.ctx_replicated_read = is_mirror;

	ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
	if (!ctx.ctx_encoding)
		return -ENOMEM;
	if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
		ret = -EINVAL;
		goto out_encoding;
	}
	stripe_data = is_mirror ? shard_size : (size_t)k * shard_size;
	ret = ec_stripe_round_up(buf_len, stripe_data, &nstripes, NULL);
	if (ret)
		goto out_encoding;

	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_READ, layout_type,
			     creds, &ctx.ctx_layout);
	if (ret)
		goto out_encoding;

	ret = ec_layout_validate_request(&ctx.ctx_layout, k, m, encoding_type);
	if (ret) {
		goto out_layout;
	}

	ret = ec_resolve_mirrors(&ctx);
	if (ret)
		goto out_layout;

	/*
	 * We don't know the original data length, so we read as many
	 * stripes as fit in buf_len (rounded up).  For MIRROR each
	 * stripe is one chunk worth of bytes; for striping encodings
	 * each stripe is k * shard_size bytes split across k shards.
	 */
	uint32_t rd_chunk_sz = ctx.ctx_layout.el_chunk_size;

	if (rd_chunk_sz == 0)
		rd_chunk_sz = (uint32_t)shard_size;

	int total = k + m;
	size_t ds_stride = shard_size;
	size_t total_read = 0;

	for (int i = 0; i < total; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		if (sz > ds_stride)
			ds_stride = sz;
	}
	if (ctx.ctx_ds_sess && nstripes > 0) {
		uint64_t last_block;

		ret = ec_checked_read_block_offset(nstripes - 1, ds_stride,
						   rd_chunk_sz, &last_block);
		if (ret)
			goto out_conns;
	}

	/* Allocate shard buffers. */
	uint8_t **shards = calloc(total, sizeof(uint8_t *));
	bool *present = calloc(total, sizeof(bool));

	if (!shards || !present) {
		free(shards);
		free(present);
		ret = -ENOMEM;
		goto out_conns;
	}

	for (int i = 0; i < total; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		/*
		 * For v2 CHUNK reads, the server returns whole blocks,
		 * so the buffer must be rounded up to a chunk boundary.
		 */
		if (ctx.ctx_ds_sess) {
			uint32_t nblk;

			ret = ec_checked_chunk_read_size(sz, rd_chunk_sz, &sz,
							 &nblk);
			if (ret)
				goto out_free_shards;
		}

		shards[i] = calloc(1, sz);
		if (!shards[i]) {
			ret = -ENOMEM;
			goto out_free_shards;
		}
	}

	for (size_t s = 0; s < nstripes && total_read < buf_len; s++) {
		int outer_retry = 0;
		bool stale_seen;
		uint64_t stripe_block_offset = 0;

		if (ctx.ctx_ds_sess) {
			ret = ec_checked_read_block_offset(
				s, ds_stride, rd_chunk_sz,
				&stripe_block_offset);
			if (ret)
				break;
		}

retry_stripe_read:
		stale_seen = false;
		/* Read all k+m shards (tolerate failures up to m). */
		for (int i = 0; i < total; i++) {
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			uint32_t nread = 0;
			uint32_t rsz = (uint32_t)shard_write_size(
				ctx.ctx_encoding, i, shard_size);

			if (ec_shard_mask_has(skip_ds_mask, i)) {
				present[i] = false;
				continue;
			}

			uint32_t err_opnum = OP_READ;

			if (ctx.ctx_ds_sess) {
				uint32_t nblk = rsz / rd_chunk_sz +
						(rsz % rd_chunk_sz != 0);

				err_opnum = OP_CHUNK_READ;
				/* ec_read_encoding_with_file is the whole-file
				 * read path; no RMW prefix, so no need to
				 * capture chunk_owner4 for a guard. */
				ret = ec_chunk_read(&ctx, i,
						    stripe_block_offset, nblk,
						    shards[i], rd_chunk_sz, rsz,
						    &nread, NULL, NULL);
				present[i] = (ret == 0 && nread == nblk);
				ec_log("ec_read: stripe %zu shard[%d] CHUNK_READ rsz=%u nblk=%u rd_chunk_sz=%u ret=%d nread=%u present=%d\n",
				       s, i, rsz, nblk, rd_chunk_sz, ret, nread,
				       (int)present[i]);
				if (ret == FFV2_ERR_PAYLOAD_LOST)
					break;
			} else {
				ret = ds_read(&ctx.ctx_conns[i], em->em_fh,
					      em->em_fh_len, s * ds_stride,
					      shards[i], rsz, &nread);
				present[i] = (ret == 0 && nread == rsz);
				ec_log("ec_read: stripe %zu shard[%d] ds_read rsz=%u ret=%d nread=%u present=%d\n",
				       s, i, rsz, ret, nread, (int)present[i]);
			}
			if (ret == -ESTALE)
				stale_seen = true;
			if (!present[i])
				ec_report_ds_error(&ctx, i, err_opnum);
		}
		if (ret == FFV2_ERR_PAYLOAD_LOST)
			break;

		/* A readable FFv2 copy cannot silently win over another one. */
		if (is_mirror &&
		    ctx.ctx_layout.el_layout_type == LAYOUT4_FLEX_FILES_V2) {
			ret = ec_replicated_read_consistent(shards, present,
							    total, shard_size);
			if (ret)
				break;
		}
		/* RS-decode to reconstruct any missing shards. */
		ret = ctx.ctx_encoding->ec_decode(ctx.ctx_encoding, shards,
						  present, shard_size);
		ec_log("ec_read: stripe %zu ec_decode ret=%d\n", s, ret);
		if (ret && stale_seen && outer_retry < EC_OUTER_RETRY_MAX) {
			outer_retry++;
			ec_log("ec_read: stripe %zu decode failed with stale "
			       "shards, outer retry %d/%d (re-LAYOUTGET)\n",
			       s, outer_retry, EC_OUTER_RETRY_MAX);
			ret = ec_layout_refresh(&ctx, ms, layout_type,
						LAYOUTIOMODE4_READ, creds,
						outer_retry);
			if (ret == 0)
				goto retry_stripe_read;
			ec_log("ec_read: stripe %zu refresh failed: %d, "
			       "giving up\n",
			       s, ret);
			ret = -ESTALE;
			break;
		}
		if (ret)
			break;

		if (is_mirror) {
			/*
			 * Every replica's shard now holds the same
			 * stripe bytes (post-decode).  Emit one stripe
			 * worth (shard_size) to the output and move on.
			 */
			size_t copy = shard_size;

			if (total_read + copy > buf_len)
				copy = buf_len - total_read;
			memcpy(buf + total_read, shards[0], copy);
			total_read += copy;
		} else {
			/* Copy data shards (0..k-1) to output buffer. */
			for (int i = 0; i < k && total_read < buf_len; i++) {
				size_t copy = shard_size;

				if (total_read + copy > buf_len)
					copy = buf_len - total_read;
				memcpy(buf + total_read, shards[i], copy);
				total_read += copy;
			}
		}
	}

out_free_shards:
	for (int i = 0; i < total; i++)
		free(shards[i]);
	free(shards);
	free(present);

	if (ret == 0 && out_len)
		*out_len = total_read;

out_conns:
	ec_disconnect_all(&ctx);
out_layout:
	{
		int return_ret = mds_layout_return(ms, &ctx.ctx_file, creds,
						   &ctx.ctx_layout);

		if (!ret && return_ret) {
			ret = return_ret;
			if (out_len)
				*out_len = 0;
		}
	}
	ec_layout_free(&ctx.ctx_layout);
out_encoding:
	ec_encoding_destroy(ctx.ctx_encoding);
	return ret;
}

int ec_read_encoding(struct mds_session *ms, const char *path, uint8_t *buf,
		     size_t buf_len, size_t *out_len, int k, int m,
		     enum ec_encoding_type encoding_type,
		     layouttype4 layout_type, uint64_t skip_ds_mask,
		     size_t shard_size)
{
	struct mds_file mf;
	int ret;

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret)
		return ret;

	/*
	 * Back-compat wrapper for ec_demo / direct callers: no per-call
	 * cred override, the session's default auth is used.  PS callers
	 * go through ec_read_encoding_with_file directly so they can pass
	 * the end client's creds.
	 */
	ret = ec_read_encoding_with_file(ms, &mf, buf, buf_len, out_len, k, m,
					 encoding_type, layout_type,
					 skip_ds_mask, shard_size, NULL, NULL);

	mds_file_close(ms, &mf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Partial-range I/O with chunk-collision protection                   */
/* ------------------------------------------------------------------ */

/*
 * Helper: compute the overlap of stripe `s` (covering
 * [s*stripe_data, (s+1)*stripe_data) in the file) with the
 * requested range [offset, offset+length).  Outputs are byte
 * positions within the stripe and within the caller's data
 * buffer; *sub_len is the count of bytes the caller cares about
 * in stripe `s`.  Always non-zero for any stripe in
 * [first_stripe, last_stripe].
 */
void ec_range_stripe_overlap(uint64_t s, size_t stripe_data, uint64_t offset,
			     size_t length, size_t *sub_off_in_stripe,
			     size_t *sub_off_in_data, size_t *sub_len)
{
	uint64_t stripe_base = s * (uint64_t)stripe_data;
	/* The mathematical stripe end may lie one past UINT64_MAX. */
	uint64_t stripe_end = stripe_base > UINT64_MAX - (uint64_t)stripe_data ?
				      UINT64_MAX :
				      stripe_base + (uint64_t)stripe_data;
	uint64_t range_end = offset + (uint64_t)length;
	uint64_t sub_start = stripe_base > offset ? stripe_base : offset;
	uint64_t sub_endx = stripe_end < range_end ? stripe_end : range_end;

	*sub_off_in_stripe = (size_t)(sub_start - stripe_base);
	*sub_off_in_data = (size_t)(sub_start - offset);
	*sub_len = (size_t)(sub_endx - sub_start);
}

int ec_write_encoding_range(struct mds_session *ms, const char *path,
			    const uint8_t *data, size_t length, uint64_t offset,
			    int k, int m, enum ec_encoding_type encoding_type,
			    layouttype4 layout_type, size_t shard_size)
{
	struct mds_file mf;
	struct ec_context ctx;
	uint8_t *scratch = NULL;
	size_t stripe_data;
	uint64_t end;
	uint64_t first_stripe;
	uint64_t last_stripe;
	bool ctx_built = false;
	int ret;

	if (length == 0)
		return 0;
	if (k < 1 || m < 0 || shard_size == 0 ||
	    (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX)
		return -EINVAL;

	bool is_mirror = encoding_type == EC_ENCODING_REPLICATED;
	stripe_data = is_mirror ? shard_size : (size_t)k * shard_size;
	if (!is_mirror && stripe_data / shard_size != (size_t)k)
		return -EINVAL; /* size_t overflow */
	if (length > UINT64_MAX - offset)
		return -EINVAL;
	end = offset + (uint64_t)length;

	first_stripe = offset / (uint64_t)stripe_data;
	last_stripe = (end - 1) / (uint64_t)stripe_data;

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret) {
		ec_log("ec_write_range: OPEN failed: %d\n", ret);
		return ret;
	}

	scratch = malloc(stripe_data);
	if (!scratch) {
		ret = -ENOMEM;
		goto out_close;
	}

	/*
	 * Build a single shared context
	 * (encoding + RW layout + ec_resolve_mirrors) ONCE at the top and
	 * thread it through every per-stripe call.  Without this, each
	 * ec_read_stripe_with_file / ec_write_stripe_with_file call
	 * built its own ctx and called ec_disconnect_all on the way out
	 * -- otherwise each stripe could tear down the DS sessions before
	 * the next stripe and invalidate the compound sequence.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.ctx_ms = ms;
	ctx.ctx_k = k;
	ctx.ctx_m = m;
	ctx.ctx_cohort_id = ec_alloc_cohort_id();
	ctx.ctx_file = mf;

	ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
	if (!ctx.ctx_encoding) {
		ret = -ENOMEM;
		goto out_free;
	}
	if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
		ret = -EINVAL;
		goto out_encoding;
	}

	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_RW, layout_type,
			     NULL, &ctx.ctx_layout);
	if (ret) {
		ec_log("ec_write_range: LAYOUTGET failed: %d\n", ret);
		goto out_encoding;
	}

	ret = ec_layout_validate_request(&ctx.ctx_layout, k, m, encoding_type);
	if (ret) {
		ec_log("ec_write_range: layout encoding/geometry mismatch\n");
		goto out_layout;
	}

	ret = ec_resolve_mirrors(&ctx);
	if (ret) {
		ec_log("ec_write_range: resolve_mirrors failed: %d\n", ret);
		goto out_layout;
	}
	ctx_built = true;
	if (ctx.ctx_ds_sess) {
		size_t ds_stride = shard_size;
		uint32_t chunk_sz = ctx.ctx_layout.el_chunk_size;
		uint32_t blocks_per_stripe, owner_id;
		uint64_t base_block;

		if (!chunk_sz)
			chunk_sz = (uint32_t)shard_size;
		for (int i = 0; i < k + m; i++) {
			size_t sz = shard_write_size(ctx.ctx_encoding, i,
						     shard_size);

			if (sz > ds_stride)
				ds_stride = sz;
		}
		ret = ec_checked_block_base(last_stripe, ds_stride, chunk_sz,
					    &blocks_per_stripe, &base_block,
					    &owner_id);
		if (ret)
			goto out_disconnect;
	}

	/*
	 * Per-stripe RMW with CAS-guard retry.
	 * EC_RMW_RETRY_MAX bounds the retry budget; backoff is
	 * 50ms * 2^attempt with per-attempt jitter (0..63ms) so that
	 * two simultaneously-rejected writers don't sync up on the same
	 * wake-up boundary and re-collide.  -EAGAIN bubbles up from
	 * ec_write_stripe_with_file when the server returns NFS4ERR_
	 * DELAY because the cwa_guard CAS-check failed -- meaning a
	 * concurrent writer modified the block between this writer's
	 * RMW prefix read and CHUNK_WRITE.  Re-do the read so we pick
	 * up the concurrent writer's bytes, re-encode against the new
	 * state, and re-issue the write with a fresh guard.
	 *
	 * Budget sized so the subchunk smoke (two writers on the same
	 * 4 KiB block) converges deterministically across runs.
	 * EC_RMW_RETRY_MAX=5 was occasionally short under 2-way
	 * contention -- one writer exhausted its budget while the
	 * other was still racing on the SAME stripe.  After
	 * EC_RMW_RETRY_MAX failures, surface -EAGAIN to the caller so
	 * the harness sees a loud "could not converge under contention"
	 * signal rather than silent corruption.
	 */
#define EC_RMW_RETRY_MAX 10

	for (uint64_t s = first_stripe; s <= last_stripe; s++) {
		size_t sub_off_stripe;
		size_t sub_off_data;
		size_t sub_len;
		const uint8_t *write_payload;
		int rmw_attempt = 0;

		ec_range_stripe_overlap(s, stripe_data, offset, length,
					&sub_off_stripe, &sub_off_data,
					&sub_len);

rmw_retry:
		if (sub_off_stripe == 0 && sub_len == stripe_data) {
			/* Fully-dirty stripe; no RMW prefix read. */
			write_payload = data + sub_off_data;
		} else {
			/*
			 * Partial stripe -- read the existing stripe,
			 * overwrite the dirty range in place, write the
			 * merged result.  Sparse RMW (file shorter than
	 * the stripe end) is currently unsupported by
			 * ec_read_stripe_with_file's contract -- the
			 * harness pre-fills the file with a full-file
			 * write before any range writers start.
			 *
			 * The shared ctx captures each shard's chunk_owner4
			 * here; the matching ec_write_stripe_with_file
			 * below presents each as a cwa_guard so the server
			 * CAS-checks before stomping any concurrent
			 * writer's bytes.
			 */
			ctx.ctx_read_owners_valid = false;
			ret = ec_read_stripe_with_file(ms, &mf, s, scratch,
						       stripe_data, k, m,
						       encoding_type,
						       layout_type, shard_size,
						       NULL, NULL, &ctx);
			if (ret) {
				ec_log("ec_write_range: RMW read stripe "
				       "%llu failed: %d\n",
				       (unsigned long long)s, ret);
				goto out_disconnect;
			}
			if (ctx.ctx_ds_sess && !ctx.ctx_read_owners_valid) {
				ret = -EIO;
				goto out_disconnect;
			}
			memcpy(scratch + sub_off_stripe, data + sub_off_data,
			       sub_len);
			write_payload = scratch;
		}

		ret = ec_write_stripe_with_file(ms, &mf, s, write_payload,
						stripe_data, k, m,
						encoding_type, layout_type,
						shard_size, NULL, NULL, NULL,
						NULL, &ctx);
		/* Clear the guard flag whether we succeeded or not -- the
		 * write consumed (or attempted to consume) the captured
		 * versions.  A retry below will re-capture via a fresh
		 * read. */
		ctx.ctx_read_owners_valid = false;

		if (ret == -EAGAIN && rmw_attempt < EC_RMW_RETRY_MAX) {
			/* Exponential backoff 50ms * 2^attempt capped at
			 * 500ms, plus per-attempt jitter (0..63 ms) so
			 * concurrent writers don't sync up.  rand() is fine
			 * here -- this is timing-jitter, not crypto.  Single-
			 * threaded ec_demo's rand() state is per-process so
			 * each writer naturally diverges. */
			long base_ms = 50L << rmw_attempt;
			if (base_ms > 500)
				base_ms = 500;
			long jitter_ms = rand() & 0x3f;
			long sleep_ms = base_ms + jitter_ms;
			struct timespec delay = { 0, sleep_ms * 1000000L };

			rmw_attempt++;
			ec_log("ec_write_range: stripe %llu CAS-miss, "
			       "RMW retry %d/%d (sleep %ldms)\n",
			       (unsigned long long)s, rmw_attempt,
			       EC_RMW_RETRY_MAX, sleep_ms);
#ifdef __APPLE__
			nanosleep(&delay, NULL);
#else
			clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL);
#endif
			goto rmw_retry;
		}

		if (ret) {
			ec_log("ec_write_range: write stripe %llu failed: "
			       "%d\n",
			       (unsigned long long)s, ret);
			goto out_disconnect;
		}
	}

out_disconnect:
	if (ctx_built)
		ec_disconnect_all(&ctx);
out_layout:
	mds_layout_return(ms, &ctx.ctx_file, NULL, &ctx.ctx_layout);
	ec_layout_free(&ctx.ctx_layout);
out_encoding:
	ec_encoding_destroy(ctx.ctx_encoding);
out_free:
	free(scratch);
out_close:
	mds_file_close(ms, &mf);
	return ret;
}

/* Context-owning wrapper below and the synthetic EC fixture share this
 * transaction core. The caller owns the prepared context and scratch. */
int ec_rmw_stripe_with_context(
	struct ec_context *ctx, struct mds_session *ms, struct mds_file *mf,
	uint64_t stripe_no, uint8_t *scratch, size_t stripe_len, int k, int m,
	enum ec_encoding_type encoding_type, layouttype4 layout_type,
	size_t shard_size, const struct authunix_parms *creds,
	struct ps_listener_state *pls, ec_stripe_overlay_fn overlay,
	void *overlay_arg, uint8_t mds_verf_out[8], bool *mds_verf_set_out,
	unsigned int *read_attempts, unsigned int *read_failures,
	bool *write_attempted)
{
	int ret;

	if (mds_verf_set_out)
		*mds_verf_set_out = false;
	if (read_attempts)
		*read_attempts = 0;
	if (read_failures)
		*read_failures = 0;
	if (write_attempted)
		*write_attempted = false;
	if (!ctx || !ctx->ctx_ds_sess || !ms || !mf || !scratch || !overlay)
		return -EINVAL;

	for (int attempt = 0; attempt <= EC_RMW_RETRY_MAX; attempt++) {
		uint8_t attempt_verf[8];
		bool attempt_verf_set = false;

		ctx->ctx_read_owners_valid = false;
		if (read_attempts)
			(*read_attempts)++;
		ret = ec_read_stripe_with_file(ms, mf, stripe_no, scratch,
					       stripe_len, k, m, encoding_type,
					       layout_type, shard_size, creds,
					       pls, ctx);
		if (ret) {
			if (read_failures)
				(*read_failures)++;
			break;
		}
		if (!ctx->ctx_read_owners_valid) {
			ret = -EIO;
			break;
		}
		ret = overlay(scratch, stripe_len, overlay_arg);
		if (ret) {
			ctx->ctx_read_owners_valid = false;
			break;
		}
		if (write_attempted)
			*write_attempted = true;
		ret = ec_write_stripe_with_file(ms, mf, stripe_no, scratch,
						stripe_len, k, m, encoding_type,
						layout_type, shard_size, creds,
						attempt_verf, &attempt_verf_set,
						pls, ctx);
		ctx->ctx_read_owners_valid = false;
		if (!ret) {
			if (attempt_verf_set && mds_verf_out &&
			    mds_verf_set_out) {
				memcpy(mds_verf_out, attempt_verf, 8);
				*mds_verf_set_out = true;
			}
			break;
		}
		if (ret != -EAGAIN || attempt == EC_RMW_RETRY_MAX)
			break;
		/* -EAGAIN reaches here only before any accepted shard. A fresh
		 * read obtains new guards and an overlay against the new bytes. */
		struct timespec delay = { 0, 50000000L };

		nanosleep(&delay, NULL);
	}
	return ret;
}

int ec_rmw_stripe_with_file(struct mds_session *ms, struct mds_file *mf,
			    uint64_t stripe_no, size_t stripe_len, int k, int m,
			    enum ec_encoding_type encoding_type,
			    layouttype4 layout_type, size_t shard_size,
			    const struct authunix_parms *creds,
			    struct ps_listener_state *pls,
			    ec_stripe_overlay_fn overlay, void *overlay_arg,
			    uint8_t mds_verf_out[8], bool *mds_verf_set_out,
			    unsigned int *read_attempts,
			    unsigned int *read_failures, bool *write_attempted)
{
	struct ec_context ctx = { 0 };
	uint8_t *scratch;
	bool ctx_built = false;
	int ret;

	if (mds_verf_set_out)
		*mds_verf_set_out = false;
	if (read_attempts)
		*read_attempts = 0;
	if (read_failures)
		*read_failures = 0;
	if (write_attempted)
		*write_attempted = false;
	if (!ms || !mf || !overlay || layout_type != LAYOUT4_FLEX_FILES_V2 ||
	    k <= 0 || m < 0 || !shard_size || shard_size % sizeof(uint64_t) ||
	    shard_size > EC_SHARD_SIZE_MAX ||
	    (size_t)k > SIZE_MAX / shard_size ||
	    stripe_len != (size_t)k * shard_size)
		return -EINVAL;

	scratch = malloc(stripe_len);
	if (!scratch)
		return -ENOMEM;
	ctx.ctx_ms = ms;
	ctx.ctx_file = *mf;
	ctx.ctx_k = k;
	ctx.ctx_m = m;
	ctx.ctx_pls = pls;
	ctx.ctx_cohort_id = ec_alloc_cohort_id();
	ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
	if (!ctx.ctx_encoding) {
		ret = -ENOMEM;
		goto out_scratch;
	}
	if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
		ret = -EINVAL;
		goto out_encoding;
	}
	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_RW, layout_type,
			     creds, &ctx.ctx_layout);
	if (ret)
		goto out_encoding;
	ret = ec_layout_validate_request(&ctx.ctx_layout, k, m, encoding_type);
	if (ret)
		goto out_layout;
	ret = ec_resolve_mirrors(&ctx);
	if (ret)
		goto out_layout;
	ctx_built = true;
	if (!ctx.ctx_ds_sess) {
		ret = -EIO;
		goto out_disconnect;
	}

	{
		size_t ds_stride = shard_size;
		uint32_t chunk_sz = ctx.ctx_layout.el_chunk_size;
		uint32_t blocks_per_stripe, owner_id;
		uint64_t base_block;

		if (!chunk_sz)
			chunk_sz = (uint32_t)shard_size;
		for (int i = 0; i < k + m; i++) {
			size_t sz = shard_write_size(ctx.ctx_encoding, i,
						     shard_size);
			if (sz > ds_stride)
				ds_stride = sz;
		}
		ret = ec_checked_block_base(stripe_no, ds_stride, chunk_sz,
					    &blocks_per_stripe, &base_block,
					    &owner_id);
		if (ret)
			goto out_disconnect;
	}

	ret = ec_rmw_stripe_with_context(&ctx, ms, mf, stripe_no, scratch,
					 stripe_len, k, m, encoding_type,
					 layout_type, shard_size, creds, pls,
					 overlay, overlay_arg, mds_verf_out,
					 mds_verf_set_out, read_attempts,
					 read_failures, write_attempted);

out_disconnect:
	if (ctx_built)
		ec_disconnect_all(&ctx);
out_layout:
	mds_layout_return(ms, &ctx.ctx_file, creds, &ctx.ctx_layout);
	ec_layout_free(&ctx.ctx_layout);
out_encoding:
	ec_encoding_destroy(ctx.ctx_encoding);
out_scratch:
	free(scratch);
	return ret;
}

int ec_read_encoding_range(struct mds_session *ms, const char *path,
			   uint8_t *buf, size_t length, uint64_t offset, int k,
			   int m, enum ec_encoding_type encoding_type,
			   layouttype4 layout_type, size_t shard_size)
{
	struct mds_file mf;
	struct ec_context ctx;
	uint8_t *scratch = NULL;
	size_t stripe_data;
	uint64_t end;
	uint64_t first_stripe;
	uint64_t last_stripe;
	bool ctx_built = false;
	int ret;

	/*
	 * skip_ds_mask is intentionally absent.  This path only
	 * uses healthy reads to assert the post-write state of each
	 * writer's range; degraded-read tolerance is the
	 * full-file ec_read_encoding's concern.
	 * ec_read_stripe_with_file does not expose a per-stripe skip
	 * mask, so adding one here would be misleading.
	 */

	if (length == 0)
		return 0;
	if (k < 1 || m < 0 || shard_size == 0 ||
	    (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX)
		return -EINVAL;

	bool is_mirror = encoding_type == EC_ENCODING_REPLICATED;
	stripe_data = is_mirror ? shard_size : (size_t)k * shard_size;
	if (!is_mirror && stripe_data / shard_size != (size_t)k)
		return -EINVAL;
	if (length > UINT64_MAX - offset)
		return -EINVAL;
	end = offset + (uint64_t)length;

	first_stripe = offset / (uint64_t)stripe_data;
	last_stripe = (end - 1) / (uint64_t)stripe_data;

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret) {
		ec_log("ec_read_range: OPEN failed: %d\n", ret);
		return ret;
	}

	scratch = malloc(stripe_data);
	if (!scratch) {
		ret = -ENOMEM;
		goto out_close;
	}

	/*
	 * Use the same shared-context pattern as ec_write_encoding_range.
	 * Without this,
	 * each ec_read_stripe_with_file call did its own
	 * ec_resolve_mirrors + ec_disconnect_all, sending DESTROY_SESSION
	 * to every DS between stripes.  In overlap mode (4 verify
	 * workers each reading a multi-stripe range) the per-stripe
	 * session churn can invalidate the per-stripe sequence state.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.ctx_ms = ms;
	ctx.ctx_k = k;
	ctx.ctx_m = m;
	ctx.ctx_file = mf;
	ctx.ctx_replicated_read = is_mirror;

	ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
	if (!ctx.ctx_encoding) {
		ret = -ENOMEM;
		goto out_free;
	}
	if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
		ret = -EINVAL;
		goto out_encoding;
	}

	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_READ, layout_type,
			     NULL, &ctx.ctx_layout);
	if (ret) {
		ec_log("ec_read_range: LAYOUTGET failed: %d\n", ret);
		goto out_encoding;
	}

	ret = ec_layout_validate_request(&ctx.ctx_layout, k, m, encoding_type);
	if (ret) {
		ec_log("ec_read_range: layout encoding/geometry mismatch\n");
		goto out_layout;
	}

	ret = ec_resolve_mirrors(&ctx);
	if (ret) {
		ec_log("ec_read_range: resolve_mirrors failed: %d\n", ret);
		goto out_layout;
	}
	ctx_built = true;
	if (ctx.ctx_ds_sess) {
		size_t ds_stride = shard_size;
		uint32_t chunk_sz = ctx.ctx_layout.el_chunk_size;
		uint64_t last_block;

		if (!chunk_sz)
			chunk_sz = (uint32_t)shard_size;
		for (int i = 0; i < k + m; i++) {
			size_t sz = shard_write_size(ctx.ctx_encoding, i,
						     shard_size);

			if (sz > ds_stride)
				ds_stride = sz;
		}
		ret = ec_checked_read_block_offset(last_stripe, ds_stride,
						   chunk_sz, &last_block);
		if (ret)
			goto out_disconnect;
	}

	for (uint64_t s = first_stripe; s <= last_stripe; s++) {
		size_t sub_off_stripe;
		size_t sub_off_data;
		size_t sub_len;

		ec_range_stripe_overlap(s, stripe_data, offset, length,
					&sub_off_stripe, &sub_off_data,
					&sub_len);

		/* Reader path doesn't need per-shard owner capture --
		 * subsequent CHUNK_WRITEs from this caller aren't a
		 * thing.  Clear the flag to be safe so the shared-ctx
		 * pattern doesn't carry stale guards across read-only
		 * loop iterations. */
		ctx.ctx_read_owners_valid = false;

		ret = ec_read_stripe_with_file(ms, &mf, s, scratch, stripe_data,
					       k, m, encoding_type, layout_type,
					       shard_size, NULL, NULL, &ctx);
		if (ret) {
			ec_log("ec_read_range: read stripe %llu failed: "
			       "%d\n",
			       (unsigned long long)s, ret);
			goto out_disconnect;
		}

		memcpy(buf + sub_off_data, scratch + sub_off_stripe, sub_len);
	}

out_disconnect:
	if (ctx_built)
		ec_disconnect_all(&ctx);
out_layout:
	{
		int return_ret = mds_layout_return(ms, &ctx.ctx_file, NULL,
						   &ctx.ctx_layout);

		if (!ret && return_ret)
			ret = return_ret;
	}
	ec_layout_free(&ctx.ctx_layout);
out_encoding:
	ec_encoding_destroy(ctx.ctx_encoding);
out_free:
	free(scratch);
out_close:
	mds_file_close(ms, &mf);
	return ret;
}

/* ------------------------------------------------------------------ */
/* ec_repair_encoding -- wire-level EC repair end-to-end                  */
/* ------------------------------------------------------------------ */

static uint64_t repair_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int ec_repair_encoding(struct mds_session *ms, const char *path, int k, int m,
		       enum ec_encoding_type encoding_type,
		       layouttype4 layout_type, uint64_t shard_loss_mask,
		       size_t shard_size, size_t file_len,
		       struct ec_repair_stats *out_stats)
{
	struct ec_repair_stats stats = { 0 };
	struct ec_context ctx;
	struct mds_file mf;
	size_t stripe_data, nstripes;
	int ret;
	uint64_t valid_mask;
	int nlost;
	uint64_t t_start = repair_now_ns();

	if (k < 1 || m < 1 || m >= 255 || k > 255 - m)
		return -EINVAL;
	valid_mask = (k + m < 64) ? (1ULL << (k + m)) - 1 : ~0ULL;
	nlost = __builtin_popcountll(shard_loss_mask & valid_mask);

	if (nlost == 0 || nlost > m || shard_size == 0 ||
	    (shard_size % sizeof(uint64_t)) != 0 ||
	    shard_size > EC_SHARD_SIZE_MAX || file_len == 0)
		return -EINVAL;
	stripe_data = (size_t)k * shard_size;
	ret = ec_stripe_round_up(file_len, stripe_data, &nstripes, NULL);
	if (ret)
		return ret;

	ret = mds_file_open(ms, path, &mf, NULL);
	if (ret)
		return ret;

	memset(&ctx, 0, sizeof(ctx));
	ctx.ctx_ms = ms;
	ctx.ctx_k = k;
	ctx.ctx_m = m;
	ctx.ctx_file = mf;

	ctx.ctx_encoding = ec_create_encoding(k, m, encoding_type);
	if (!ctx.ctx_encoding) {
		ret = -ENOMEM;
		goto rc_close;
	}
	if (!ec_codec_geometry_matches(ctx.ctx_encoding, k, m)) {
		ret = -EINVAL;
		goto rc_encoding;
	}

	uint64_t t_lg = repair_now_ns();

	ret = mds_layout_get(ms, &ctx.ctx_file, LAYOUTIOMODE4_RW, layout_type,
			     NULL, &ctx.ctx_layout);
	stats.layoutget_ns = repair_now_ns() - t_lg;
	if (ret)
		goto rc_encoding;

	ret = ec_layout_validate_request(&ctx.ctx_layout, k, m, encoding_type);
	if (ret) {
		goto rc_layout;
	}

	ret = ec_resolve_mirrors(&ctx);
	if (ret)
		goto rc_layout;

	uint32_t rd_chunk_sz = ctx.ctx_layout.el_chunk_size;

	if (rd_chunk_sz == 0)
		rd_chunk_sz = (uint32_t)shard_size;

	int total = k + m;
	size_t ds_stride = shard_size;
	uint8_t **shards = calloc(total, sizeof(uint8_t *));
	bool *present = calloc(total, sizeof(bool));

	if (!shards || !present) {
		free(shards);
		free(present);
		ret = -ENOMEM;
		goto rc_conns;
	}

	for (int i = 0; i < total; i++) {
		size_t sz = shard_write_size(ctx.ctx_encoding, i, shard_size);

		if (sz > ds_stride)
			ds_stride = sz;
		uint32_t nblk;

		ret = ec_checked_chunk_read_size(sz, rd_chunk_sz, &sz, &nblk);
		if (ret)
			goto rc_free_shards;
		shards[i] = calloc(1, sz);
		if (!shards[i]) {
			ret = -ENOMEM;
			goto rc_free_shards;
		}
	}
	uint32_t blocks_per_stripe;
	uint32_t total_blocks;

	ret = ec_checked_block_plan(nstripes, ds_stride, rd_chunk_sz,
				    &blocks_per_stripe, &total_blocks);
	if (ret)
		goto rc_free_shards;

	for (size_t s = 0; s < nstripes && ret == 0; s++) {
		uint64_t t_read = repair_now_ns();

		for (int i = 0; i < total; i++) {
			uint32_t rsz = (uint32_t)shard_write_size(
				ctx.ctx_encoding, i, shard_size);
			uint32_t nblk =
				rsz / rd_chunk_sz + (rsz % rd_chunk_sz != 0);
			uint32_t nread = 0;

			if (ec_shard_mask_has(shard_loss_mask, i)) {
				present[i] = false;
				continue;
			}
			ret = ec_chunk_read(&ctx, i,
					    (uint64_t)s * blocks_per_stripe,
					    nblk, shards[i], rd_chunk_sz, rsz,
					    &nread, NULL, NULL);
			present[i] = (ret == 0 && nread == nblk);
			if (ret == FFV2_ERR_PAYLOAD_LOST)
				break;
			ret = 0;
		}
		if (ret == FFV2_ERR_PAYLOAD_LOST)
			break;
		stats.total_read_ns += repair_now_ns() - t_read;

		uint64_t t_dec = repair_now_ns();

		ret = ctx.ctx_encoding->ec_decode(ctx.ctx_encoding, shards,
						  present, shard_size);
		stats.total_decode_ns += repair_now_ns() - t_dec;
		if (ret)
			break;

		uint64_t t_wr = repair_now_ns();

		for (int i = 0; i < total; i++) {
			if (!ec_shard_mask_has(shard_loss_mask, i))
				continue;
			struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];
			const stateid4 *repair_stateid;
			uint32_t rsz = (uint32_t)shard_write_size(
				ctx.ctx_encoding, i, shard_size);
			uint64_t blk_off = (uint64_t)s * blocks_per_stripe;

			ret = ec_repair_data_stateid(&ctx, i, &repair_stateid);
			if (ret)
				break;
			ret = ds_chunk_write_repair(
				ctx.ctx_ds_sess[i], em->em_fh, em->em_fh_len,
				blk_off, rd_chunk_sz, shards[i], rsz,
				ctx.ctx_cohort_id, (uint32_t)blk_off,
				em->em_client_id, em->em_checksum_algorithm,
				repair_stateid, NULL);
			if (ret)
				break;
			stats.shards_repaired++;
			stats.bytes_repaired += rsz;
		}
		stats.total_write_repair_ns += repair_now_ns() - t_wr;
		stats.stripes_processed++;
	}

rc_free_shards:
	for (int i = 0; i < total; i++)
		free(shards[i]);
	free(shards);
	free(present);

	if (ret)
		goto rc_conns;

	uint64_t t_fin = repair_now_ns();

	for (int i = 0; i < total && ret == 0; i++) {
		if (!ec_shard_mask_has(shard_loss_mask, i))
			continue;
		struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];

		ret = ds_chunk_finalize(ctx.ctx_ds_sess[i], em->em_fh,
					em->em_fh_len, 0, total_blocks,
					ctx.ctx_cohort_id, em->em_client_id, 0,
					&em->em_data_stateid, NULL);
	}
	stats.total_finalize_ns += repair_now_ns() - t_fin;
	if (ret)
		goto rc_conns;

	uint64_t t_cmt = repair_now_ns();

	for (int i = 0; i < total && ret == 0; i++) {
		if (!ec_shard_mask_has(shard_loss_mask, i))
			continue;
		struct ec_mirror *em = &ctx.ctx_layout.el_mirrors[i];

		ret = ds_chunk_commit(ctx.ctx_ds_sess[i], em->em_fh,
				      em->em_fh_len, 0, total_blocks,
				      ctx.ctx_cohort_id, em->em_client_id, 0,
				      &em->em_data_stateid, NULL, NULL);
	}
	stats.total_commit_ns += repair_now_ns() - t_cmt;
	if (ret)
		goto rc_conns;

	uint64_t t_cr = repair_now_ns();

	ret = mds_chunk_repaired(ms, &ctx.ctx_file, &ctx.ctx_layout.el_stateid,
				 0, total_blocks, 1);
	stats.chunk_repaired_ns = repair_now_ns() - t_cr;

rc_conns:
	ec_disconnect_all(&ctx);
rc_layout:
	{
		uint64_t t_lr = repair_now_ns();

		mds_layout_return(ms, &ctx.ctx_file, NULL, &ctx.ctx_layout);
		stats.layoutreturn_ns = repair_now_ns() - t_lr;
		ec_layout_free(&ctx.ctx_layout);
	}
rc_encoding:
	ec_encoding_destroy(ctx.ctx_encoding);
rc_close:
	mds_file_close(ms, &mf);
	stats.total_ns = repair_now_ns() - t_start;
	if (out_stats)
		*out_stats = stats;
	return ret;
}

/* ------------------------------------------------------------------ */
/* Backward-compatible wrappers (default to Reed-Solomon)              */
/* ------------------------------------------------------------------ */

int ec_write(struct mds_session *ms, const char *path, const uint8_t *data,
	     size_t data_len, int k, int m)
{
	return ec_write_encoding(ms, path, data, data_len, k, m, EC_ENCODING_RS,
				 LAYOUT4_FLEX_FILES, EC_SHARD_SIZE_DEFAULT);
}

int ec_read(struct mds_session *ms, const char *path, uint8_t *buf,
	    size_t buf_len, size_t *out_len, int k, int m)
{
	return ec_read_encoding(ms, path, buf, buf_len, out_len, k, m,
				EC_ENCODING_RS, LAYOUT4_FLEX_FILES, 0,
				EC_SHARD_SIZE_DEFAULT);
}
