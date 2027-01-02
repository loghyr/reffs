/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * CHUNK operations -- data server block-level I/O.
 *
 * CHUNK_WRITE: store encoded chunks at a block offset, record
 * per-block metadata in the chunk store (PENDING state).
 *
 * CHUNK_FINALIZE: transition PENDING --> FINALIZED (visible to owner).
 *
 * CHUNK_COMMIT: transition FINALIZED --> COMMITTED (visible to all).
 *
 * CHUNK_READ: read committed (or owner's finalized) chunks.
 *
 * Happy-path implementation: no guard conflicts, no locks.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "nfsv42_xdr.h"
#include "reffs/data_block.h"
#include "reffs/darwin_rpc_compat.h" /* xdr_sizeof shim on __APPLE__ */
#include "reffs/fs.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/log.h"
#include "reffs/rpc.h"
#include "reffs/server.h"
#include "reffs/time.h"
#include "nfs4/chunk_checksum.h"
#include "nfs4/chunk_epoch.h"
#include "nfs4/chunk_store.h"
#include "nfs4/client.h"
#include "nfs4/compound.h"
#include "nfs4/ops.h"
#include "nfs4/stateid.h"
#include "nfs4/trust_stateid.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static nfsstat4 chunk_data_alloc_status(int error)
{
	if (error == -ENOSPC || error == -EDQUOT)
		return NFS4ERR_NOSPC;
	if (error == -ENOMEM || error == -EAGAIN)
		return NFS4ERR_DELAY;
	return NFS4ERR_IO;
}

static void chunk_write_verf(struct server_state *ss, verifier4 out_verf)
{
	memcpy(out_verf, ss->ss_uuid, NFS4_VERIFIER_SIZE - 2);
	uint16_t boot_seq = server_boot_seq(ss);

	memcpy(out_verf + NFS4_VERIFIER_SIZE - 2, &boot_seq, 2);
}

/*
 * Measure the actual successful COMPOUND reply, including preceding ops and
 * the negotiated tag, before touching the store.  The write result arrays
 * contain only fixed-width XDR elements, so zero-filled stand-ins encode to
 * the same length as the eventual values.  Use a separate shallow copy of
 * the preceding results: neither the live reply nor its ownership changes.
 */
static nfsstat4 chunk_write_response_preflight(struct compound *compound,
					       uint32_t nchunks, bool repair)
{
	COMPOUND4res trial;
	nfs_resop4 *slots;
	uint32_t count;
	u_long encoded_size;

	if (!compound->c_session)
		return NFS4_OK;
	if (!compound->c_res || !compound->c_res->resarray.resarray_val ||
	    compound->c_curr_op >= compound->c_res->resarray.resarray_len)
		return NFS4ERR_SERVERFAULT;

	count = compound->c_curr_op + 1;
	slots = calloc(count, sizeof(*slots));
	if (!slots)
		return NFS4ERR_DELAY;
	memcpy(slots, compound->c_res->resarray.resarray_val,
	       count * sizeof(*slots));

	trial = *compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = count;
	trial.resarray.resarray_val = slots;
	memset(&slots[count - 1], 0, sizeof(*slots));
	if (repair) {
		CHUNK_WRITE_REPAIR4resok *ok =
			&slots[count - 1]
				 .nfs_resop4_u.opchunk_write_repair
				 .CHUNK_WRITE_REPAIR4res_u.cwrr_resok4;

		slots[count - 1].resop = OP_CHUNK_WRITE_REPAIR;
		ok->cwrr_count = nchunks;
		ok->cwrr_block_status.cwrr_block_status_len = nchunks;
		ok->cwrr_block_status.cwrr_block_status_val =
			calloc(nchunks, sizeof(nfsstat4));
		ok->cwrr_owners.cwrr_owners_len = nchunks;
		ok->cwrr_owners.cwrr_owners_val =
			calloc(nchunks, sizeof(chunk_owner4));
		if (!ok->cwrr_block_status.cwrr_block_status_val ||
		    !ok->cwrr_owners.cwrr_owners_val) {
			free(ok->cwrr_block_status.cwrr_block_status_val);
			free(ok->cwrr_owners.cwrr_owners_val);
			free(slots);
			return NFS4ERR_DELAY;
		}
		encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
		free(ok->cwrr_block_status.cwrr_block_status_val);
		free(ok->cwrr_owners.cwrr_owners_val);
	} else {
		CHUNK_WRITE4resok *ok = &slots[count - 1]
						 .nfs_resop4_u.opchunk_write
						 .CHUNK_WRITE4res_u.cwr_resok4;

		slots[count - 1].resop = OP_CHUNK_WRITE;
		ok->cwr_count = nchunks;
		ok->cwr_block_status.cwr_block_status_len = nchunks;
		ok->cwr_block_status.cwr_block_status_val =
			nchunks ? calloc(nchunks, sizeof(nfsstat4)) : NULL;
		ok->cwr_block_activated.cwr_block_activated_len = nchunks;
		ok->cwr_block_activated.cwr_block_activated_val =
			nchunks ? calloc(nchunks, sizeof(bool_t)) : NULL;
		ok->cwr_owners.cwr_owners_len = nchunks;
		ok->cwr_owners.cwr_owners_val =
			nchunks ? calloc(nchunks, sizeof(chunk_owner4)) : NULL;
		if (nchunks &&
		    (!ok->cwr_block_status.cwr_block_status_val ||
		     !ok->cwr_block_activated.cwr_block_activated_val ||
		     !ok->cwr_owners.cwr_owners_val)) {
			free(ok->cwr_block_status.cwr_block_status_val);
			free(ok->cwr_block_activated.cwr_block_activated_val);
			free(ok->cwr_owners.cwr_owners_val);
			free(slots);
			return NFS4ERR_DELAY;
		}
		encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
		free(ok->cwr_block_status.cwr_block_status_val);
		free(ok->cwr_block_activated.cwr_block_activated_val);
		free(ok->cwr_owners.cwr_owners_val);
	}
	free(slots);
	if (encoded_size == 0)
		return NFS4ERR_SERVERFAULT;
	if (encoded_size > nfs4_compound_response_body_limit(compound))
		return NFS4ERR_REP_TOO_BIG;
	return NFS4_OK;
}

/* Lifecycle successes have one fixed-width status per owner.  Measure the
 * complete successful reply before transitioning any chunk state. */
static nfsstat4 chunk_lifecycle_response_preflight(struct compound *compound,
						   nfs_opnum4 op,
						   uint32_t nowners)
{
	COMPOUND4res trial;
	nfs_resop4 *slots;
	nfsstat4 *statuses = NULL;
	uint32_t count;
	u_long encoded_size;

	if (!compound->c_session)
		return NFS4_OK;
	if (!compound->c_res || !compound->c_res->resarray.resarray_val ||
	    compound->c_curr_op >= compound->c_res->resarray.resarray_len)
		return NFS4ERR_SERVERFAULT;
	if (op != OP_CHUNK_FINALIZE && op != OP_CHUNK_COMMIT &&
	    op != OP_CHUNK_ROLLBACK)
		return NFS4ERR_SERVERFAULT;

	count = compound->c_curr_op + 1;
	slots = calloc(count, sizeof(*slots));
	if (!slots)
		return NFS4ERR_DELAY;
	memcpy(slots, compound->c_res->resarray.resarray_val,
	       count * sizeof(*slots));
	trial = *compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = count;
	trial.resarray.resarray_val = slots;
	memset(&slots[count - 1], 0, sizeof(*slots));
	slots[count - 1].resop = op;

	statuses = calloc(nowners, sizeof(*statuses));
	if (!statuses) {
		free(slots);
		return NFS4ERR_DELAY;
	}
	if (op == OP_CHUNK_FINALIZE) {
		CHUNK_FINALIZE4resok *ok =
			&slots[count - 1]
				 .nfs_resop4_u.opchunk_finalize
				 .CHUNK_FINALIZE4res_u.cfr_resok4;
		ok->cfr_status.cfr_status_len = nowners;
		ok->cfr_status.cfr_status_val = statuses;
	} else if (op == OP_CHUNK_COMMIT) {
		CHUNK_COMMIT4resok *ok =
			&slots[count - 1]
				 .nfs_resop4_u.opchunk_commit.CHUNK_COMMIT4res_u
				 .ccr_resok4;
		ok->ccr_status.ccr_status_len = nowners;
		ok->ccr_status.ccr_status_val = statuses;
	} else {
		CHUNK_ROLLBACK4resok *ok =
			&slots[count - 1]
				 .nfs_resop4_u.opchunk_rollback
				 .CHUNK_ROLLBACK4res_u.crr_resok4;
		ok->crr_chunk_status.crr_chunk_status_len = nowners;
		ok->crr_chunk_status.crr_chunk_status_val = statuses;
	}

	encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
	free(statuses);
	free(slots);
	if (encoded_size == 0)
		return NFS4ERR_SERVERFAULT;
	if (encoded_size > nfs4_compound_response_body_limit(compound))
		return NFS4ERR_REP_TOO_BIG;
	return NFS4_OK;
}

/* These repair-state operations have status-only success results.  A nearly
 * full preceding COMPOUND can still make that result too large, so check it
 * before changing quarantine or layout flags. */
static nfsstat4
chunk_repair_status_response_preflight(struct compound *compound, nfs_opnum4 op)
{
	COMPOUND4res trial;
	nfs_resop4 *slots;
	uint32_t count;
	u_long encoded_size;

	if (!compound->c_session)
		return NFS4_OK;
	if (op != OP_CHUNK_ERROR && op != OP_CHUNK_REPAIRED)
		return NFS4ERR_SERVERFAULT;
	if (!compound->c_res || !compound->c_res->resarray.resarray_val ||
	    compound->c_curr_op >= compound->c_res->resarray.resarray_len)
		return NFS4ERR_SERVERFAULT;

	count = compound->c_curr_op + 1;
	slots = calloc(count, sizeof(*slots));
	if (!slots)
		return NFS4ERR_DELAY;
	memcpy(slots, compound->c_res->resarray.resarray_val,
	       count * sizeof(*slots));
	trial = *compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = count;
	trial.resarray.resarray_val = slots;
	memset(&slots[count - 1], 0, sizeof(*slots));
	slots[count - 1].resop = op;
	encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
	free(slots);
	if (encoded_size == 0)
		return NFS4ERR_SERVERFAULT;
	if (encoded_size > nfs4_compound_response_body_limit(compound))
		return NFS4ERR_REP_TOO_BIG;
	return NFS4_OK;
}

/* The lock/escrow success arms are status-only except INSTALL's fixed-size
 * escrow ID.  All have a constant XDR length for any successful value. */
static nfsstat4 chunk_lock_response_preflight(struct compound *compound,
					      nfs_opnum4 op)
{
	COMPOUND4res trial;
	nfs_resop4 *slots;
	uint32_t count;
	u_long encoded_size;

	if (!compound->c_session)
		return NFS4_OK;
	if (op != OP_CHUNK_LOCK && op != OP_CHUNK_UNLOCK &&
	    op != OP_CHUNK_ESCROW_INSTALL && op != OP_CHUNK_ESCROW_RELEASE)
		return NFS4ERR_SERVERFAULT;
	if (!compound->c_res || !compound->c_res->resarray.resarray_val ||
	    compound->c_curr_op >= compound->c_res->resarray.resarray_len)
		return NFS4ERR_SERVERFAULT;

	count = compound->c_curr_op + 1;
	slots = calloc(count, sizeof(*slots));
	if (!slots)
		return NFS4ERR_DELAY;
	memcpy(slots, compound->c_res->resarray.resarray_val,
	       count * sizeof(*slots));
	trial = *compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = count;
	trial.resarray.resarray_val = slots;
	memset(&slots[count - 1], 0, sizeof(*slots));
	slots[count - 1].resop = op;
	encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
	free(slots);
	if (encoded_size == 0)
		return NFS4ERR_SERVERFAULT;
	if (encoded_size > nfs4_compound_response_body_limit(compound))
		return NFS4ERR_REP_TOO_BIG;
	return NFS4_OK;
}

/* Measure an enumeration page with its actual COMPOUND prefix and cookie.
 * The entries have a fixed XDR width, so zeroed trial entries suffice. */
static nfsstat4 chunk_escrow_enumerate_page_fits(struct compound *compound,
						 uint32_t nentries, bool more)
{
	COMPOUND4res trial;
	nfs_resop4 *slots;
	escrow_enum_entry4 *entries = NULL;
	char cookie[16] = { 0 };
	uint32_t count;
	u_long encoded_size;
	CHUNK_ESCROW_ENUMERATE4resok *ok;

	if (!compound->c_session)
		return NFS4_OK;
	if (!compound->c_res || !compound->c_res->resarray.resarray_val ||
	    compound->c_curr_op >= compound->c_res->resarray.resarray_len)
		return NFS4ERR_SERVERFAULT;
	count = compound->c_curr_op + 1;
	slots = calloc(count, sizeof(*slots));
	if (!slots)
		return NFS4ERR_DELAY;
	if (nentries) {
		entries = calloc(nentries, sizeof(*entries));
		if (!entries) {
			free(slots);
			return NFS4ERR_DELAY;
		}
	}
	memcpy(slots, compound->c_res->resarray.resarray_val,
	       count * sizeof(*slots));
	trial = *compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = count;
	trial.resarray.resarray_val = slots;
	memset(&slots[count - 1], 0, sizeof(*slots));
	slots[count - 1].resop = OP_CHUNK_ESCROW_ENUMERATE;
	ok = &slots[count - 1]
		      .nfs_resop4_u.opchunk_escrow_enumerate
		      .CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	ok->ceer_eof = !more;
	ok->ceer_cookie.ceer_cookie_len = more ? sizeof(cookie) : 0;
	ok->ceer_cookie.ceer_cookie_val = more ? cookie : NULL;
	ok->ceer_entries.ceer_entries_len = nentries;
	ok->ceer_entries.ceer_entries_val = entries;
	encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
	free(entries);
	free(slots);
	if (!encoded_size)
		return NFS4ERR_SERVERFAULT;
	if (encoded_size > nfs4_compound_response_body_limit(compound))
		return NFS4ERR_REP_TOO_BIG;
	return NFS4_OK;
}

/*
 * Reject client-supplied cg_client_id sentinels.  Per draft-haynes-
 * nfsv4-flexfiles-v2 sec-chunk_guard_none and sec-chunk_guard_mds,
 * clients MUST NOT present either reserved value, and the data
 * server MUST reject with NFS4ERR_INVAL.
 */
static inline bool chunk_cid_is_reserved(uint32_t cid)
{
	return cid == CHUNK_GUARD_CLIENT_ID_NONE ||
	       cid == CHUNK_GUARD_CLIENT_ID_MDS;
}

static bool chunk_lock_owner_values_equal(const struct chunk_block *blk,
					  uint64_t cohort_id,
					  uint32_t client_id, uint32_t owner_id)
{
	return blk->cb_lock_cohort_id == cohort_id &&
	       blk->cb_lock_client_id == client_id &&
	       blk->cb_lock_owner_id == owner_id;
}

static struct chunk_block *
chunk_lock_conflict(struct chunk_store *cs, uint64_t offset, uint32_t count,
		    uint64_t cohort_id, uint32_t client_id, uint32_t owner_id)
{
	for (uint32_t i = 0; i < count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, offset + i);

		if (blk && (blk->cb_flags & CHUNK_BLOCK_LOCKED) &&
		    !chunk_lock_owner_values_equal(blk, cohort_id, client_id,
						   owner_id))
			return blk;
	}
	return NULL;
}

static bool chunk_lifecycle_owner_offset(struct chunk_store *cs,
					 uint64_t offset, uint32_t count,
					 const chunk_owner4 *owner,
					 uint64_t *owner_offset)
{
	for (uint32_t i = 0; i < count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, offset + i);

		if (!blk || blk->cb_state == CHUNK_STATE_EMPTY ||
		    blk->cb_cohort_id != owner->co_cohort_id ||
		    blk->cb_client_id != owner->co_client_id ||
		    blk->cb_owner_id != owner->co_id)
			continue;
		*owner_offset = offset + i;
		return true;
	}
	return false;
}

/*
 * chunk_check_trusted_stateid -- trust-table validation shared by
 * every CHUNK op that presents a layout stateid.
 *
 * Returns NFS4_OK when the caller may proceed.  Returns a non-zero
 * nfsstat4 on rejection (caller assigns to *status and returns 0).
 * Special stateids are never valid for CHUNK I/O.  They are reserved for
 * the TRUST_STATEID capability probe, not a data-path authorization bypass.
 *
 * client_id is the writer identity the operation presents, or
 * CHUNK_GUARD_CLIENT_ID_NONE when it presents none.  CHUNK_READ is
 * the honest case of the latter: it carries a stateid and nothing
 * else, so a read is authorized by the stateid alone.
 *
 * require_rw is for CHUNK_WRITE_REPAIR, the one caller that also
 * insists the registered layout be writable.
 */
static nfsstat4 chunk_check_trusted_stateid(const struct compound *compound,
					    const stateid4 *stid,
					    uint32_t client_id, bool require_rw)
{
	if (stateid4_is_special(stid)) {
		trust_stateid_count_validation(TRUST_VALIDATE_SPECIAL);
		return NFS4ERR_BAD_STATEID;
	}

	struct trust_entry *te =
		trust_stateid_find_fh(stid, compound->c_curr_nfh.nfh_sb,
				      compound->c_curr_nfh.nfh_ino);

	if (!te) {
		trust_stateid_count_validation(TRUST_VALIDATE_NO_ENTRY);
		return NFS4ERR_BAD_STATEID;
	}

	uint64_t now = reffs_now_ns();
	uint64_t exp =
		atomic_load_explicit(&te->te_expire_ns, memory_order_acquire);
	uint32_t flags =
		atomic_load_explicit(&te->te_flags, memory_order_acquire);

	if (flags & TRUST_PENDING) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_PENDING);
		return NFS4ERR_DELAY;
	}
	/* The conservative deadline stops admission at equality as well. */
	if (exp != 0 && now >= exp) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_EXPIRED);
		return NFS4ERR_BAD_STATEID;
	}
	if (!(flags & TRUST_ACTIVE)) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_EXPIRED);
		return NFS4ERR_BAD_STATEID;
	}
	if (require_rw && te->te_iomode != LAYOUTIOMODE4_RW) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_IOMODE);
		return NFS4ERR_ACCESS;
	}
	if (!compound->c_inode || te->te_ino != compound->c_curr_nfh.nfh_ino ||
	    (te->te_sb != 0 && te->te_sb != compound->c_curr_nfh.nfh_sb)) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_IDENTITY);
		return NFS4ERR_BAD_STATEID;
	}
	if (te->te_principal[0] &&
	    (!compound->c_gss_principal ||
	     strcmp(te->te_principal, compound->c_gss_principal) != 0)) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_IDENTITY);
		return NFS4ERR_ACCESS;
	}

	/*
	 * Writer-identity binding.  draft-haynes-nfsv4-flexfiles-v2:
	 * the data server compares the client id presented on a CHUNK
	 * operation against the tsa_client_id the metadata server
	 * registered for the layout stateid, and MUST reject a mismatch
	 * with NFS4ERR_BAD_STATEID -- a client presenting another
	 * writer's identity is spoofing it.
	 *
	 * FFv2 CHUNK access requires a registered writer identity.  The
	 * TRUST_STATEID capability probe is rejected before registration;
	 * a real entry with NONE cannot authorize CHUNK access.
	 * CHUNK_READ has no presented writer field and passes NONE here,
	 * so only operations carrying a client ID compare it below.
	 */
	if (te->te_client_id == CHUNK_GUARD_CLIENT_ID_NONE ||
	    (client_id != CHUNK_GUARD_CLIENT_ID_NONE &&
	     te->te_client_id != client_id)) {
		trust_entry_put(te);
		trust_stateid_count_validation(TRUST_VALIDATE_IDENTITY);
		return NFS4ERR_BAD_STATEID;
	}

	trust_entry_put(te);
	trust_stateid_count_validation(TRUST_VALIDATE_OK);
	return NFS4_OK;
}

/*
 * chunk_lifecycle_check_bounds -- shared M5 array-cardinality
 * check for CHUNK_FINALIZE / CHUNK_COMMIT / CHUNK_ROLLBACK.  A
 * request whose chunk_owner4 array exceeds the protocol maximum
 * is rejected with NFS4ERR_INVAL before any mutation.
 *
 * Returns NFS4_OK when the caller may proceed.
 *
 * Response-size gating against ca_maxresponsesize is separate from
 * this request-side allocation bound.
 */
static nfsstat4 chunk_lifecycle_check_bounds(uint32_t chunks_len)
{
	if (chunks_len > CHUNK_MAX_OWNERS_PER_OP)
		return NFS4ERR_INVAL;
	return NFS4_OK;
}

static nfsstat4 chunk_lifecycle_check_range(uint64_t offset, uint32_t count)
{
	if (count == 0 || count > CHUNK_MAX_CHUNKS_PER_OP ||
	    offset > UINT64_MAX - (uint64_t)(count - 1))
		return NFS4ERR_INVAL;
	return NFS4_OK;
}

/*
 * chunk_op_on_non_chunked -- S1.5(B) enforcement gate.
 *
 * draft-haynes-nfsv4-flexfiles-v2 sec-ops-client: a data server that
 * has identified a file as non-chunked MUST reject CHUNK operations
 * against it with NFS4ERR_NOTSUPP.  A PASSTHROUGH data file carries
 * no chunk envelope, so a CHUNK op against one cannot mean anything.
 *
 * UNIDENTIFIED is deliberately not a FALSE.  Settling attribute 90 at
 * layout assignment is best effort: a file reaches a data server by
 * paths that never settle it at all -- an NFSv3 dstore has no
 * set_chunked entry, and anything created outside layout assignment
 * carries no attribute either.  The draft is explicit that a data
 * server which cannot identify the file relies on the client-side
 * MUST NOT and on stateid validation instead, which is what this
 * returning false preserves.
 *
 * Both settling paths do reach here, so neither is the reason: the
 * wire path sets the flags in nattr_to_inode(), and combined mode's
 * local_set_chunked() sets the same flags on the inode directly.
 * An earlier version of this comment claimed combined mode left every
 * file unidentified.  It does not, and enforcement is deliberately
 * unable to tell the two apart.
 */
static bool chunk_op_on_non_chunked(const struct compound *compound)
{
	if (!compound->c_inode)
		return false;

	enum inode_chunked_state state =
		inode_chunked_state_snapshot(compound->c_inode);

	/* Exercise a class change after the early snapshot in offline tests. */
	if (compound->c_server_state &&
	    atomic_exchange_explicit(
		    &compound->c_server_state
			     ->ss_test_chunk_class_set_no_after_snapshot,
		    0, memory_order_relaxed)) {
		pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
		compound->c_inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT;
		compound->c_inode->i_attr_flags &=
			~(uint64_t)INODE_IS_CHUNKED_DATA_FILE;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
	}
	return state == INODE_CHUNKED_NO || state == INODE_CHUNKED_QUARANTINED;
}

/* Caller holds i_attr_mutex.  Attribute 90 changes under this lock too. */
static bool chunk_op_on_non_chunked_locked(const struct compound *compound)
{
	enum inode_chunked_state state = inode_chunked_state(compound->c_inode);

	return state == INODE_CHUNKED_NO || state == INODE_CHUNKED_QUARANTINED;
}

/*
 * chunk_write_validate_payload -- input + per-chunk checksum validation
 * shared between OP_CHUNK_WRITE and OP_CHUNK_WRITE_REPAIR.
 *
 * Both ops carry the same payload shape (the cwa_/cwra_ XDR prefix
 * differs); this helper takes already-extracted fields so it is
 * struct-agnostic.  The per-op stateid / trust-table check stays
 * inline in each handler because CHUNK_WRITE_REPAIR additionally
 * requires a writable layout, while the payload contract is shared.
 *
 * Validation rules (in order; first failure wins):
 *   1. current FH set                 -> NFS4ERR_NOFILEHANDLE
 *   2. current FH is a regular file   -> NFS4ERR_INVAL
 *   2a. file not identified non-chunked -> NFS4ERR_NOTSUPP
 *   3. 0 < chunk_size <= CHUNK_MAX_PAYLOAD_BYTES;
 *      empty payload only for ordinary WRITE
 *                                     -> NFS4ERR_INVAL
 *   4. co_client_id not reserved      -> NFS4ERR_INVAL
 *   5. nchunks > 0, except empty ordinary WRITE
 *                                     -> NFS4ERR_INVAL
 *   6. nchecksums == 0 || nchecksums == nchunks -> NFS4ERR_INVAL
 *   7. per-payload wire_algo is a known algorithm and every
 *      checksum4 matches it with the right cs_value length
 *                                     -> NFS4ERR_INVAL
 *   8. per-chunk CRC matches recomputed CRC of payload chunk
 *                                     -> NFS4ERR_INVAL
 *
 * Returns NFS4_OK on success and sets *out_wire_algo to the
 * per-payload checksum algorithm (0 if no checksums supplied) and
 * *out_nchunks to the computed chunk count.  On failure returns a
 * non-zero nfsstat4 (caller assigns to *status).  The op_log_tag
 * appears in any TRACE() line emitted for a rejection ("CHUNK_WRITE"
 * vs "CHUNK_WRITE_REPAIR") so log readers can attribute the
 * failure to the originating op.
 */
static nfsstat4 chunk_write_validate_payload(
	struct compound *compound, uint32_t chunk_size, const char *chunks_data,
	uint32_t chunks_len, uint32_t co_client_id, const checksum4 *checksums,
	uint32_t nchecksums, const char *op_log_tag, bool allow_empty,
	uint32_t *out_wire_algo, uint32_t *out_nchunks)
{
	*out_wire_algo = 0;
	*out_nchunks = 0;

	if (network_file_handle_empty(&compound->c_curr_nfh))
		return NFS4ERR_NOFILEHANDLE;

	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode))
		return NFS4ERR_INVAL;

	if (chunk_op_on_non_chunked(compound))
		return NFS4ERR_NOTSUPP;

	if (chunk_size == 0 || chunk_size > CHUNK_MAX_PAYLOAD_BYTES ||
	    (chunks_len == 0 && !allow_empty) ||
	    chunks_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    nchecksums > CHUNK_MAX_CHECKSUMS_PER_OP)
		return NFS4ERR_INVAL;

	if (chunk_cid_is_reserved(co_client_id))
		return NFS4ERR_INVAL;

	/*
	 * The chunks opaque blob contains one or more chunks.  Most are
	 * chunk_size bytes; the last may be shorter when the shard size
	 * is not a multiple of chunk_size (Mojette parity projections
	 * produce variable-sized shards).
	 */
	uint32_t total_data = chunks_len;
	uint32_t nchunks =
		total_data / chunk_size + (total_data % chunk_size != 0);

	if ((nchunks == 0 && !allow_empty) || nchunks > CHUNK_MAX_CHUNKS_PER_OP)
		return NFS4ERR_INVAL;

	if (nchecksums > 0 && nchecksums != nchunks)
		return NFS4ERR_INVAL;

	/*
	 * Validate per-chunk checksums if provided.
	 *
	 * Step 8 pre-validation: every wire checksum4 uses the same
	 * algorithm and a value length that matches that algorithm's
	 * registered size.  Unknown algorithms, mixed-algorithm
	 * payloads, and wrong lengths are all NFS4ERR_INVAL.
	 *
	 * Per-file algorithm consistency (the second half of step 8)
	 * runs in the caller after chunk_store_get -- the chunk_store
	 * is the authoritative record of the file's established
	 * algorithm.
	 */
	uint32_t wire_algo = 0;

	if (nchecksums > 0) {
		wire_algo = checksums[0].cs_algorithm;
		int expected_value_len = chunk_checksum_expected_len(wire_algo);

		if (expected_value_len < 0) {
			TRACE("%s: unknown checksum algorithm %u", op_log_tag,
			      wire_algo);
			return NFS4ERR_INVAL;
		}
		for (uint32_t i = 0; i < nchecksums; i++) {
			const checksum4 *cs4 = &checksums[i];

			if (cs4->cs_algorithm != wire_algo) {
				TRACE("%s: mixed-algorithm payload "
				      "(entry %u: %u vs first %u)",
				      op_log_tag, i, cs4->cs_algorithm,
				      wire_algo);
				return NFS4ERR_INVAL;
			}
			if ((int)cs4->cs_value.cs_value_len !=
			    expected_value_len) {
				TRACE("%s: checksum length mismatch "
				      "(algo %u expects %d, got %u)",
				      op_log_tag, wire_algo, expected_value_len,
				      cs4->cs_value.cs_value_len);
				return NFS4ERR_INVAL;
			}
		}
	}

	for (uint32_t i = 0; i < nchecksums; i++) {
		const uint8_t *cdata =
			(const uint8_t *)chunks_data + (size_t)i * chunk_size;
		uint32_t clen = chunk_size;

		if (i == nchunks - 1 && total_data % chunk_size != 0)
			clen = total_data % chunk_size;
		if (chunk_checksum_verify(&checksums[i], cdata, clen) != 0) {
			TRACE("%s: checksum mismatch chunk %u algorithm %u",
			      op_log_tag, i, wire_algo);
			return NFS4ERR_INVAL;
		}
	}

	*out_wire_algo = wire_algo;
	*out_nchunks = nchunks;
	return NFS4_OK;
}

static nfsstat4 chunk_validate_co_ids(const uint32_t *co_ids, uint32_t nco_ids,
				      uint32_t nchunks)
{
	if (nco_ids != nchunks || (nchunks && !co_ids))
		return NFS4ERR_INVAL;

	for (uint32_t i = 0; i < nco_ids; i++) {
		for (uint32_t j = i + 1; j < nco_ids; j++) {
			if (co_ids[i] == co_ids[j])
				return NFS4ERR_INVAL;
		}
	}
	return NFS4_OK;
}

/* The store uses block indices while the inode and data block use signed
 * byte offsets. Refuse an extent that either representation cannot hold. */
static nfsstat4 chunk_write_validate_extent(uint64_t block_offset,
					    uint32_t chunk_size,
					    uint32_t total_data,
					    uint32_t nchunks, int64_t *new_end)
{
	uint64_t max_start;

	if (!chunk_size || !total_data || !nchunks || !new_end ||
	    block_offset > UINT64_MAX - (uint64_t)(nchunks - 1))
		return NFS4ERR_INVAL;
	max_start = (uint64_t)INT64_MAX - total_data;
	if (block_offset > max_start / chunk_size)
		return NFS4ERR_INVAL;
	*new_end = (int64_t)(block_offset * chunk_size + total_data);
	return NFS4_OK;
}

/* ------------------------------------------------------------------ */
/* CHUNK_WRITE                                                         */
/* ------------------------------------------------------------------ */

static bool chunk_write_test_delay(struct server_state *ss,
				   struct chunk_store *cs, bool guarded,
				   uint64_t offset, uint32_t nchunks)
{
	unsigned int remaining;
	uint32_t i;

	if (!guarded || !cs)
		return false;

	/* Leave first writes available; target overwrite retry handling. */
	for (i = 0; i < nchunks; i++) {
		if (chunk_store_lookup(cs, offset + i))
			break;
	}
	if (i == nchunks)
		return false;

	remaining = atomic_load_explicit(&ss->ss_test_chunk_write_delay_count,
					 memory_order_relaxed);
	while (remaining != 0) {
		if (atomic_compare_exchange_weak_explicit(
			    &ss->ss_test_chunk_write_delay_count, &remaining,
			    remaining - 1, memory_order_relaxed,
			    memory_order_relaxed))
			return true;
	}
	return false;
}

static bool chunk_test_persist_failure(struct server_state *ss)
{
	unsigned int remaining = atomic_load_explicit(
		&ss->ss_test_chunk_persist_fail_count, memory_order_relaxed);

	while (remaining != 0) {
		if (atomic_compare_exchange_weak_explicit(
			    &ss->ss_test_chunk_persist_fail_count, &remaining,
			    remaining - 1, memory_order_relaxed,
			    memory_order_relaxed))
			return true;
	}
	return false;
}

static bool chunk_test_read_alloc_failure(struct server_state *ss)
{
	unsigned int remaining = atomic_load_explicit(
		&ss->ss_test_chunk_read_alloc_fail_after, memory_order_relaxed);

	while (remaining != 0) {
		if (atomic_compare_exchange_weak_explicit(
			    &ss->ss_test_chunk_read_alloc_fail_after,
			    &remaining, remaining - 1, memory_order_relaxed,
			    memory_order_relaxed))
			return remaining == 1;
	}
	return false;
}

static bool chunk_lifecycle_test_delay(atomic_uint *budget)
{
	unsigned int remaining;

	remaining = atomic_load_explicit(budget, memory_order_relaxed);
	while (remaining != 0) {
		if (atomic_compare_exchange_weak_explicit(
			    budget, &remaining, remaining - 1,
			    memory_order_relaxed, memory_order_relaxed))
			return true;
	}
	return false;
}

static void chunk_write_results_discard(CHUNK_WRITE4resok *resok)
{
	free(resok->cwr_block_status.cwr_block_status_val);
	free(resok->cwr_block_activated.cwr_block_activated_val);
	free(resok->cwr_owners.cwr_owners_val);
	resok->cwr_block_status.cwr_block_status_val = NULL;
	resok->cwr_block_activated.cwr_block_activated_val = NULL;
	resok->cwr_owners.cwr_owners_val = NULL;
	resok->cwr_block_status.cwr_block_status_len = 0;
	resok->cwr_block_activated.cwr_block_activated_len = 0;
	resok->cwr_owners.cwr_owners_len = 0;
}

static int chunk_write_results_alloc(CHUNK_WRITE4resok *resok, uint32_t nchunks)
{
	/* XDR bool_t is wider than C bool: size each generated element. */
	resok->cwr_block_status.cwr_block_status_val = calloc(
		nchunks, sizeof(*resok->cwr_block_status.cwr_block_status_val));
	resok->cwr_block_activated.cwr_block_activated_val = calloc(
		nchunks,
		sizeof(*resok->cwr_block_activated.cwr_block_activated_val));
	resok->cwr_owners.cwr_owners_val =
		calloc(nchunks, sizeof(*resok->cwr_owners.cwr_owners_val));
	if (!resok->cwr_block_status.cwr_block_status_val ||
	    !resok->cwr_block_activated.cwr_block_activated_val ||
	    !resok->cwr_owners.cwr_owners_val) {
		chunk_write_results_discard(resok);
		return -ENOMEM;
	}
	resok->cwr_block_status.cwr_block_status_len = nchunks;
	resok->cwr_block_activated.cwr_block_activated_len = nchunks;
	resok->cwr_owners.cwr_owners_len = nchunks;
	return 0;
}

uint32_t nfs4_op_chunk_write(struct compound *compound)
{
	CHUNK_WRITE4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_write);
	CHUNK_WRITE4res *res = NFS4_OP_RES_SETUP(compound, opchunk_write);
	nfsstat4 *status = &res->cwr_status;
	CHUNK_WRITE4resok *resok =
		NFS4_OP_RESOK_SETUP(res, CHUNK_WRITE4res_u, cwr_resok4);

	uint32_t wire_algo;
	uint32_t nchunks;
	int64_t new_end;
	nfsstat4 vs = chunk_write_validate_payload(
		compound, args->cwa_chunk_size, args->cwa_chunks.cwa_chunks_val,
		args->cwa_chunks.cwa_chunks_len, args->cwa_client_id,
		args->cwa_checksums.cwa_checksums_val,
		args->cwa_checksums.cwa_checksums_len, "CHUNK_WRITE", true,
		&wire_algo, &nchunks);

	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}

	vs = chunk_validate_co_ids(args->cwa_co_ids.cwa_co_ids_val,
				   args->cwa_co_ids.cwa_co_ids_len, nchunks);
	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}
	if (nchunks) {
		vs = chunk_write_validate_extent(
			args->cwa_offset, args->cwa_chunk_size,
			args->cwa_chunks.cwa_chunks_len, nchunks, &new_end);
		if (vs != NFS4_OK) {
			*status = vs;
			return 0;
		}
	}

	uint32_t chunk_size = args->cwa_chunk_size;
	uint32_t total_data = args->cwa_chunks.cwa_chunks_len;
	uint32_t nchecksums = args->cwa_checksums.cwa_checksums_len;

	/*
	 * Trust table validation -- tightly-coupled DS.
	 *
	 * Validate that the stateid was registered by the MDS and is
	 * bound to this file and authenticated principal.
	 */
	nfsstat4 trust_err = chunk_check_trusted_stateid(
		compound, &args->cwa_stateid, args->cwa_client_id, true);

	if (trust_err != NFS4_OK) {
		*status = trust_err;
		return 0;
	}
	vs = chunk_write_response_preflight(compound, nchunks, false);
	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}
	if (!nchunks) {
		/* A zero-byte WRITE is authenticated but changes no store state. */
		memset(resok, 0, sizeof(*resok));
		resok->cwr_count = 0;
		resok->cwr_committed = FILE_SYNC4;
		chunk_write_verf(compound->c_server_state,
				 resok->cwr_writeverf);
		*status = NFS4_OK;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	struct chunk_store *cs = chunk_store_get(
		compound->c_inode, compound->c_server_state->ss_state_dir);

	if (!cs) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	/* Reads use the file's stored stride.  A later writer must not place
	 * payload bytes using a different request stride on the same file. */
	if (cs->cs_chunk_size && cs->cs_chunk_size != chunk_size) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_INVAL;
		return 0;
	}

	/* Disabled by default; used only to exercise client retry handling. */
	if (chunk_write_test_delay(compound->c_server_state, cs,
				   args->cwa_guard.cwg_check == TRUE,
				   args->cwa_offset, nchunks)) {
		TRACE("CHUNK_WRITE: test delay injection");
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}

	/*
	 * Step 8 per-file consistency.  The first CHUNK_WRITE on a
	 * file establishes the algorithm; later writes must match it.
	 * A wire payload with no checksums (nchecksums == 0) leaves
	 * the file's policy untouched.  Mismatches are NFS4ERR_INVAL.
	 */
	if (nchecksums > 0 && cs->cs_checksum_algorithm != 0 &&
	    cs->cs_checksum_algorithm != wire_algo) {
		TRACE("CHUNK_WRITE: per-file algorithm mismatch "
		      "(file=%u wire=%u)",
		      cs->cs_checksum_algorithm, wire_algo);
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_INVAL;
		return 0;
	}

	/*
	 * Pull cstats up before the gate so the gate's reject path can
	 * bump cs_chunk_busy_delay.  The increments below
	 * still see the same pointer.
	 */
	struct reffs_chunk_stats *cstats =
		compound->c_curr_sb ? &compound->c_curr_sb->sb_chunk_stats :
				      NULL;

	/*
 * Chunk-collision gate.  Before committing any payload or metadata, scan
	 * the target range for an existing PENDING block owned by a different
	 * writer.  If we find one, refuse the write with NFS4ERR_DELAY -- the
	 * client retries the full RMW, picks up the prior writer's COMMITTED
	 * bytes on its CHUNK_READ, and re-encodes with fresh state.  Without
	 * this gate, the on-wire signature is "last-FINALIZE-wins": the
	 * second writer's CHUNK_WRITE payload (which encodes the prior writer's
	 * range as PRE-FILL because the second writer's RMW read happened too
	 * early) stomps the first writer's bytes.
	 *
	 * The check happens BEFORE data_block_write so we leave no half-
	 * applied payload on disk on the reject path; the check happens
	 * AFTER the cs lookup and algorithm consistency check.  New policy
	 * and chunk size are published only after resource preflight.
	 *
	 * Per-owner identity matches on (co_client_id, co_id) from
	 * chunk_owner4.  An idempotent retry from the SAME writer (same
	 * tuple) is allowed through; this is the same identity comparison
	 * cs_pending_displaced uses to count cross-writer displacement.
	 *
	 * The identity previously came from chunk_owner4.co_guard, which
	 * nested the compare-and-swap state inside the owner.  It no
	 * longer does: the guard is separate per-chunk state and writer
	 * identity is co_client_id.  Once co_cohort_id is stored per
	 * block this comparison should widen to the full triple, so two
	 * transactions from one client cannot alias.
	 */
	/*
	 * Two independent rejection axes, both bump cs_chunk_busy_delay
	 * because both surface the same observer signal ("a writer was
	 * told to retry because the block is contended").
	 *
	 * (i)  PENDING from a different writer -- the writer is racing
	 *      ahead of another writer's still-in-flight write.
	 *
	 * (ii) cwa_guard.cwg_check == TRUE and the current block's
	 *      {cb_gen_id, cb_client_id} does not match cwg_guard --
	 *      CAS-style stale-RMW detection per draft-haynes-nfsv4-
	 *      flexfiles-v2 sec-write_chunk_guard4.  The writer
	 *      presented the version it read; the server enforces that
	 *      no concurrent writer has advanced the block since.  This
	 *      catches the case the PENDING gate misses: a prior writer
	 *      that already finished its full PENDING -> FINALIZED ->
	 *      COMMITTED cycle, after which the block looks "clean" to
	 *      a stale-RMW writer.
	 *
	 * Both checks fire BEFORE data_block_write so neither leaves
	 * half-applied payload on the reject path.  An EMPTY block
	 * with cwg_check=TRUE is allowed through with no version
	 * comparison -- a guarded write to a never-written block IS
	 * a first-write, which is exactly the contract the guard
	 * mechanism is for.
	 */
	bool guarded = (args->cwa_guard.cwg_check == TRUE);
	const chunk_guard4 *guard =
		guarded ? &args->cwa_guard.write_chunk_guard4_u.cwg_guard :
			  NULL;

	for (uint32_t i = 0; i < nchunks; i++) {
		struct chunk_block *lockblk =
			chunk_store_lookup_any(cs, args->cwa_offset + i);
		struct chunk_block *prev =
			chunk_store_lookup(cs, args->cwa_offset + i);

		if (lockblk && (lockblk->cb_flags & CHUNK_BLOCK_LOCKED) &&
		    !chunk_lock_owner_values_equal(
			    lockblk, args->cwa_cohort_id, args->cwa_client_id,
			    args->cwa_co_ids.cwa_co_ids_val[i])) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_CHUNK_LOCKED;
			return 0;
		}

		/* Axis (ii): CAS via cwa_guard. */
		if (guarded && prev &&
		    (prev->cb_gen_id != guard->cg_gen_id ||
		     prev->cb_client_id != guard->cg_client_id)) {
			if (cstats)
				atomic_fetch_add_explicit(
					&cstats->cs_chunk_busy_delay, 1,
					memory_order_relaxed);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_DELAY;
			return 0;
		}

		/* Axis (i): PENDING from a different writer. */
		if (!prev || prev->cb_state != CHUNK_STATE_PENDING)
			continue;
		if (prev->cb_cohort_id == args->cwa_cohort_id &&
		    prev->cb_owner_id == args->cwa_co_ids.cwa_co_ids_val[i] &&
		    prev->cb_client_id == args->cwa_client_id)
			continue;

		if (cstats)
			atomic_fetch_add_explicit(&cstats->cs_chunk_busy_delay,
						  1, memory_order_relaxed);

		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}

	/* Secure every metadata slot and result before modifying payload bytes. */
	if (chunk_store_reserve(cs, args->cwa_offset + nchunks - 1) != 0 ||
	    chunk_write_results_alloc(resok, nchunks) != 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	/* Ensure the data block exists. */
	pthread_rwlock_wrlock(&compound->c_inode->i_db_rwlock);
	if (!compound->c_inode->i_db) {
		int alloc_error = 0;

		compound->c_inode->i_db = data_block_alloc_with_error(
			compound->c_inode, args->cwa_chunks.cwa_chunks_val,
			args->cwa_chunks.cwa_chunks_len,
			(off_t)args->cwa_offset * chunk_size, &alloc_error);
		if (!compound->c_inode->i_db) {
			chunk_write_results_discard(resok);
			pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = chunk_data_alloc_status(alloc_error);
			return 0;
		}
	} else {
		/* Write chunk data into existing data block. */
		ssize_t wret =
			data_block_write(compound->c_inode->i_db,
					 args->cwa_chunks.cwa_chunks_val,
					 args->cwa_chunks.cwa_chunks_len,
					 (off_t)args->cwa_offset * chunk_size);
		if (wret != (ssize_t)args->cwa_chunks.cwa_chunks_len) {
			chunk_write_results_discard(resok);
			pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_IO;
			return 0;
		}
	}

	/* Update inode size. */
	if (new_end > compound->c_inode->i_size)
		compound->c_inode->i_size = new_end;

	pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
	/* Establish file policy only after the backend accepted the payload. */
	if (nchecksums > 0 && cs->cs_checksum_algorithm == 0) {
		cs->cs_checksum_algorithm = wire_algo;
		cs->cs_dirty = true;
	}
	if (cs->cs_chunk_size == 0)
		cs->cs_chunk_size = chunk_size;

	/* Record per-block metadata.  Last block may be smaller. */
	for (uint32_t i = 0; i < nchunks; i++) {
		uint32_t blk_size = chunk_size;

		if (i == nchunks - 1 && total_data % chunk_size != 0)
			blk_size = total_data % chunk_size;

		/*
		 * Persist the algorithm and value bytes verbatim from the
		 * wire.  The common dispatcher has already validated the
		 * registered length and recomputed the value; the persistence
		 * path copies what the client sent so CHUNK_READ can return the
		 * same algorithm tag and checksum bytes.
		 *
		 * When no checksum was supplied, cb_checksum_len is 0 and
		 * the bit-rot check on CHUNK_READ is skipped.
		 */
		uint32_t blk_csum_algo = CHECKSUM_ALG_NONE;
		uint32_t blk_csum_len = 0;
		uint8_t blk_csum_value[CHUNK_VALUE_MAX] = { 0 };
		/*
		 * The block this write supersedes, if any.  Looked up here
		 * because this is a second pass over the same range -- the
		 * CAS loop's own lookup is long out of scope.  Used only
		 * for the generation counter; the CAS itself already ran.
		 */
		const struct chunk_block *old_blk =
			chunk_store_lookup(cs, args->cwa_offset + i);
		const struct chunk_block *lock_blk =
			chunk_store_lookup_any(cs, args->cwa_offset + i);

		if (i < nchecksums) {
			const checksum4 *cs =
				&args->cwa_checksums.cwa_checksums_val[i];

			blk_csum_algo = cs->cs_algorithm;
			blk_csum_len = cs->cs_value.cs_value_len;
			if (blk_csum_len > sizeof(blk_csum_value))
				blk_csum_len = sizeof(blk_csum_value);
			memcpy(blk_csum_value, cs->cs_value.cs_value_val,
			       blk_csum_len);
		}

		struct chunk_block blk = {
			.cb_state = CHUNK_STATE_PENDING,
			/*
			 * The generation counter is the data server's, not
			 * the client's: 0 on first write, +1 on each
			 * successful CHUNK_WRITE by any client (draft
			 * sec-chunk_guard4).  The client's cwa_guard carries
			 * only the value it expects to find, which the CAS
			 * above compares against the stored one.  Copying the
			 * client's value here -- as this did while the guard
			 * was nested in the owner -- would let a writer choose
			 * its own generation and defeat the CAS.
			 */
			.cb_gen_id = old_blk ? old_blk->cb_gen_id + 1 : 0,
			.cb_cohort_id = args->cwa_cohort_id,
			.cb_client_id = args->cwa_client_id,
			.cb_owner_id = args->cwa_co_ids.cwa_co_ids_val[i],
			.cb_payload_id = args->cwa_payload_id,
			.cb_checksum_algorithm = blk_csum_algo,
			.cb_checksum_len = blk_csum_len,
			.cb_chunk_size = blk_size,
			/*
			 * Server-known writer identity for lease-driven
			 * rollback: nfs4_client_expire calls
			 * chunk_store_rollback_for_client(cs, this_clientid)
			 * to release PENDING/FINALIZED chunks owned by a
			 * dead writer.  Zero when no NFSv4.1 client is
			 * attached (anonymous/legacy path), in which case
			 * the lease reaper sweep can never match and the
			 * rollback story degenerates to manual recovery via
			 * the CHUNK_ROLLBACK protocol op.
			 */
			.cb_writer_clientid =
				compound->c_nfs4_client ?
					nfs4_client_to_client(
						compound->c_nfs4_client)
						->c_id :
					0,
		};

		memcpy(blk.cb_checksum_value, blk_csum_value,
		       sizeof(blk.cb_checksum_value));
		if (lock_blk && (lock_blk->cb_flags & CHUNK_BLOCK_LOCKED)) {
			blk.cb_flags |= CHUNK_BLOCK_LOCKED;
			blk.cb_lock_cohort_id = lock_blk->cb_lock_cohort_id;
			blk.cb_lock_client_id = lock_blk->cb_lock_client_id;
			blk.cb_lock_owner_id = lock_blk->cb_lock_owner_id;
			blk.cb_lock_offset = lock_blk->cb_lock_offset;
			blk.cb_lock_count = lock_blk->cb_lock_count;
			blk.cb_lock_flags = lock_blk->cb_lock_flags;
			memcpy(blk.cb_lock_stateid, lock_blk->cb_lock_stateid,
			       sizeof(blk.cb_lock_stateid));
			memcpy(blk.cb_lock_escrow_id,
			       lock_blk->cb_lock_escrow_id,
			       sizeof(blk.cb_lock_escrow_id));
		}

		/*
		 * cwr_block_activated[i] per draft sec-CHUNK_WRITE
		 * (:9091-9098): TRUE means the chunk is COMMITTED on
		 * return via the CHUNK_WRITE_FLAGS_ACTIVATE_IF_EMPTY
		 * activation shortcut (:9163-9173); FALSE means the
		 * chunk is PENDING and requires CHUNK_FINALIZE +
		 * CHUNK_COMMIT to become COMMITTED.  Reffs never
		 * inspects cwa_flags today and unconditionally writes
		 * blocks as CHUNK_STATE_PENDING (below), so the correct
		 * wire value here is unconditionally FALSE.  The calloc
		 * above already zeroed the array; no per-element store
		 * is needed.  When the ACTIVATE_IF_EMPTY shortcut is
		 * implemented, set to TRUE only when the guarded
		 * (flag && was-EMPTY && stable >= DATA_SYNC4) triple
		 * from :9163-9173 holds.
		 *
		 * Caller identity owns every chunk it accepts on this
		 * op; struct copy is safe (chunk_owner4 has no inner
		 * pointer-bearing fields, xdr-parser generates a POD
		 * layout for chunk_guard4 + uint32_t co_id).
		 */
		resok->cwr_owners.cwr_owners_val[i] = (chunk_owner4){
			.co_cohort_id = args->cwa_cohort_id,
			.co_client_id = args->cwa_client_id,
			.co_id = args->cwa_co_ids.cwa_co_ids_val[i],
		};

		/*
		 * Chunk-collision instrumentation.  cs_pending_
		 * displaced (cross-writer PENDING overwrite) used to
		 * bump here, but the collision gate above rejects
		 * PENDING-from-different-writer
		 * before this loop runs.  cs_chunk_busy_delay is the
		 * contention counter that records the same shape of
		 * contention.  The collision gate does NOT reject FINALIZED or
		 * COMMITTED overwrites from other writers, so a
		 * non-NULL prev here can be either same-writer or
		 * other-writer of a durable prior state -- the
		 * distinction is not made by the current counters.
		 * The cs_pending_displaced wire field stays in probe1's
		 * response struct for backward compatibility with deployed
		 * probe clients; it reports zero after the collision gate
		 * build (callers should read cs_chunk_busy_delay
		 * instead).
		 */
		if (cstats) {
			struct chunk_block *prev =
				chunk_store_lookup(cs, args->cwa_offset + i);

			if (prev == NULL)
				atomic_fetch_add_explicit(
					&cstats->cs_blocks_first_write, 1,
					memory_order_relaxed);
			else
				atomic_fetch_add_explicit(
					&cstats->cs_blocks_overwrite, 1,
					memory_order_relaxed);

			if (blk_size == chunk_size)
				atomic_fetch_add_explicit(
					&cstats->cs_blocks_full, 1,
					memory_order_relaxed);
			else
				atomic_fetch_add_explicit(
					&cstats->cs_blocks_partial, 1,
					memory_order_relaxed);
		}

		if (chunk_store_write(cs, args->cwa_offset + i, &blk) < 0) {
			chunk_write_results_discard(resok);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_DELAY;
			return 0;
		}
	}

	if (cstats) {
		atomic_fetch_add_explicit(&cstats->cs_writes, 1,
					  memory_order_relaxed);
		/*
		 * Per-write block-count histogram.  Buckets sized
		 * for the practical range observed in T2 IOR runs
		 * (typically 1, 4, or 16 chunks per CHUNK_WRITE).
		 */
		_Atomic uint64_t *bucket;

		if (nchunks == 1)
			bucket = &cstats->cs_writes_1block;
		else if (nchunks < 8)
			bucket = &cstats->cs_writes_2to7;
		else if (nchunks < 32)
			bucket = &cstats->cs_writes_8to31;
		else
			bucket = &cstats->cs_writes_32plus;
		atomic_fetch_add_explicit(bucket, 1, memory_order_relaxed);
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	resok->cwr_count = nchunks;
	resok->cwr_committed = (args->cwa_stable == FILE_SYNC4) ? FILE_SYNC4 :
								  UNSTABLE4;
	chunk_write_verf(compound->c_server_state, resok->cwr_writeverf);

	/*
	 * The three per-chunk arrays (cwr_block_status, cwr_block_activated,
	 * cwr_owners) are already populated in-loop above; cwr_block_status
	 * elements stay at their calloc'd zero (NFS4_OK) on the happy path.
	 */

	return 0;
}

/* ------------------------------------------------------------------ */
/* CHUNK_READ                                                          */
/* ------------------------------------------------------------------ */

static void chunk_read_discard(CHUNK_READ4resok *resok)
{
	for (uint32_t i = 0; i < resok->crr_chunks.crr_chunks_len; i++)
		xdr_free((xdrproc_t)xdr_read_chunk4,
			 (caddr_t)&resok->crr_chunks.crr_chunks_val[i]);
	free(resok->crr_chunks.crr_chunks_val);
	resok->crr_chunks.crr_chunks_val = NULL;
	resok->crr_chunks.crr_chunks_len = 0;
}

/* The retained V3 checksum verifies disk bytes; the wire reply covers the
 * transmitted generation metadata as well as those bytes. */
static int chunk_read_pack_response_checksum(read_chunk4 *chunk,
					     uint32_t algorithm)
{
	checksum4 replacement = { 0 };
	uint8_t value[CHUNK_VALUE_MAX] = { 0 };
	uint32_t len = 0;
	int ret;

	ret = chunk_checksum_generation_digest(
		algorithm, &chunk->cr_guard, &chunk->cr_owner,
		chunk->cr_payload_id,
		(const uint8_t *)chunk->cr_chunk.cr_chunk_val,
		chunk->cr_effective_len, value, &len);
	if (ret)
		return ret;
	ret = chunk_checksum_pack(&replacement, algorithm, value, len);
	if (ret)
		return ret;
	free(chunk->cr_checksum.cs_value.cs_value_val);
	chunk->cr_checksum = replacement;
	return 0;
}

/* Refuse a session reply that cannot hold even an empty CHUNK_READ success. */
static nfsstat4 chunk_read_empty_response_preflight(struct compound *compound,
						    u_long *base_size)
{
	COMPOUND4res trial;
	nfs_resop4 *slots;
	uint32_t count;
	u_long encoded_size;

	*base_size = 0;
	if (!compound->c_session)
		return NFS4_OK;
	if (!compound->c_res || !compound->c_res->resarray.resarray_val ||
	    compound->c_curr_op >= compound->c_res->resarray.resarray_len)
		return NFS4ERR_SERVERFAULT;
	count = compound->c_curr_op + 1;
	slots = calloc(count, sizeof(*slots));
	if (!slots)
		return NFS4ERR_DELAY;
	memcpy(slots, compound->c_res->resarray.resarray_val,
	       count * sizeof(*slots));
	trial = *compound->c_res;
	trial.status = NFS4_OK;
	trial.resarray.resarray_len = count;
	trial.resarray.resarray_val = slots;
	memset(&slots[count - 1], 0, sizeof(*slots));
	slots[count - 1].resop = OP_CHUNK_READ;
	encoded_size = xdr_sizeof((xdrproc_t)xdr_COMPOUND4res, &trial);
	free(slots);
	if (!encoded_size)
		return NFS4ERR_SERVERFAULT;
	*base_size = encoded_size;
	return encoded_size > nfs4_compound_response_body_limit(compound) ?
		       NFS4ERR_REP_TOO_BIG :
		       NFS4_OK;
}

/* Select a reply prefix before allocating any payload, including hole zeros. */
static nfsstat4 chunk_read_select_prefix(struct compound *compound,
					 struct chunk_store *cs,
					 uint64_t offset, uint32_t available,
					 u_long base_size, uint32_t *selected)
{
	char checksum_bytes[CHUNK_VALUE_MAX] = { 0 };
	uint64_t payload_bytes = 0;
	uint64_t response_bytes = base_size;
	uint32_t response_limit = nfs4_compound_response_body_limit(compound);

	*selected = 0;
	for (uint32_t i = 0; i < available; i++) {
		struct chunk_block *blk = chunk_store_lookup(cs, offset + i);
		read_chunk4 shape = { 0 };
		uint32_t payload_len;
		int checksum_len;
		u_long fixed_size;
		uint64_t entry_size;

		if (!blk || blk->cb_state == CHUNK_STATE_EMPTY) {
			if (!cs->cs_chunk_size)
				return NFS4ERR_IO;
			payload_len = cs->cs_chunk_size;
			checksum_len = chunk_checksum_expected_len(
				cs->cs_checksum_algorithm);
		} else {
			payload_len = (blk->cb_flags & CHUNK_BLOCK_ERROR) ?
					      0 :
					      blk->cb_chunk_size;
			checksum_len = blk->cb_checksum_len;
			if (!(blk->cb_flags & CHUNK_BLOCK_ERROR)) {
				int response_len = chunk_checksum_expected_len(
					blk->cb_checksum_algorithm);

				if (response_len < 0)
					return NFS4ERR_IO;
				if (response_len > checksum_len)
					checksum_len = response_len;
			}
		}
		if (checksum_len < 0 || checksum_len > CHUNK_VALUE_MAX)
			return NFS4ERR_IO;
		shape.cr_checksum.cs_value.cs_value_len = checksum_len;
		shape.cr_checksum.cs_value.cs_value_val = checksum_bytes;
		fixed_size = xdr_sizeof((xdrproc_t)xdr_read_chunk4, &shape);
		if (!fixed_size)
			return NFS4ERR_SERVERFAULT;
		/* A later checksum refusal can only reduce this payload bound. */
		entry_size = (uint64_t)fixed_size +
			     (((uint64_t)payload_len + 3) & ~UINT64_C(3));
		if (payload_bytes + payload_len > CHUNK_MAX_PAYLOAD_BYTES ||
		    (compound->c_session &&
		     (response_bytes > response_limit ||
		      entry_size > response_limit - response_bytes)))
			return *selected ? NFS4_OK : NFS4ERR_REP_TOO_BIG;
		payload_bytes += payload_len;
		response_bytes += entry_size;
		(*selected)++;
	}
	return NFS4_OK;
}

uint32_t nfs4_op_chunk_read(struct compound *compound)
{
	CHUNK_READ4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_read);
	CHUNK_READ4res *res = NFS4_OP_RES_SETUP(compound, opchunk_read);
	nfsstat4 *status = &res->crr_status;
	u_long base_size;
	CHUNK_READ4resok *resok =
		NFS4_OP_RESOK_SETUP(res, CHUNK_READ4res_u, crr_resok4);

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	uint32_t count = (uint32_t)args->cra_count;
	if (count > CHUNK_MAX_CHUNKS_PER_OP) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	/*
	 * Trust table validation -- tightly-coupled DS.
	 * Same file, principal, and stateid checks as CHUNK_WRITE.
	 */
	nfsstat4 trust_err =
		chunk_check_trusted_stateid(compound, &args->cra_stateid,
					    CHUNK_GUARD_CLIENT_ID_NONE, false);

	if (trust_err != NFS4_OK) {
		*status = trust_err;
		return 0;
	}
	*status = chunk_read_empty_response_preflight(compound, &base_size);
	if (*status != NFS4_OK)
		return 0;

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	struct chunk_store *cs = compound->c_inode->i_chunk_store;

	if (!cs && compound->c_server_state->ss_state_dir) {
		int load_error = chunk_store_load_checked(
			compound->c_server_state->ss_state_dir,
			compound->c_inode->i_ino, &cs);

		if (load_error != 0 && load_error != -ENOENT) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = load_error == -ENOMEM ? NFS4ERR_DELAY :
							  NFS4ERR_IO;
			return 0;
		}
		if (cs)
			compound->c_inode->i_chunk_store = cs;
	}

	if (!cs) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		resok->crr_eof = TRUE;
		resok->crr_chunks.crr_chunks_len = 0;
		resok->crr_chunks.crr_chunks_val = NULL;
		return 0;
	}

	if (count == 0 || args->cra_offset >= cs->cs_high_water) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		resok->crr_eof = args->cra_offset >= cs->cs_high_water;
		resok->crr_chunks.crr_chunks_len = 0;
		resok->crr_chunks.crr_chunks_val = NULL;
		return 0;
	}

	/*
	 * Determine how many blocks are available.  A block that is
	 * PENDING (in-flight write) requires special handling for
	 * cross-writer RMW correctness:
	 *
	 *   - PENDING block from a DIFFERENT owner: the prior COMMITTED
	 *     bytes have already been overwritten on disk by the PENDING
	 *     writer's CHUNK_WRITE (data_block_write happens at write
	 *     time, not at FINALIZE).  Returning NFS4ERR_NOENT would be
	 *     wrong twice over: the block DOES exist, and the data the
	 *     reader can see (the PENDING bytes) isn't visible-to-all
	 *     yet.  Return NFS4ERR_DELAY so the client retries after
	 *     the PENDING writer finalizes + commits.
	 *
	 *   - PENDING block from the SAME owner: the writer is reading
	 *     its own in-flight bytes; allowed.  (Doesn't apply to the
	 *     read-block-zero loop here because cb_state < FINALIZED
	 *     is excluded; this comment captures intent for future
	 *     edits.)
	 *
	 *   - EMPTY or never-written block: NOENT, unchanged.
	 *
	 * Pre-Option-C, PENDING-from-different-owner returned NOENT,
	 * which read as "no data" to the client and aborted the RMW.
	 * Subchunk's two writers on the same 4 KiB block hit this
	 * race on roughly 15% of runs (one writer's CHUNK_WRITE
	 * arrived between the other writer's CHUNK_READ start and the
	 * pending-writer's FINALIZE).
	 */
	uint32_t avail = 0;
	uint32_t selected;
	bool pending_seen = false;

	for (uint32_t i = 0;
	     i < count && i < cs->cs_high_water - args->cra_offset; i++) {
		struct chunk_block *blk =
			chunk_store_lookup(cs, args->cra_offset + i);

		if (!blk || blk->cb_state == CHUNK_STATE_EMPTY ||
		    blk->cb_state >= CHUNK_STATE_FINALIZED) {
			avail++;
		} else if (blk && blk->cb_state == CHUNK_STATE_PENDING) {
			pending_seen = true;
			break;
		} else {
			break;
		}
	}

	if (avail == 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = pending_seen ? NFS4ERR_DELAY : NFS4ERR_NOENT;
		return 0;
	}
	*status = chunk_read_select_prefix(compound, cs, args->cra_offset,
					   avail, base_size, &selected);
	if (*status != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		return 0;
	}
	avail = selected;

	resok->crr_chunks.crr_chunks_len = avail;
	resok->crr_chunks.crr_chunks_val = calloc(avail, sizeof(read_chunk4));
	if (!resok->crr_chunks.crr_chunks_val) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}

	pthread_rwlock_rdlock(&compound->c_inode->i_db_rwlock);

	for (uint32_t i = 0; i < avail; i++) {
		uint64_t off = args->cra_offset + i;
		struct chunk_block *blk = chunk_store_lookup(cs, off);
		read_chunk4 *rc = &resok->crr_chunks.crr_chunks_val[i];

		if (!blk || blk->cb_state == CHUNK_STATE_EMPTY) {
			/* A hole inside the local range is a synthetic zero chunk. */
			rc->cr_status = NFS4ERR_NOENT;
			rc->cr_effective_len = cs->cs_chunk_size;
			rc->cr_owner.co_client_id = CHUNK_GUARD_CLIENT_ID_NONE;
			rc->cr_guard.cg_client_id = CHUNK_GUARD_CLIENT_ID_NONE;
			rc->cr_chunk.cr_chunk_val =
				calloc(1, cs->cs_chunk_size);
			if (!rc->cr_chunk.cr_chunk_val) {
				chunk_read_discard(resok);
				pthread_rwlock_unlock(
					&compound->c_inode->i_db_rwlock);
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				*status = NFS4ERR_DELAY;
				return 0;
			}
			rc->cr_chunk.cr_chunk_len = cs->cs_chunk_size;
			int checksum_error = chunk_read_pack_response_checksum(
				rc, cs->cs_checksum_algorithm);

			if (checksum_error) {
				chunk_read_discard(resok);
				pthread_rwlock_unlock(
					&compound->c_inode->i_db_rwlock);
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				*status = checksum_error == -ENOMEM ?
						  NFS4ERR_DELAY :
						  NFS4ERR_IO;
				return 0;
			}
			continue;
		}

		if (chunk_checksum_pack(
			    &rc->cr_checksum, blk->cb_checksum_algorithm,
			    blk->cb_checksum_value, blk->cb_checksum_len) < 0) {
			chunk_read_discard(resok);
			pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_DELAY;
			return 0;
		}
		rc->cr_effective_len = blk->cb_chunk_size;
		/*
		 * The owner triple identifies who wrote the chunk; the
		 * guard is separate per-chunk compare-and-swap state and
		 * rides its own field.  cr_guard.cg_client_id is the LAST
		 * writer's id, which for a stored block is the same value
		 * as the owner's -- they are distinct concepts that happen
		 * to coincide here.
		 */
		rc->cr_owner.co_cohort_id = blk->cb_cohort_id;
		rc->cr_owner.co_client_id = blk->cb_client_id;
		rc->cr_owner.co_id = blk->cb_owner_id;
		rc->cr_guard.cg_gen_id = blk->cb_gen_id;
		rc->cr_guard.cg_client_id = blk->cb_client_id;
		rc->cr_payload_id = blk->cb_payload_id;
		/*
		 * cr_locked reports read-time chunk state orthogonally to
		 * cr_status, so a locked chunk still surfaces its lifecycle
		 * state to the inspector.  The in-memory CHUNK_BLOCK_LOCKED
		 * bit and the wire CHUNK_STATE_FLAGS_LOCKED bit are both
		 * 0x1 (see chunk_store.h).
		 */
		rc->cr_locked = (blk->cb_flags & CHUNK_BLOCK_LOCKED) ?
					CHUNK_STATE_FLAGS_LOCKED :
					0;
		if (blk->cb_flags & CHUNK_BLOCK_ERROR) {
			rc->cr_status = NFS4ERR_PAYLOAD_NOT_ATOMIC;
			rc->cr_effective_len = 0;
			continue;
		}
		/*
		 * Reaching here means the per-chunk read succeeded; the
		 * loop bails out before this point on any failure.  Leave
		 * cr_status at its calloc'd NFS4_OK.
		 */

		/* Read chunk data from data block. */
		if (!chunk_test_read_alloc_failure(compound->c_server_state))
			rc->cr_chunk.cr_chunk_val =
				calloc(1, blk->cb_chunk_size);
		if (!rc->cr_chunk.cr_chunk_val) {
			/*
			 * A first-entry allocation failure made no progress;
			 * return DELAY rather than an empty non-EOF success.
			 * A later failure may return the completed prefix, but
			 * its excluded entry already owns checksum storage.
			 */
			if (i == 0) {
				chunk_read_discard(resok);
				pthread_rwlock_unlock(
					&compound->c_inode->i_db_rwlock);
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				*status = NFS4ERR_DELAY;
				return 0;
			}
			xdr_free((xdrproc_t)xdr_read_chunk4, (caddr_t)rc);
			memset(rc, 0, sizeof(*rc));
			resok->crr_chunks.crr_chunks_len = i;
			break;
		}
		rc->cr_chunk.cr_chunk_len = blk->cb_chunk_size;

		/*
		 * Offset uses the nominal chunk_size (disk stride), not
		 * the per-block actual size.  The last block may be shorter
		 * than the stride (Mojette variable projections).
		 */
		if (!cs->cs_chunk_size ||
		    off > ((uint64_t)INT64_MAX - blk->cb_chunk_size) /
				    cs->cs_chunk_size ||
		    !compound->c_inode->i_db ||
		    data_block_read(compound->c_inode->i_db,
				    rc->cr_chunk.cr_chunk_val,
				    blk->cb_chunk_size,
				    (off_t)(off * cs->cs_chunk_size)) !=
			    (ssize_t)blk->cb_chunk_size) {
			chunk_read_discard(resok);
			pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_IO;
			return 0;
		}

		/*
		 * Verify the stored checksum against data read from disk.
		 * Detects silent data corruption (bit rot).
		 *
		 * On mismatch, keep the stored checksum identity but return
		 * PAYLOAD_NOT_ATOMIC with no payload. A reader must not accept
		 * the damaged bytes or turn them into a guarded rewrite.
		 *
		 */
		checksum4 stored = {
			.cs_algorithm = blk->cb_checksum_algorithm,
			.cs_value = {
				.cs_value_len = blk->cb_checksum_len,
				.cs_value_val = (char *)blk->cb_checksum_value,
			},
		};

		if (chunk_checksum_verify(
			    &stored, (const uint8_t *)rc->cr_chunk.cr_chunk_val,
			    blk->cb_chunk_size) != 0) {
			LOG("CHUNK_READ: checksum mismatch block %" PRIu64
			    " algorithm %u (returning PAYLOAD_NOT_ATOMIC)",
			    off, blk->cb_checksum_algorithm);
			rc->cr_status = NFS4ERR_PAYLOAD_NOT_ATOMIC;
			rc->cr_effective_len = 0;
			free(rc->cr_chunk.cr_chunk_val);
			rc->cr_chunk.cr_chunk_val = NULL;
			rc->cr_chunk.cr_chunk_len = 0;
		} else {
			int checksum_error = chunk_read_pack_response_checksum(
				rc, blk->cb_checksum_algorithm);

			if (checksum_error) {
				chunk_read_discard(resok);
				pthread_rwlock_unlock(
					&compound->c_inode->i_db_rwlock);
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				*status = checksum_error == -ENOMEM ?
						  NFS4ERR_DELAY :
						  NFS4ERR_IO;
				return 0;
			}
		}
	}

	uint64_t high_water = cs->cs_high_water;

	pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	resok->crr_eof = (resok->crr_chunks.crr_chunks_len >=
			  high_water - args->cra_offset) ?
				 TRUE :
				 FALSE;

	return 0;
}

/* ------------------------------------------------------------------ */
/* CHUNK_FINALIZE                                                      */
/* ------------------------------------------------------------------ */

/* The caller holds i_attr_mutex.  Lifecycle operations must not create an
 * empty store when a persisted one is absent or cannot be read. */
static nfsstat4 chunk_existing_store_locked(struct compound *compound,
					    struct chunk_store **out)
{
	struct inode *inode = compound->c_inode;
	const char *state_dir = compound->c_server_state->ss_state_dir;
	int ret;

	*out = inode->i_chunk_store;
	if (*out)
		return NFS4_OK;
	if (!state_dir)
		return NFS4ERR_NOENT;
	ret = chunk_store_load_checked(state_dir, inode->i_ino, out);
	if (ret == -ENOENT)
		return NFS4ERR_NOENT;
	if (ret)
		return ret == -ENOMEM ? NFS4ERR_DELAY : NFS4ERR_IO;
	inode->i_chunk_store = *out;
	return NFS4_OK;
}

uint32_t nfs4_op_chunk_finalize(struct compound *compound)
{
	CHUNK_FINALIZE4args *args =
		NFS4_OP_ARG_SETUP(compound, opchunk_finalize);
	CHUNK_FINALIZE4res *res = NFS4_OP_RES_SETUP(compound, opchunk_finalize);
	nfsstat4 *status = &res->cfr_status;
	CHUNK_FINALIZE4resok *resok =
		NFS4_OP_RESOK_SETUP(res, CHUNK_FINALIZE4res_u, cfr_resok4);

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	if (!compound->c_inode) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	uint32_t count = (uint32_t)args->cfa_count;

	if (args->cfa_chunks.cfa_chunks_len == 0) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	*status = chunk_lifecycle_check_range(args->cfa_offset, count);
	if (*status != NFS4_OK)
		return 0;
	*status = NFS4_OK;

	nfsstat4 bounds_err =
		chunk_lifecycle_check_bounds(args->cfa_chunks.cfa_chunks_len);

	if (bounds_err != NFS4_OK) {
		*status = bounds_err;
		return 0;
	}

	nfsstat4 stid_err = chunk_check_trusted_stateid(
		compound, &args->cfa_stateid, CHUNK_GUARD_CLIENT_ID_NONE, true);

	if (stid_err != NFS4_OK) {
		*status = stid_err;
		return 0;
	}

	for (uint32_t i = 0; i < args->cfa_chunks.cfa_chunks_len; i++) {
		if (chunk_cid_is_reserved(
			    args->cfa_chunks.cfa_chunks_val[i].co_client_id)) {
			*status = NFS4ERR_INVAL;
			return 0;
		}
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	struct chunk_store *cs;
	*status = chunk_existing_store_locked(compound, &cs);
	if (*status != NFS4_OK && *status != NFS4ERR_NOENT) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		return 0;
	}
	*status = NFS4_OK;

	if (cs && chunk_lifecycle_test_delay(
			  &compound->c_server_state
				   ->ss_test_chunk_finalize_delay_count)) {
		TRACE("CHUNK_FINALIZE: test delay injection");
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}

	/*
	 * Transition each owner's blocks from PENDING --> FINALIZED.
	 * The cfa_chunks array lists the chunk_owner4 entries to finalize.
	 */
	uint32_t nowners = args->cfa_chunks.cfa_chunks_len;
	nfsstat4 size_err = chunk_lifecycle_response_preflight(
		compound, OP_CHUNK_FINALIZE, nowners);

	if (size_err != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = size_err;
		return 0;
	}

	resok->cfr_status.cfr_status_val = calloc(nowners, sizeof(nfsstat4));
	if (!resok->cfr_status.cfr_status_val) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	resok->cfr_status.cfr_status_len = nowners;

	for (uint32_t i = 0; i < nowners; i++) {
		chunk_owner4 *co = &args->cfa_chunks.cfa_chunks_val[i];
		uint64_t owner_offset;
		if (!cs) {
			resok->cfr_status.cfr_status_val[i] = NFS4ERR_INVAL;
			continue;
		}

		if (chunk_lifecycle_owner_offset(cs, args->cfa_offset, count,
						 co, &owner_offset) &&
		    chunk_lock_conflict(cs, owner_offset, 1, co->co_cohort_id,
					co->co_client_id, co->co_id)) {
			resok->cfr_status.cfr_status_val[i] =
				NFS4ERR_CHUNK_LOCKED;
			continue;
		}
		int ret = chunk_store_transition(cs, args->cfa_offset, count,
						 co->co_cohort_id,
						 co->co_client_id, co->co_id,
						 CHUNK_STATE_PENDING,
						 CHUNK_STATE_FINALIZED);
		resok->cfr_status.cfr_status_val[i] =
			(ret == 0) ? NFS4_OK : NFS4ERR_INVAL;
	}

	/* Persist metadata -- FINALIZED state must survive DS restart. */
	bool renamed = false;
	if (cs && chunk_store_persist_outcome(
			  cs, compound->c_server_state->ss_state_dir,
			  compound->c_inode->i_ino, &renamed) != 0) {
		for (uint32_t i = 0; !renamed && i < nowners; i++) {
			if (resok->cfr_status.cfr_status_val[i] == NFS4_OK) {
				chunk_owner4 *co =
					&args->cfa_chunks.cfa_chunks_val[i];
				chunk_store_transition(cs, args->cfa_offset,
						       count, co->co_cohort_id,
						       co->co_client_id,
						       co->co_id,
						       CHUNK_STATE_FINALIZED,
						       CHUNK_STATE_PENDING);
			}
		}
		free(resok->cfr_status.cfr_status_val);
		resok->cfr_status.cfr_status_val = NULL;
		resok->cfr_status.cfr_status_len = 0;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	chunk_write_verf(compound->c_server_state, resok->cfr_writeverf);

	return 0;
}

/* ------------------------------------------------------------------ */
/* CHUNK_COMMIT                                                        */
/* ------------------------------------------------------------------ */

uint32_t nfs4_op_chunk_commit(struct compound *compound)
{
	CHUNK_COMMIT4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_commit);
	CHUNK_COMMIT4res *res = NFS4_OP_RES_SETUP(compound, opchunk_commit);
	nfsstat4 *status = &res->ccr_status;
	CHUNK_COMMIT4resok *resok =
		NFS4_OP_RESOK_SETUP(res, CHUNK_COMMIT4res_u, ccr_resok4);

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	if (!compound->c_inode) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	uint32_t count = (uint32_t)args->cca_count;

	if (args->cca_chunks.cca_chunks_len == 0) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	*status = chunk_lifecycle_check_range(args->cca_offset, count);
	if (*status != NFS4_OK)
		return 0;
	*status = NFS4_OK;

	nfsstat4 bounds_err =
		chunk_lifecycle_check_bounds(args->cca_chunks.cca_chunks_len);

	if (bounds_err != NFS4_OK) {
		*status = bounds_err;
		return 0;
	}

	nfsstat4 stid_err = chunk_check_trusted_stateid(
		compound, &args->cca_stateid, CHUNK_GUARD_CLIENT_ID_NONE, true);

	if (stid_err != NFS4_OK) {
		*status = stid_err;
		return 0;
	}

	for (uint32_t i = 0; i < args->cca_chunks.cca_chunks_len; i++) {
		if (chunk_cid_is_reserved(
			    args->cca_chunks.cca_chunks_val[i].co_client_id)) {
			*status = NFS4ERR_INVAL;
			return 0;
		}
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	struct chunk_store *cs;
	*status = chunk_existing_store_locked(compound, &cs);
	if (*status != NFS4_OK && *status != NFS4ERR_NOENT) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		return 0;
	}
	*status = NFS4_OK;

	if (cs && chunk_lifecycle_test_delay(
			  &compound->c_server_state
				   ->ss_test_chunk_commit_delay_count)) {
		TRACE("CHUNK_COMMIT: test delay injection");
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}

	uint32_t nowners = args->cca_chunks.cca_chunks_len;
	nfsstat4 size_err = chunk_lifecycle_response_preflight(
		compound, OP_CHUNK_COMMIT, nowners);

	if (size_err != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = size_err;
		return 0;
	}

	resok->ccr_status.ccr_status_val = calloc(nowners, sizeof(nfsstat4));
	if (!resok->ccr_status.ccr_status_val) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	resok->ccr_status.ccr_status_len = nowners;

	for (uint32_t i = 0; i < nowners; i++) {
		chunk_owner4 *co = &args->cca_chunks.cca_chunks_val[i];
		uint64_t owner_offset;
		if (!cs) {
			resok->ccr_status.ccr_status_val[i] = NFS4ERR_INVAL;
			continue;
		}

		if (chunk_lifecycle_owner_offset(cs, args->cca_offset, count,
						 co, &owner_offset) &&
		    chunk_lock_conflict(cs, owner_offset, 1, co->co_cohort_id,
					co->co_client_id, co->co_id)) {
			resok->ccr_status.ccr_status_val[i] =
				NFS4ERR_CHUNK_LOCKED;
			continue;
		}
		int ret = chunk_store_transition(cs, args->cca_offset, count,
						 co->co_cohort_id,
						 co->co_client_id, co->co_id,
						 CHUNK_STATE_FINALIZED,
						 CHUNK_STATE_COMMITTED);
		resok->ccr_status.ccr_status_val[i] =
			(ret == 0) ? NFS4_OK : NFS4ERR_INVAL;
	}

	/* Persist metadata -- COMMITTED state is the durability guarantee. */
	bool renamed = false;
	if (cs && chunk_store_persist_outcome(
			  cs, compound->c_server_state->ss_state_dir,
			  compound->c_inode->i_ino, &renamed) != 0) {
		for (uint32_t i = 0; !renamed && i < nowners; i++) {
			if (resok->ccr_status.ccr_status_val[i] == NFS4_OK) {
				chunk_owner4 *co =
					&args->cca_chunks.cca_chunks_val[i];
				chunk_store_transition(cs, args->cca_offset,
						       count, co->co_cohort_id,
						       co->co_client_id,
						       co->co_id,
						       CHUNK_STATE_COMMITTED,
						       CHUNK_STATE_FINALIZED);
			}
		}
		free(resok->ccr_status.ccr_status_val);
		resok->ccr_status.ccr_status_val = NULL;
		resok->ccr_status.ccr_status_len = 0;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	/* Sync data to disk for FILE_SYNC4 semantics.  Done under the
	 * mutex to prevent interleaving with concurrent writes. */
	if (cs)
		inode_sync_to_disk(compound->c_inode);

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	chunk_write_verf(compound->c_server_state, resok->ccr_writeverf);

	return 0;
}

/* ------------------------------------------------------------------ */
/* Repair and inspection operations                                    */
/* ------------------------------------------------------------------ */

uint32_t nfs4_op_chunk_error(struct compound *compound)
{
	CHUNK_ERROR4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_error);
	CHUNK_ERROR4res *res = NFS4_OP_RES_SETUP(compound, opchunk_error);
	nfsstat4 *status = &res->cer_status;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	if (chunk_lifecycle_check_range(args->cea_offset, args->cea_count) !=
		    NFS4_OK ||
	    chunk_cid_is_reserved(args->cea_owner.co_client_id)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	switch (args->cea_error) {
	case NFS4ERR_PAYLOAD_NOT_ATOMIC:
	case NFS4ERR_IO:
	case NFS4ERR_INVAL:
		break;
	default:
		*status = NFS4ERR_INVAL;
		return 0;
	}

	nfsstat4 stid_err = chunk_check_trusted_stateid(
		compound, &args->cea_stateid, args->cea_owner.co_client_id,
		false);

	if (stid_err != NFS4_OK) {
		*status = stid_err;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	struct chunk_store *cs;
	*status = chunk_existing_store_locked(compound, &cs);
	if (*status != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		return 0;
	}

	for (uint32_t i = 0; i < args->cea_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup(cs, args->cea_offset + i);

		if (!blk || blk->cb_state != CHUNK_STATE_COMMITTED) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_INVAL;
			return 0;
		}
	}
	*status = chunk_repair_status_response_preflight(compound,
							 OP_CHUNK_ERROR);
	if (*status != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		return 0;
	}

	uint32_t *saved_flags = calloc(args->cea_count, sizeof(*saved_flags));
	if (!saved_flags) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	bool dirty_before = cs->cs_dirty;
	for (uint32_t i = 0; i < args->cea_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup(cs, args->cea_offset + i);

		saved_flags[i] = blk->cb_flags;
		blk->cb_flags |= CHUNK_BLOCK_ERROR;
		cs->cs_dirty = true;
	}

	bool renamed = false;
	if (chunk_store_persist_outcome(
		    cs, compound->c_server_state->ss_state_dir,
		    compound->c_inode->i_ino, &renamed) != 0) {
		if (!renamed) {
			for (uint32_t i = 0; i < args->cea_count; i++) {
				struct chunk_block *blk = chunk_store_lookup(
					cs, args->cea_offset + i);

				blk->cb_flags = saved_flags[i];
			}
			cs->cs_dirty = dirty_before;
		}
		free(saved_flags);
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}
	free(saved_flags);
	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	return 0;
}

uint32_t nfs4_op_chunk_header_read(struct compound *compound)
{
	CHUNK_HEADER_READ4res *res =
		NFS4_OP_RES_SETUP(compound, opchunk_header_read);
	nfsstat4 *status = &res->chrr_status;

	*status = NFS4ERR_NOTSUPP;

	return 0;
}

static bool chunk_lock_owner_equal(const struct chunk_block *blk,
				   const chunk_owner4 *owner)
{
	return chunk_lock_owner_values_equal(blk, owner->co_cohort_id,
					     owner->co_client_id, owner->co_id);
}

static bool chunk_lock_range_equal(const struct chunk_block *blk,
				   uint64_t offset, uint32_t count)
{
	return blk->cb_lock_offset == offset && blk->cb_lock_count == count;
}

static void chunk_lock_pack_stateid(uint8_t out[CHUNK_LOCK_STATEID_SIZE],
				    const stateid4 *stateid)
{
	memcpy(out, &stateid->seqid, sizeof(stateid->seqid));
	memcpy(out + sizeof(stateid->seqid), stateid->other,
	       sizeof(stateid->other));
}

static bool chunk_lock_stateid_equal(const struct chunk_block *blk,
				     const stateid4 *stateid)
{
	uint8_t packed[CHUNK_LOCK_STATEID_SIZE];

	chunk_lock_pack_stateid(packed, stateid);
	return memcmp(blk->cb_lock_stateid, packed, sizeof(packed)) == 0;
}

static void chunk_lock_clear(struct chunk_block *blk)
{
	static const uint8_t zero_escrow[CHUNK_LOCK_ESCROW_ID_SIZE];
	bool preserve_escrow = !(blk->cb_flags & CHUNK_BLOCK_ESCROW) &&
			       memcmp(blk->cb_lock_escrow_id, zero_escrow,
				      sizeof(zero_escrow)) != 0;

	blk->cb_flags &= ~CHUNK_BLOCK_LOCKED;
	blk->cb_lock_cohort_id = 0;
	blk->cb_lock_client_id = 0;
	blk->cb_lock_owner_id = 0;
	blk->cb_lock_offset = 0;
	blk->cb_lock_count = 0;
	blk->cb_lock_flags = 0;
	memset(blk->cb_lock_stateid, 0, sizeof(blk->cb_lock_stateid));
	if (!preserve_escrow) {
		blk->cb_flags &= ~CHUNK_BLOCK_ESCROW;
		memset(blk->cb_lock_escrow_id, 0,
		       sizeof(blk->cb_lock_escrow_id));
	}
}

static bool chunk_escrow_id_is_zero(const escrow_id4 id)
{
	static const uint8_t zero[sizeof(escrow_id4)];

	return memcmp(id, zero, sizeof(zero)) == 0;
}

static bool chunk_mds_control_session(const struct compound *compound)
{
	return compound->c_nfs4_client &&
	       (compound->c_nfs4_client->nc_exchgid_flags &
		EXCHGID4_FLAG_USE_PNFS_MDS);
}

static nfsstat4 chunk_mds_epoch_check(const struct compound *compound,
				      uint64_t requested)
{
	struct chunk_mds_epoch epoch;

	if (chunk_mds_epoch_load(compound->c_server_state->ss_state_dir,
				 &epoch) != 0 ||
	    epoch.epoch != requested || epoch.expires_at_ns == 0 ||
	    reffs_now_ns() >= epoch.expires_at_ns)
		return NFS4ERR_STALE_MDS_EPOCH;

	return NFS4_OK;
}

static bool chunk_escrow_matches(const struct chunk_block *blk, uint64_t offset,
				 uint32_t count, const escrow_id4 id)
{
	return blk &&
	       (blk->cb_flags & (CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW)) ==
		       (CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW) &&
	       blk->cb_lock_client_id == CHUNK_GUARD_CLIENT_ID_MDS &&
	       blk->cb_lock_cohort_id == 0 && blk->cb_lock_owner_id == 0 &&
	       chunk_lock_range_equal(blk, offset, count) &&
	       memcmp(blk->cb_lock_escrow_id, id,
		      sizeof(blk->cb_lock_escrow_id)) == 0;
}

static void chunk_escrow_restore_install(struct chunk_store *cs,
					 uint64_t offset, uint32_t count,
					 const struct chunk_block *saved,
					 const uint8_t *created)
{
	for (uint32_t i = 0; i < count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, offset + i);

		if (blk)
			*blk = created[i] ?
				       (struct chunk_block){
					       .cb_state = CHUNK_STATE_EMPTY,
				       } :
				       saved[i];
	}
	cs->cs_dirty = true;
}

uint32_t nfs4_op_chunk_lock(struct compound *compound)
{
	CHUNK_LOCK4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_lock);
	CHUNK_LOCK4res *res = NFS4_OP_RES_SETUP(compound, opchunk_lock);
	nfsstat4 *status = &res->clr_status;
	uint32_t flags = args->cla_flags;
	struct chunk_store *cs;
	struct chunk_block *saved;
	uint8_t *created;
	uint8_t stateid[CHUNK_LOCK_STATEID_SIZE];

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}
	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (chunk_cid_is_reserved(args->cla_owner.co_client_id)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_lifecycle_check_range(args->cla_offset, args->cla_count) !=
	    NFS4_OK) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if ((flags & ~(CHUNK_LOCK_FLAGS_ADOPT | CHUNK_LOCK_FLAGS_TAKEOVER)) ||
	    ((flags & CHUNK_LOCK_FLAGS_ADOPT) && !args->cla_adopt.cla_adopt) ||
	    (!(flags & CHUNK_LOCK_FLAGS_ADOPT) && args->cla_adopt.cla_adopt) ||
	    ((flags & CHUNK_LOCK_FLAGS_ADOPT) &&
	     (flags & CHUNK_LOCK_FLAGS_TAKEOVER))) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (flags != 0) {
		if (flags & CHUNK_LOCK_FLAGS_TAKEOVER) {
			/* Live-client designation is not implemented yet. */
			*status = NFS4ERR_NOTSUPP;
			return 0;
		}
		if (chunk_escrow_id_is_zero(
			    args->cla_adopt.chunk_lock_adopt4_u.cla_escrow_id)) {
			*status = NFS4ERR_INVAL;
			return 0;
		}
	}

	*status = chunk_check_trusted_stateid(compound, &args->cla_stateid,
					      args->cla_owner.co_client_id,
					      true);
	if (*status != NFS4_OK)
		return 0;
	*status = chunk_lock_response_preflight(compound, OP_CHUNK_LOCK);
	if (*status != NFS4_OK)
		return 0;

	saved = calloc(args->cla_count, sizeof(*saved));
	created = calloc(args->cla_count, sizeof(*created));
	if (!saved || !created) {
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	chunk_lock_pack_stateid(stateid, &args->cla_stateid);
	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	cs = chunk_store_get(compound->c_inode,
			     compound->c_server_state->ss_state_dir);
	if (!cs) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}
	if ((flags & CHUNK_LOCK_FLAGS_ADOPT) &&
	    chunk_store_refresh_escrows(cs) != 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}
	if ((flags & CHUNK_LOCK_FLAGS_ADOPT) &&
	    !chunk_store_has_escrow(
		    cs, args->cla_offset, args->cla_count,
		    args->cla_adopt.chunk_lock_adopt4_u.cla_escrow_id)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_NO_ADOPTABLE_LOCK;
		return 0;
	}
	for (uint32_t i = 0; i < args->cla_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, args->cla_offset + i);

		if (flags & CHUNK_LOCK_FLAGS_ADOPT) {
			if (!chunk_escrow_matches(
				    blk, args->cla_offset, args->cla_count,
				    args->cla_adopt.chunk_lock_adopt4_u
					    .cla_escrow_id)) {
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				free(saved);
				free(created);
				*status = NFS4ERR_NO_ADOPTABLE_LOCK;
				return 0;
			}
			continue;
		}
		if (!blk)
			continue;
		if (!(blk->cb_flags & CHUNK_BLOCK_LOCKED))
			continue;
		if (!chunk_lock_owner_equal(blk, &args->cla_owner) ||
		    !chunk_lock_range_equal(blk, args->cla_offset,
					    args->cla_count) ||
		    !chunk_lock_stateid_equal(blk, &args->cla_stateid)) {
			res->CHUNK_LOCK4res_u.clr_owner = (chunk_owner4){
				.co_cohort_id = blk->cb_lock_cohort_id,
				.co_client_id = blk->cb_lock_client_id,
				.co_id = blk->cb_lock_owner_id,
			};
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			free(saved);
			free(created);
			*status = NFS4ERR_CHUNK_LOCKED;
			return 0;
		}
	}

	for (uint32_t i = 0; i < args->cla_count; i++) {
		uint64_t off = args->cla_offset + i;
		struct chunk_block *blk = chunk_store_lookup_any(cs, off);

		if (!blk) {
			struct chunk_block empty = {
				.cb_state = CHUNK_STATE_EMPTY
			};

			if (chunk_store_write(cs, off, &empty) != 0) {
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				free(saved);
				free(created);
				*status = NFS4ERR_SERVERFAULT;
				return 0;
			}
			blk = chunk_store_lookup_any(cs, off);
			created[i] = 1;
		}
		saved[i] = *blk;
		if (flags & CHUNK_LOCK_FLAGS_ADOPT) {
			blk->cb_flags &= ~CHUNK_BLOCK_ESCROW;
			blk->cb_lock_cohort_id = args->cla_owner.co_cohort_id;
			blk->cb_lock_client_id = args->cla_owner.co_client_id;
			blk->cb_lock_owner_id = args->cla_owner.co_id;
			blk->cb_lock_offset = args->cla_offset;
			blk->cb_lock_count = args->cla_count;
			blk->cb_lock_flags = 0;
			blk->cb_writer_clientid =
				compound->c_nfs4_client ?
					nfs4_client_to_client(
						compound->c_nfs4_client)
						->c_id :
					0;
			chunk_lock_pack_stateid(blk->cb_lock_stateid,
						&args->cla_stateid);
			cs->cs_dirty = true;
			continue;
		}
		if (blk->cb_flags & CHUNK_BLOCK_LOCKED)
			continue;
		blk->cb_flags |= CHUNK_BLOCK_LOCKED;
		blk->cb_lock_cohort_id = args->cla_owner.co_cohort_id;
		blk->cb_lock_client_id = args->cla_owner.co_client_id;
		blk->cb_lock_owner_id = args->cla_owner.co_id;
		blk->cb_lock_offset = args->cla_offset;
		blk->cb_lock_count = args->cla_count;
		blk->cb_lock_flags = flags;
		memcpy(blk->cb_lock_stateid, stateid, sizeof(stateid));
		memset(blk->cb_lock_escrow_id, 0,
		       sizeof(blk->cb_lock_escrow_id));
		cs->cs_dirty = true;
	}

	bool renamed = false;
	if (chunk_test_persist_failure(compound->c_server_state) ||
	    chunk_store_persist_outcome(
		    cs, compound->c_server_state->ss_state_dir,
		    compound->c_inode->i_ino, &renamed) != 0) {
		for (uint32_t i = 0; !renamed && i < args->cla_count; i++) {
			struct chunk_block *blk = chunk_store_lookup_any(
				cs, args->cla_offset + i);
			if (blk)
				*blk = created[i] ?
					       (struct chunk_block){
						       .cb_state =
							       CHUNK_STATE_EMPTY
					       } :
					       saved[i];
		}
		cs->cs_dirty = true;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
	free(saved);
	free(created);

	*status = NFS4_OK;

	return 0;
}

/*
 * OP_CHUNK_REPAIRED -- client tells the MDS that an EC repair landed
 * on a previously REPAIR-flagged mirror.  The MDS clears
 * FFV2_DS_FLAGS_REPAIR on every flagged mirror covered by the
 * requested range and persists the layout segments so the cleared
 * state survives an MDS restart.
 *
 * Validation rules:
 *   1. current FH set                 -> NFS4ERR_NOFILEHANDLE
 *   2. current FH is a regular file   -> NFS4ERR_INVAL
 *   3. cpa_owner.co_client_id not reserved -> NFS4ERR_INVAL
 *   4. inode has i_layout_segments    -> NFS4ERR_INVAL
 *   5. (idempotent) no mirror is FFV2_DS_FLAGS_REPAIR-flagged ->
 *      NFS4_OK with no state change.  Covers the crash-recovery
 *      retry case where the client re-issues the op after the MDS
 *      already persisted the clear.
 *
 * cs_repair_completed bumps by the COUNT of mirrors actually
 * cleared (per Open Question 4 answer 2026-06-09: per-mirror, not
 * per-call).  An idempotent retry that clears zero mirrors does
 * not bump the counter.
 *
 * The stateid is validated against the trusted stateid table and the
 * owner client identity before any layout flags are changed.  This
 * keeps a stale or unrelated repair actor from clearing repair state.
 *
 * For a non-empty range, every block must be a committed block
 * quarantined by CHUNK_ERROR.  The handler clears those quarantine
 * flags before clearing the layout repair markers.  A zero-count call
 * retains the prototype's idempotent whole-layout behavior.
 */
uint32_t nfs4_op_chunk_repaired(struct compound *compound)
{
	CHUNK_REPAIRED4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_repair);
	CHUNK_REPAIRED4res *res = NFS4_OP_RES_SETUP(compound, opchunk_repair);
	nfsstat4 *status = &res->cpr_status;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	if (chunk_cid_is_reserved(args->cpa_owner.co_client_id)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	nfsstat4 stid_err =
		chunk_check_trusted_stateid(compound, &args->cpa_stateid,
					    args->cpa_owner.co_client_id, true);

	if (stid_err != NFS4_OK) {
		*status = stid_err;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	struct layout_segments *lss = compound->c_inode->i_layout_segments;

	if (!lss || lss->lss_count == 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_INVAL;
		return 0;
	}

	struct chunk_store *cs = compound->c_inode->i_chunk_store;
	uint32_t cleared_chunks = 0;
	bool response_checked = false;

	if (args->cpa_count > 0) {
		if (chunk_lifecycle_check_range(args->cpa_offset,
						args->cpa_count) != NFS4_OK) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_INVAL;
			return 0;
		}
		*status = chunk_existing_store_locked(compound, &cs);
		if (*status != NFS4_OK) {
			if (*status == NFS4ERR_NOENT)
				*status = NFS4ERR_INVAL;
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			return 0;
		}

		for (uint32_t i = 0; i < args->cpa_count; i++) {
			struct chunk_block *blk =
				chunk_store_lookup(cs, args->cpa_offset + i);

			if (!blk || blk->cb_state != CHUNK_STATE_COMMITTED ||
			    !(blk->cb_flags & CHUNK_BLOCK_ERROR)) {
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				*status = NFS4ERR_INVAL;
				return 0;
			}
		}
		*status = chunk_repair_status_response_preflight(
			compound, OP_CHUNK_REPAIRED);
		if (*status != NFS4_OK) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			return 0;
		}
		response_checked = true;

		for (uint32_t i = 0; i < args->cpa_count; i++) {
			struct chunk_block *blk =
				chunk_store_lookup(cs, args->cpa_offset + i);

			blk->cb_flags &= ~CHUNK_BLOCK_ERROR;
			cs->cs_dirty = true;
		}

		bool renamed = false;
		if (chunk_store_persist_outcome(
			    cs, compound->c_server_state->ss_state_dir,
			    compound->c_inode->i_ino, &renamed) != 0) {
			for (uint32_t i = 0; !renamed && i < args->cpa_count;
			     i++) {
				struct chunk_block *blk = chunk_store_lookup(
					cs, args->cpa_offset + i);
				blk->cb_flags |= CHUNK_BLOCK_ERROR;
			}
			cs->cs_dirty = true;
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_SERVERFAULT;
			return 0;
		}

		cleared_chunks = args->cpa_count;
	}
	if (!response_checked) {
		*status = chunk_repair_status_response_preflight(
			compound, OP_CHUNK_REPAIRED);
		if (*status != NFS4_OK) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			return 0;
		}
	}

	/*
	 * Demo cell shape is single-segment whole-file -- iterate every
	 * mirror in every segment and clear FFV2_DS_FLAGS_REPAIR.  The
	 * cleared count tells cs_repair_completed how much work
	 * actually happened (zero on idempotent retry, N on a real
	 * clear).
	 */
	uint32_t cleared = 0;

	for (uint32_t s = 0; s < lss->lss_count; s++) {
		struct layout_segment *seg = &lss->lss_segs[s];

		for (uint32_t f = 0; f < seg->ls_nfiles; f++) {
			struct layout_data_file *ldf = &seg->ls_files[f];

			if (ldf->ldf_flags & FFV2_DS_FLAGS_REPAIR) {
				ldf->ldf_flags &= ~FFV2_DS_FLAGS_REPAIR;
				cleared++;
			}
		}
	}

	if (cleared > 0) {
		/*
		 * Persist the cleared flag bits before returning NFS4_OK so
		 * the client can rely on the MDS-side state surviving a
		 * power loss after the reply.  A retry is idempotent because
		 * only flags that are still set contribute to the count.
		 */
		inode_sync_to_disk(compound->c_inode);

		if (compound->c_curr_sb)
			atomic_fetch_add_explicit(
				&compound->c_curr_sb->sb_chunk_stats
					 .cs_repair_completed,
				cleared, memory_order_relaxed);
	}

	if (cleared_chunks > 0 && compound->c_curr_sb)
		atomic_fetch_add_explicit(
			&compound->c_curr_sb->sb_chunk_stats.cs_repair_completed,
			cleared_chunks, memory_order_relaxed);

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	/* *status stays NFS4_OK (calloc'd default). */
	return 0;
}

uint32_t nfs4_op_chunk_rollback(struct compound *compound)
{
	CHUNK_ROLLBACK4args *args =
		NFS4_OP_ARG_SETUP(compound, opchunk_rollback);
	CHUNK_ROLLBACK4res *res = NFS4_OP_RES_SETUP(compound, opchunk_rollback);
	nfsstat4 *status = &res->crr_status;
	CHUNK_ROLLBACK4resok *resok =
		NFS4_OP_RESOK_SETUP(res, CHUNK_ROLLBACK4res_u, crr_resok4);

	if (compound->c_curr_sb)
		atomic_fetch_add_explicit(
			&compound->c_curr_sb->sb_chunk_stats.cs_rollback_invoked,
			1, memory_order_relaxed);

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	if (!compound->c_inode) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	uint32_t count = (uint32_t)args->cra_count;

	if (args->cra_chunks.cra_chunks_len == 0) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	*status = chunk_lifecycle_check_range(args->cra_offset, count);
	if (*status != NFS4_OK)
		return 0;
	*status = NFS4_OK;

	nfsstat4 bounds_err =
		chunk_lifecycle_check_bounds(args->cra_chunks.cra_chunks_len);

	if (bounds_err != NFS4_OK) {
		*status = bounds_err;
		return 0;
	}

	nfsstat4 stid_err = chunk_check_trusted_stateid(
		compound, &args->cra_stateid, CHUNK_GUARD_CLIENT_ID_NONE, true);

	if (stid_err != NFS4_OK) {
		*status = stid_err;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}

	struct chunk_store *cs;
	*status = chunk_existing_store_locked(compound, &cs);
	if (*status != NFS4_OK && *status != NFS4ERR_NOENT) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		return 0;
	}
	*status = NFS4_OK;

	/* COMMITTED repair rollback still needs retained-generation support. */
	uint32_t nowners = args->cra_chunks.cra_chunks_len;
	nfsstat4 size_err = chunk_lifecycle_response_preflight(
		compound, OP_CHUNK_ROLLBACK, nowners);

	if (size_err != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = size_err;
		return 0;
	}
	nfsstat4 *entry_status = calloc(nowners, sizeof(*entry_status));
	if (!entry_status) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	resok->crr_chunk_status.crr_chunk_status_val = entry_status;
	resok->crr_chunk_status.crr_chunk_status_len = nowners;
	struct rollback_change {
		uint64_t offset;
		enum chunk_state prior_state;
	};
	struct rollback_change *saved = cs ? calloc(nowners, sizeof(*saved)) :
					     NULL;
	if (cs && !saved) {
		free(entry_status);
		resok->crr_chunk_status.crr_chunk_status_val = NULL;
		resok->crr_chunk_status.crr_chunk_status_len = 0;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	uint32_t nsaved = 0;
	bool dirty_before = cs && cs->cs_dirty;

	for (uint32_t i = 0; i < nowners; i++) {
		chunk_owner4 *co = &args->cra_chunks.cra_chunks_val[i];
		uint64_t owner_offset;

		if (chunk_cid_is_reserved(co->co_client_id)) {
			entry_status[i] = NFS4ERR_INVAL;
			continue;
		}
		if (!cs) {
			entry_status[i] = NFS4ERR_NO_PREDECESSOR;
			continue;
		}
		if (chunk_lifecycle_owner_offset(cs, args->cra_offset, count,
						 co, &owner_offset) &&
		    chunk_lock_conflict(cs, owner_offset, 1, co->co_cohort_id,
					co->co_client_id, co->co_id)) {
			entry_status[i] = NFS4ERR_CHUNK_LOCKED;
			continue;
		}
		uint64_t changed_offset;
		enum chunk_state prior_state;
		int ret = chunk_store_rollback(cs, args->cra_offset, count,
					       co->co_cohort_id,
					       co->co_client_id, co->co_id,
					       &changed_offset, &prior_state);
		entry_status[i] = ret == 0	  ? NFS4_OK :
				  ret == -ENOTSUP ? NFS4ERR_NOTSUPP :
				  ret == -ENOENT  ? NFS4ERR_NO_PREDECESSOR :
						    NFS4ERR_INVAL;
		if (ret == 0) {
			saved[nsaved].offset = changed_offset;
			saved[nsaved].prior_state = prior_state;
			nsaved++;
		}
	}

	/* Persist all successful transitions before publishing their statuses. */
	bool renamed = false;
	if (nsaved && chunk_store_persist_outcome(
			      cs, compound->c_server_state->ss_state_dir,
			      compound->c_inode->i_ino, &renamed) != 0) {
		if (!renamed) {
			for (uint32_t i = nsaved; i > 0; i--)
				cs->cs_blocks[saved[i - 1].offset].cb_state =
					saved[i - 1].prior_state;
			cs->cs_dirty = dirty_before;
		}
		free(saved);
		free(entry_status);
		resok->crr_chunk_status.crr_chunk_status_val = NULL;
		resok->crr_chunk_status.crr_chunk_status_len = 0;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}
	free(saved);

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	chunk_write_verf(compound->c_server_state, resok->crr_writeverf);

	return 0;
}

uint32_t nfs4_op_chunk_unlock(struct compound *compound)
{
	CHUNK_UNLOCK4args *args = NFS4_OP_ARG_SETUP(compound, opchunk_unlock);
	CHUNK_UNLOCK4res *res = NFS4_OP_RES_SETUP(compound, opchunk_unlock);
	nfsstat4 *status = &res->cur_status;
	struct chunk_store *cs;
	struct chunk_block *saved;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}
	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (chunk_cid_is_reserved(args->cua_owner.co_client_id)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_lifecycle_check_range(args->cua_offset, args->cua_count) !=
	    NFS4_OK) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	*status = chunk_check_trusted_stateid(compound, &args->cua_stateid,
					      args->cua_owner.co_client_id,
					      true);
	if (*status != NFS4_OK)
		return 0;
	*status = chunk_lock_response_preflight(compound, OP_CHUNK_UNLOCK);
	if (*status != NFS4_OK)
		return 0;

	cs = compound->c_inode->i_chunk_store;
	if (!cs) {
		*status = NFS4_OK;
		return 0;
	}

	saved = calloc(args->cua_count, sizeof(*saved));
	if (!saved) {
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	for (uint32_t i = 0; i < args->cua_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, args->cua_offset + i);

		if (!blk || !(blk->cb_flags & CHUNK_BLOCK_LOCKED))
			continue;
		if (!chunk_lock_owner_equal(blk, &args->cua_owner) ||
		    !chunk_lock_range_equal(blk, args->cua_offset,
					    args->cua_count)) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			free(saved);
			*status = NFS4ERR_INVAL;
			return 0;
		}
	}

	for (uint32_t i = 0; i < args->cua_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, args->cua_offset + i);

		if (!blk || !(blk->cb_flags & CHUNK_BLOCK_LOCKED))
			continue;
		saved[i] = *blk;
		chunk_lock_clear(blk);
		cs->cs_dirty = true;
	}

	bool renamed = false;
	if (chunk_store_persist_outcome(
		    cs, compound->c_server_state->ss_state_dir,
		    compound->c_inode->i_ino, &renamed) != 0) {
		for (uint32_t i = 0; !renamed && i < args->cua_count; i++) {
			struct chunk_block *blk = chunk_store_lookup_any(
				cs, args->cua_offset + i);
			if (saved[i].cb_flags & CHUNK_BLOCK_LOCKED)
				*blk = saved[i];
		}
		cs->cs_dirty = true;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
	free(saved);

	*status = NFS4_OK;

	return 0;
}

/* ------------------------------------------------------------------ */
/* Server-wide rollback for a dying writer                             */
/* ------------------------------------------------------------------ */

/*
 * Two-pass collection of inodes that may carry orphan chunks for a
 * dying writer.  Pass 1 (under rcu_read_lock, in the callback) takes
 * inode_active_get_rcu refs and records inode pointers.  Pass 2
 * (outside rcu) drops the lock and per-inode locks i_attr_mutex,
 * sweeps the chunk_store, persists, releases.
 *
 * The collection buffer grows in increments outside RCU; the
 * callback under RCU only appends to a pre-sized region and signals
 * "buffer full" to the caller so the caller can grow + retry.  This
 * keeps the RCU read-side callback non-blocking.
 */

#define CHUNK_ROLLBACK_INITIAL_INODE_CAP 64
#define CHUNK_ROLLBACK_MAX_GROW_RETRIES 5 /* 64 -> 128 -> ... -> 2048 */

struct chunk_rollback_collect {
	struct inode **inodes; /* pre-sized buffer */
	uint32_t cap;
	uint32_t n;
	bool overflow; /* set if cap was reached during a pass */
};

static int chunk_rollback_collect_cb(struct inode *inode, void *arg)
{
	struct chunk_rollback_collect *ctx = arg;

	/*
	 * Quick filter: only collect inodes that already have a
	 * chunk_store.  Reading i_chunk_store without the i_attr_mutex
	 * is deliberate-loose: a stale NULL just means we skip an inode
	 * whose chunks pass-2 would re-discover under the lock anyway,
	 * which is the worst-case "missed sweep" -- and even that is
	 * a benign miss because the dying writer's session is already
	 * gone, so it cannot be issuing fresh CHUNK_WRITEs that would
	 * stick PENDING after this expiry.  Pass 2 always re-reads
	 * i_chunk_store under i_attr_mutex before doing real work, so
	 * a stale read here cannot cause incorrect rollback.  The
	 * non-NULL case is monotonic: a chunk_store, once attached to
	 * an inode by chunk_store_get (under i_attr_mutex), is not
	 * detached until inode_release; pass-2 sees the same pointer
	 * we recorded here.
	 */
	if (!inode->i_chunk_store)
		return 0;

	if (ctx->n >= ctx->cap) {
		ctx->overflow = true;
		return 1; /* signal "stop iterating; resize" */
	}

	/*
	 * Take the active ref BEFORE recording in the buffer.  A failed
	 * inode_active_get_rcu (inode is dying) returns 0 and never
	 * advances ctx->n, so pass 2 never sees a NULL slot.  This
	 * ordering is load-bearing -- a refactor that increments ctx->n
	 * before the get would either leak the slot or feed pass 2 a
	 * NULL pointer to dereference.
	 */
	if (!inode_active_get_rcu(inode))
		return 0; /* inode is being torn down -- skip */

	ctx->inodes[ctx->n++] = inode;
	return 0;
}

uint32_t chunk_rollback_for_client(uint64_t writer_clientid,
				   const char *state_dir)
{
	struct chunk_rollback_collect ctx = {
		.cap = CHUNK_ROLLBACK_INITIAL_INODE_CAP,
		.n = 0,
		.overflow = false,
	};

	ctx.inodes = calloc(ctx.cap, sizeof(*ctx.inodes));
	if (!ctx.inodes)
		return 0;

	/*
	 * Collect-and-grow loop.  reffs_fs_for_each_inode currently
	 * ignores the callback's non-zero return for early-stop; if
	 * the buffer fills, we still walk the rest under RCU but the
	 * callback short-circuits at the buffer-full check.  Until
	 * the FS layer supports a real early-stop, the safe shape is
	 * to size generously up front and re-walk if overflow occurred.
	 *
	 * Bounded by CHUNK_ROLLBACK_MAX_GROW_RETRIES so a pathological
	 * insert-storm during the walk cannot loop forever.  The cap
	 * (~2048 inodes-with-chunk-stores by the last grow) is generous
	 * relative to current bench scale; if it ever fires we want a
	 * loud TRACE and graceful give-up, not silent unboundedness.
	 */
	for (uint32_t retry = 0;; retry++) {
		ctx.n = 0;
		ctx.overflow = false;

		reffs_fs_for_each_inode(chunk_rollback_collect_cb, &ctx);

		if (!ctx.overflow)
			break;

		/* Complete RCU activation outside the read-side section. */
		for (uint32_t i = 0; i < ctx.n; i++) {
			inode_active_lru_pull(ctx.inodes[i]);
			inode_active_put(ctx.inodes[i]);
		}

		if (retry >= CHUNK_ROLLBACK_MAX_GROW_RETRIES) {
			TRACE("chunk_rollback_for_client: giving up after %u "
			      "grow retries (cap=%u, clientid=0x%" PRIx64 ")",
			      retry, ctx.cap, writer_clientid);
			free(ctx.inodes);
			return 0;
		}

		/* Grow + retry. */
		uint32_t new_cap = ctx.cap * 2;
		struct inode **nbuf =
			realloc(ctx.inodes, new_cap * sizeof(*ctx.inodes));

		if (!nbuf) {
			free(ctx.inodes);
			return 0;
		}
		ctx.inodes = nbuf;
		ctx.cap = new_cap;
		TRACE("chunk_rollback_for_client: grew inode buffer to %u "
		      "(retry %u, clientid=0x%" PRIx64 ")",
		      new_cap, retry + 1, writer_clientid);
	}

	/* Pass 2: outside RCU, do the real work per inode. */
	uint32_t total = 0;

	for (uint32_t i = 0; i < ctx.n; i++) {
		struct inode *inode = ctx.inodes[i];

		inode_active_lru_pull(inode);
		pthread_mutex_lock(&inode->i_attr_mutex);
		if (inode->i_chunk_store) {
			uint32_t n = chunk_store_rollback_for_client(
				inode->i_chunk_store, writer_clientid);
			if (n > 0) {
				total += n;
				if (state_dir)
					chunk_store_persist(
						inode->i_chunk_store, state_dir,
						inode->i_ino);
			}
		}
		pthread_mutex_unlock(&inode->i_attr_mutex);

		inode_active_put(inode);
	}

	free(ctx.inodes);

	if (total > 0)
		TRACE("chunk_rollback_for_client: clientid=0x%" PRIx64
		      " rolled back %u block(s) across %u inode(s)",
		      writer_clientid, total, ctx.n);

	return total;
}

/*
 * OP_CHUNK_WRITE_REPAIR -- write a reconstructed shard back to a DS
 * after EC-decode found the original missing or corrupt.  Mirrors the
 * CHUNK_WRITE payload contract (cwra_/cwa_ field-prefix differs but
 * the validation rules are identical -- see chunk_write_validate_
 * payload) and diverges from CHUNK_WRITE on two axes:
 *
 *   1. Stateid requirement.  All CHUNK operations reject special
 *      stateids (NFS4ERR_BAD_STATEID).  CHUNK_WRITE_REPAIR additionally
 *      requires the trust entry's iomode to be LAYOUTIOMODE4_RW
	 *      (NFS4ERR_ACCESS for a READ-only entry).
 *
 *   2. Concurrency control.  CHUNK_WRITE has a chunk-collision
 *      gate that rejects
 *      writes landing on a PENDING block owned by a different
 *      writer.  CHUNK_WRITE_REPAIR explicitly bypasses that gate
 *      because the layout-layer (FFV2_DS_FLAGS_REPAIR +
 *      iomode=RW trust entry) gates concurrency at a higher level:
 *      a repair client is the sole authorised writer for the slot
 *      while its repair-flagged layout is in effect.
 *
	 *      Tighter concurrency control inside the
 *      repair-write path itself is needed if the MDS ever issues a
 *      repair-flagged layout while a normal writer is mid-PENDING.
 *      The demo cells do not exercise that case (the MDS issues
 *      repair only when the mirror is known-missing data, not
 *      mid-write); the production scenario needs a synchronisation
 *      with the normal-writer path.
 *
 * Every touched block gets CHUNK_BLOCK_REPAIR_PROVENANCE set in
 * cb_flags -- purely informational (operator audit trail for "this
 * block was the result of an EC repair, not a normal write");
 * persisted via cbd_flags.
 *
	 * cs_repair_initiated is bumped once per call
 * counter; the stub also bumped it).  cs_repair_completed is the
 * MDS-side counter that the OP_CHUNK_REPAIRED handler bumps when a
	 * client tells the MDS the repair landed.
 */
static void chunk_repair_result_discard(CHUNK_WRITE_REPAIR4resok *resok)
{
	free(resok->cwrr_block_status.cwrr_block_status_val);
	free(resok->cwrr_owners.cwrr_owners_val);
	resok->cwrr_block_status.cwrr_block_status_val = NULL;
	resok->cwrr_block_status.cwrr_block_status_len = 0;
	resok->cwrr_owners.cwrr_owners_val = NULL;
	resok->cwrr_owners.cwrr_owners_len = 0;
}

uint32_t nfs4_op_chunk_write_repair(struct compound *compound)
{
	CHUNK_WRITE_REPAIR4args *args =
		NFS4_OP_ARG_SETUP(compound, opchunk_write_repair);
	CHUNK_WRITE_REPAIR4res *res =
		NFS4_OP_RES_SETUP(compound, opchunk_write_repair);
	nfsstat4 *status = &res->cwrr_status;
	CHUNK_WRITE_REPAIR4resok *resok =
		NFS4_OP_RESOK_SETUP(res, CHUNK_WRITE_REPAIR4res_u, cwrr_resok4);

	uint32_t wire_algo;
	uint32_t nchunks;
	int64_t new_end;
	nfsstat4 vs = chunk_write_validate_payload(
		compound, args->cwra_chunk_size,
		args->cwra_chunks.cwra_chunks_val,
		args->cwra_chunks.cwra_chunks_len, args->cwra_client_id,
		args->cwra_checksums.cwra_checksums_val,
		args->cwra_checksums.cwra_checksums_len, "CHUNK_WRITE_REPAIR",
		false, &wire_algo, &nchunks);

	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}
	vs = chunk_validate_co_ids(args->cwra_co_ids.cwra_co_ids_val,
				   args->cwra_co_ids.cwra_co_ids_len, nchunks);
	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}
	vs = chunk_write_validate_extent(args->cwra_offset,
					 args->cwra_chunk_size,
					 args->cwra_chunks.cwra_chunks_len,
					 nchunks, &new_end);
	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}

	uint32_t chunk_size = args->cwra_chunk_size;
	uint32_t total_data = args->cwra_chunks.cwra_chunks_len;
	uint32_t nchecksums = args->cwra_checksums.cwra_checksums_len;

	/*
	 * Repair MUST use a real layout stateid -- special
	 * stateids do not carry authorisation for a repair-write.
	 */
	if (stateid4_is_special(&args->cwra_stateid)) {
		*status = NFS4ERR_BAD_STATEID;
		return 0;
	}

	nfsstat4 trust_err = chunk_check_trusted_stateid(
		compound, &args->cwra_stateid, args->cwra_client_id, true);

	if (trust_err != NFS4_OK) {
		*status = trust_err;
		return 0;
	}
	vs = chunk_write_response_preflight(compound, nchunks, true);
	if (vs != NFS4_OK) {
		*status = vs;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (compound->c_curr_sb)
		atomic_fetch_add_explicit(
			&compound->c_curr_sb->sb_chunk_stats.cs_repair_initiated,
			1, memory_order_relaxed);

	struct chunk_store *cs = chunk_store_get(
		compound->c_inode, compound->c_server_state->ss_state_dir);

	if (!cs) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	if (cs->cs_chunk_size && cs->cs_chunk_size != chunk_size) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_INVAL;
		return 0;
	}

	for (uint32_t i = 0; i < nchunks; i++) {
		struct chunk_block *conflict = chunk_lock_conflict(
			cs, args->cwra_offset + i, 1, args->cwra_cohort_id,
			args->cwra_client_id,
			args->cwra_co_ids.cwra_co_ids_val[i]);

		if (conflict) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_CHUNK_LOCKED;
			return 0;
		}
	}
	/*
	 * Per-file algorithm consistency -- same rule as CHUNK_WRITE:
	 * the first write on a file establishes the checksum algorithm;
	 * later writes (including repair-writes) must match it.  An
	 * incoming repair-write with a different algorithm is a wire-
	 * level inconsistency and gets NFS4ERR_INVAL.
	 */
	if (nchecksums > 0 && cs->cs_checksum_algorithm != 0 &&
	    cs->cs_checksum_algorithm != wire_algo) {
		TRACE("CHUNK_WRITE_REPAIR: per-file algorithm mismatch "
		      "(file=%u wire=%u)",
		      cs->cs_checksum_algorithm, wire_algo);
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_store_reserve(cs, args->cwra_offset + nchunks - 1) != 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	resok->cwrr_block_status.cwrr_block_status_val =
		calloc(nchunks, sizeof(nfsstat4));
	resok->cwrr_owners.cwrr_owners_val =
		calloc(nchunks, sizeof(chunk_owner4));
	if (!resok->cwrr_block_status.cwrr_block_status_val ||
	    !resok->cwrr_owners.cwrr_owners_val) {
		chunk_repair_result_discard(resok);
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_DELAY;
		return 0;
	}
	resok->cwrr_block_status.cwrr_block_status_len = nchunks;
	resok->cwrr_owners.cwrr_owners_len = nchunks;
	/*
	 * CHUNK_WRITE's guarded-CAS and PENDING-collision gates are
	 * deliberately bypassed here -- see header comment for why.
	 */

	pthread_rwlock_wrlock(&compound->c_inode->i_db_rwlock);
	if (!compound->c_inode->i_db) {
		int alloc_error = 0;

		compound->c_inode->i_db = data_block_alloc_with_error(
			compound->c_inode, args->cwra_chunks.cwra_chunks_val,
			args->cwra_chunks.cwra_chunks_len,
			(off_t)args->cwra_offset * chunk_size, &alloc_error);
		if (!compound->c_inode->i_db) {
			chunk_repair_result_discard(resok);
			pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = chunk_data_alloc_status(alloc_error);
			return 0;
		}
	} else {
		ssize_t wret =
			data_block_write(compound->c_inode->i_db,
					 args->cwra_chunks.cwra_chunks_val,
					 args->cwra_chunks.cwra_chunks_len,
					 (off_t)args->cwra_offset * chunk_size);

		if (wret != (ssize_t)args->cwra_chunks.cwra_chunks_len) {
			chunk_repair_result_discard(resok);
			pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_IO;
			return 0;
		}
	}

	if (new_end > compound->c_inode->i_size)
		compound->c_inode->i_size = new_end;

	pthread_rwlock_unlock(&compound->c_inode->i_db_rwlock);
	/* A failed first backend write must not pin this file's geometry or
	 * checksum policy before any block has been accepted. */
	if (nchecksums > 0 && cs->cs_checksum_algorithm == 0) {
		cs->cs_checksum_algorithm = wire_algo;
		cs->cs_dirty = true;
	}
	if (cs->cs_chunk_size == 0)
		cs->cs_chunk_size = chunk_size;

	for (uint32_t i = 0; i < nchunks; i++) {
		uint32_t blk_size = chunk_size;

		if (i == nchunks - 1 && total_data % chunk_size != 0)
			blk_size = total_data % chunk_size;

		uint32_t blk_csum_algo = CHECKSUM_ALG_NONE;
		uint32_t blk_csum_len = 0;
		uint8_t blk_csum_value[CHUNK_VALUE_MAX] = { 0 };
		/*
		 * The block this repair supersedes, if any -- needed only
		 * to advance the generation counter.  There is no CAS on
		 * this path: the guarded-CAS and PENDING-collision gates
		 * are deliberately bypassed for repair (see the note above
		 * this handler).  Bumping the generation anyway is
		 * deliberate -- the bytes changed, so any concurrent RMW
		 * writer's captured guard must stop being valid.
		 */
		const struct chunk_block *old_blk =
			chunk_store_lookup(cs, args->cwra_offset + i);
		const struct chunk_block *lock_blk =
			chunk_store_lookup_any(cs, args->cwra_offset + i);

		if (i < nchecksums) {
			const checksum4 *cs4 =
				&args->cwra_checksums.cwra_checksums_val[i];

			blk_csum_algo = cs4->cs_algorithm;
			blk_csum_len = cs4->cs_value.cs_value_len;
			if (blk_csum_len > sizeof(blk_csum_value))
				blk_csum_len = sizeof(blk_csum_value);
			memcpy(blk_csum_value, cs4->cs_value.cs_value_val,
			       blk_csum_len);
		}

		struct chunk_block blk = {
			.cb_state = CHUNK_STATE_PENDING,
			.cb_flags = CHUNK_BLOCK_REPAIR_PROVENANCE,
			/* Server-owned counter; see the CHUNK_WRITE note. */
			.cb_gen_id = old_blk ? old_blk->cb_gen_id + 1 : 0,
			.cb_cohort_id = args->cwra_cohort_id,
			.cb_client_id = args->cwra_client_id,
			.cb_owner_id = args->cwra_co_ids.cwra_co_ids_val[i],
			.cb_payload_id = args->cwra_payload_id,
			.cb_checksum_algorithm = blk_csum_algo,
			.cb_checksum_len = blk_csum_len,
			.cb_chunk_size = blk_size,
			.cb_writer_clientid =
				compound->c_nfs4_client ?
					nfs4_client_to_client(
						compound->c_nfs4_client)
						->c_id :
					0,
		};

		memcpy(blk.cb_checksum_value, blk_csum_value,
		       sizeof(blk.cb_checksum_value));
		if (lock_blk && (lock_blk->cb_flags & CHUNK_BLOCK_LOCKED)) {
			blk.cb_flags |= CHUNK_BLOCK_LOCKED;
			blk.cb_lock_cohort_id = lock_blk->cb_lock_cohort_id;
			blk.cb_lock_client_id = lock_blk->cb_lock_client_id;
			blk.cb_lock_owner_id = lock_blk->cb_lock_owner_id;
			blk.cb_lock_offset = lock_blk->cb_lock_offset;
			blk.cb_lock_count = lock_blk->cb_lock_count;
			blk.cb_lock_flags = lock_blk->cb_lock_flags;
			memcpy(blk.cb_lock_stateid, lock_blk->cb_lock_stateid,
			       sizeof(blk.cb_lock_stateid));
			memcpy(blk.cb_lock_escrow_id,
			       lock_blk->cb_lock_escrow_id,
			       sizeof(blk.cb_lock_escrow_id));
		}

		if (chunk_store_write(cs, args->cwra_offset + i, &blk) < 0) {
			chunk_repair_result_discard(resok);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_DELAY;
			return 0;
		}
		resok->cwrr_owners.cwrr_owners_val[i] = (chunk_owner4){
			.co_cohort_id = args->cwra_cohort_id,
			.co_client_id = args->cwra_client_id,
			.co_id = args->cwra_co_ids.cwra_co_ids_val[i],
		};
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);

	resok->cwrr_count = nchunks;
	resok->cwrr_committed = (args->cwra_stable == FILE_SYNC4) ? FILE_SYNC4 :
								    UNSTABLE4;
	chunk_write_verf(compound->c_server_state, resok->cwrr_writeverf);

	return 0;
}

uint32_t nfs4_op_chunk_escrow_install(struct compound *compound)
{
	CHUNK_ESCROW_INSTALL4args *args =
		NFS4_OP_ARG_SETUP(compound, opchunk_escrow_install);
	CHUNK_ESCROW_INSTALL4res *res =
		NFS4_OP_RES_SETUP(compound, opchunk_escrow_install);
	nfsstat4 *status = &res->ceir_status;
	struct chunk_store *cs;
	struct chunk_block *saved;
	uint8_t *created;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}
	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (!chunk_mds_control_session(compound)) {
		*status = NFS4ERR_PERM;
		return 0;
	}
	if (chunk_lifecycle_check_range(args->ceia_offset, args->ceia_count) !=
		    NFS4_OK ||
	    chunk_escrow_id_is_zero(args->ceia_escrow_id)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	*status = chunk_mds_epoch_check(compound, args->ceia_mds_epoch);
	if (*status != NFS4_OK)
		return 0;
	*status = chunk_lock_response_preflight(compound,
						OP_CHUNK_ESCROW_INSTALL);
	if (*status != NFS4_OK)
		return 0;

	saved = calloc(args->ceia_count, sizeof(*saved));
	created = calloc(args->ceia_count, sizeof(*created));
	if (!saved || !created) {
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	cs = chunk_store_get(compound->c_inode,
			     compound->c_server_state->ss_state_dir);
	if (!cs) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	for (uint32_t i = 0; i < args->ceia_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, args->ceia_offset + i);

		if (!blk || !(blk->cb_flags & CHUNK_BLOCK_LOCKED))
			continue;
		if (!chunk_escrow_matches(blk, args->ceia_offset,
					  args->ceia_count,
					  args->ceia_escrow_id)) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			free(saved);
			free(created);
			*status = NFS4ERR_CHUNK_LOCKED;
			return 0;
		}
	}

	for (uint32_t i = 0; i < args->ceia_count; i++) {
		uint64_t off = args->ceia_offset + i;
		struct chunk_block *blk = chunk_store_lookup_any(cs, off);

		if (!blk) {
			struct chunk_block empty = {
				.cb_state = CHUNK_STATE_EMPTY,
			};

			if (chunk_store_write(cs, off, &empty) != 0) {
				chunk_escrow_restore_install(cs,
							     args->ceia_offset,
							     i, saved, created);
				pthread_mutex_unlock(
					&compound->c_inode->i_attr_mutex);
				free(saved);
				free(created);
				*status = NFS4ERR_SERVERFAULT;
				return 0;
			}
			blk = chunk_store_lookup_any(cs, off);
			created[i] = 1;
		}
		if (chunk_store_touch(cs, off) != 0) {
			chunk_escrow_restore_install(cs, args->ceia_offset, i,
						     saved, created);
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			free(saved);
			free(created);
			*status = NFS4ERR_SERVERFAULT;
			return 0;
		}
		saved[i] = *blk;
		if (chunk_escrow_matches(blk, args->ceia_offset,
					 args->ceia_count,
					 args->ceia_escrow_id))
			continue;
		blk->cb_flags |= CHUNK_BLOCK_LOCKED | CHUNK_BLOCK_ESCROW;
		blk->cb_lock_cohort_id = 0;
		blk->cb_lock_client_id = CHUNK_GUARD_CLIENT_ID_MDS;
		blk->cb_lock_owner_id = 0;
		blk->cb_lock_offset = args->ceia_offset;
		blk->cb_lock_count = args->ceia_count;
		blk->cb_lock_flags = 0;
		memset(blk->cb_lock_stateid, 0, sizeof(blk->cb_lock_stateid));
		memcpy(blk->cb_lock_escrow_id, args->ceia_escrow_id,
		       sizeof(blk->cb_lock_escrow_id));
		cs->cs_dirty = true;
	}

	bool renamed = false;
	if (chunk_test_persist_failure(compound->c_server_state) ||
	    chunk_store_persist_outcome(
		    cs, compound->c_server_state->ss_state_dir,
		    compound->c_inode->i_ino, &renamed) != 0) {
		if (!renamed)
			chunk_escrow_restore_install(cs, args->ceia_offset,
						     args->ceia_count, saved,
						     created);
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		free(created);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
	free(saved);
	free(created);
	memcpy(res->CHUNK_ESCROW_INSTALL4res_u.ceir_escrow_id,
	       args->ceia_escrow_id, sizeof(args->ceia_escrow_id));

	*status = NFS4_OK;

	return 0;
}

uint32_t nfs4_op_chunk_escrow_release(struct compound *compound)
{
	CHUNK_ESCROW_RELEASE4args *args =
		NFS4_OP_ARG_SETUP(compound, opchunk_escrow_release);
	CHUNK_ESCROW_RELEASE4res *res =
		NFS4_OP_RES_SETUP(compound, opchunk_escrow_release);
	nfsstat4 *status = &res->cerr_status;
	struct chunk_store *cs;
	struct chunk_block *saved;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}
	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (!chunk_mds_control_session(compound)) {
		*status = NFS4ERR_PERM;
		return 0;
	}
	if (chunk_lifecycle_check_range(args->cera_offset, args->cera_count) !=
	    NFS4_OK) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	*status = chunk_mds_epoch_check(compound, args->cera_mds_epoch);
	if (*status != NFS4_OK)
		return 0;

	cs = compound->c_inode->i_chunk_store;
	if (!cs) {
		*status = NFS4ERR_STALE_ESCROW;
		return 0;
	}
	*status = chunk_lock_response_preflight(compound,
						OP_CHUNK_ESCROW_RELEASE);
	if (*status != NFS4_OK)
		return 0;
	saved = calloc(args->cera_count, sizeof(*saved));
	if (!saved) {
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (chunk_store_refresh_escrows(cs) != 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}
	if (!chunk_store_has_escrow(cs, args->cera_offset, args->cera_count,
				    args->cera_escrow_id)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		*status = NFS4ERR_STALE_ESCROW;
		return 0;
	}
	for (uint32_t i = 0; i < args->cera_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, args->cera_offset + i);

		if (!chunk_escrow_matches(blk, args->cera_offset,
					  args->cera_count,
					  args->cera_escrow_id)) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			free(saved);
			*status = NFS4ERR_STALE_ESCROW;
			return 0;
		}
	}
	for (uint32_t i = 0; i < args->cera_count; i++) {
		struct chunk_block *blk =
			chunk_store_lookup_any(cs, args->cera_offset + i);

		saved[i] = *blk;
		chunk_lock_clear(blk);
		cs->cs_dirty = true;
	}
	bool renamed = false;
	if (chunk_test_persist_failure(compound->c_server_state) ||
	    chunk_store_persist_outcome(
		    cs, compound->c_server_state->ss_state_dir,
		    compound->c_inode->i_ino, &renamed) != 0) {
		for (uint32_t i = 0; !renamed && i < args->cera_count; i++) {
			struct chunk_block *blk = chunk_store_lookup_any(
				cs, args->cera_offset + i);
			if (blk)
				*blk = saved[i];
		}
		cs->cs_dirty = true;
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		free(saved);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}
	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
	free(saved);

	*status = NFS4_OK;

	return 0;
}

uint32_t nfs4_op_chunk_escrow_enumerate(struct compound *compound)
{
	CHUNK_ESCROW_ENUMERATE4args *args =
		NFS4_OP_ARG_SETUP(compound, opchunk_escrow_enumerate);
	CHUNK_ESCROW_ENUMERATE4res *res =
		NFS4_OP_RES_SETUP(compound, opchunk_escrow_enumerate);
	nfsstat4 *status = &res->ceer_status;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}
	if (!compound->c_inode || !S_ISREG(compound->c_inode->i_mode)) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	if (chunk_op_on_non_chunked(compound)) {
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	if (!chunk_mds_control_session(compound)) {
		*status = NFS4ERR_PERM;
		return 0;
	}
	if (chunk_lifecycle_check_range(args->ceea_offset, args->ceea_count) !=
	    NFS4_OK) {
		*status = NFS4ERR_INVAL;
		return 0;
	}
	*status = chunk_mds_epoch_check(compound, args->ceea_mds_epoch);
	if (*status != NFS4_OK)
		return 0;

	if (args->ceea_maxcount == 0) {
		CHUNK_ESCROW_ENUMERATE4resok *resok =
			&res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
		nfsstat4 size_err =
			chunk_escrow_enumerate_page_fits(compound, 0, false);

		if (size_err != NFS4_OK) {
			*status = size_err;
			return 0;
		}

		resok->ceer_eof = true;
		resok->ceer_cookie.ceer_cookie_len = 0;
		resok->ceer_cookie.ceer_cookie_val = NULL;
		resok->ceer_entries.ceer_entries_len = 0;
		resok->ceer_entries.ceer_entries_val = NULL;
		*status = NFS4_OK;
		return 0;
	}
	if (args->ceea_maxcount > CHUNK_ESCROW_ENUMERATE_MAX4) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	/*
	 * The cookie is deliberately process-bound.  Its verifier includes
	 * server_boot_seq() and the current escrow-range set, so a restart or
	 * any change to the enumerated range set invalidates an in-flight walk.
	 */
	struct {
		uint64_t verifier;
		uint64_t position;
	} cookie = { 0 };
	bool has_cookie = args->ceea_cookie.ceea_cookie_len != 0;
	if (args->ceea_cookie.ceea_cookie_len != 0 &&
	    args->ceea_cookie.ceea_cookie_len != sizeof(cookie)) {
		*status = NFS4ERR_BAD_COOKIE;
		return 0;
	}
	if (args->ceea_cookie.ceea_cookie_len == sizeof(cookie))
		memcpy(&cookie, args->ceea_cookie.ceea_cookie_val,
		       sizeof(cookie));

	uint64_t scope_end = args->ceea_offset + args->ceea_count;
	if (scope_end < args->ceea_offset) {
		*status = NFS4ERR_INVAL;
		return 0;
	}

	pthread_mutex_lock(&compound->c_inode->i_attr_mutex);
	if (chunk_op_on_non_chunked_locked(compound)) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_NOTSUPP;
		return 0;
	}
	struct chunk_store *cs = chunk_store_get(
		compound->c_inode, compound->c_server_state->ss_state_dir);
	if (!cs || chunk_store_refresh_escrows(cs) != 0) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_SERVERFAULT;
		return 0;
	}

	uint64_t verifier = 1469598103934665603ULL ^
			    (uint64_t)server_boot_seq(compound->c_server_state);
	verifier ^= args->ceea_offset;
	verifier *= 1099511628211ULL;
	verifier ^= args->ceea_count;
	verifier *= 1099511628211ULL;
	for (uint32_t i = 0; i < cs->cs_nescrows; i++) {
		const struct chunk_escrow_range *range = &cs->cs_escrows[i];

		verifier ^= range->cer_offset;
		verifier *= 1099511628211ULL;
		verifier ^= range->cer_count;
		verifier *= 1099511628211ULL;
		for (size_t j = 0; j < sizeof(range->cer_id); j++) {
			verifier ^= range->cer_id[j];
			verifier *= 1099511628211ULL;
		}
	}
	if (has_cookie && cookie.verifier != verifier) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_BAD_COOKIE;
		return 0;
	}
	if (cookie.position > cs->cs_nescrows) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = NFS4ERR_BAD_COOKIE;
		return 0;
	}

	/* One extra match tells us whether the last permitted entry needs a
	 * continuation cookie.  Keep the scan bounded by maxcount + 1. */
	uint32_t available = 0;
	for (uint32_t i = (uint32_t)cookie.position; i < cs->cs_nescrows; i++) {
		const struct chunk_escrow_range *range = &cs->cs_escrows[i];

		if (range->cer_offset >= args->ceea_offset &&
		    range->cer_offset + range->cer_count <= scope_end)
			available++;
		if (available > args->ceea_maxcount)
			break;
	}
	uint32_t nentries = available < args->ceea_maxcount ?
				    available :
				    args->ceea_maxcount;
	nfsstat4 size_err = chunk_escrow_enumerate_page_fits(
		compound, nentries, available > nentries);
	if (size_err == NFS4ERR_REP_TOO_BIG && nentries) {
		uint32_t low = 1, high = nentries - 1, best = 0;

		/* Every shorter page has a continuation cookie.  Its fixed-size
		 * entries make the encoded size monotonic in this interval. */
		while (low <= high) {
			uint32_t mid = low + (high - low) / 2;
			nfsstat4 trial = chunk_escrow_enumerate_page_fits(
				compound, mid, true);

			if (trial == NFS4_OK) {
				best = mid;
				low = mid + 1;
			} else if (trial == NFS4ERR_REP_TOO_BIG) {
				high = mid - 1;
			} else {
				size_err = trial;
				break;
			}
		}
		if (best && size_err == NFS4ERR_REP_TOO_BIG) {
			nentries = best;
			size_err = NFS4_OK;
		}
	}
	if (size_err != NFS4_OK) {
		pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
		*status = size_err;
		return 0;
	}

	CHUNK_ESCROW_ENUMERATE4resok *resok =
		&res->CHUNK_ESCROW_ENUMERATE4res_u.ceer_resok4;
	resok->ceer_entries.ceer_entries_val = NULL;
	resok->ceer_entries.ceer_entries_len = 0;
	if (nentries) {
		resok->ceer_entries.ceer_entries_val =
			calloc(nentries,
			       sizeof(*resok->ceer_entries.ceer_entries_val));
		if (!resok->ceer_entries.ceer_entries_val) {
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_SERVERFAULT;
			return 0;
		}
	}

	uint32_t out = 0;
	uint32_t next = (uint32_t)cookie.position;
	for (; next < cs->cs_nescrows && out < nentries; next++) {
		const struct chunk_escrow_range *range = &cs->cs_escrows[next];

		if (range->cer_offset < args->ceea_offset ||
		    range->cer_offset + range->cer_count > scope_end)
			continue;
		resok->ceer_entries.ceer_entries_val[out].eee_offset =
			range->cer_offset;
		resok->ceer_entries.ceer_entries_val[out].eee_count =
			range->cer_count;
		memcpy(resok->ceer_entries.ceer_entries_val[out].eee_escrow_id,
		       range->cer_id, sizeof(range->cer_id));
		out++;
	}
	resok->ceer_entries.ceer_entries_len = out;
	bool more = false;
	for (uint32_t i = next; i < cs->cs_nescrows; i++) {
		const struct chunk_escrow_range *range = &cs->cs_escrows[i];

		if (range->cer_offset >= args->ceea_offset &&
		    range->cer_offset + range->cer_count <= scope_end) {
			more = true;
			break;
		}
	}
	resok->ceer_eof = !more;
	if (more) {
		cookie.verifier = verifier;
		cookie.position = next;
		resok->ceer_cookie.ceer_cookie_val = malloc(sizeof(cookie));
		if (!resok->ceer_cookie.ceer_cookie_val) {
			free(resok->ceer_entries.ceer_entries_val);
			resok->ceer_entries.ceer_entries_val = NULL;
			resok->ceer_entries.ceer_entries_len = 0;
			pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
			*status = NFS4ERR_SERVERFAULT;
			return 0;
		}
		memcpy(resok->ceer_cookie.ceer_cookie_val, &cookie,
		       sizeof(cookie));
		resok->ceer_cookie.ceer_cookie_len = sizeof(cookie);
	} else {
		resok->ceer_cookie.ceer_cookie_val = NULL;
		resok->ceer_cookie.ceer_cookie_len = 0;
	}

	pthread_mutex_unlock(&compound->c_inode->i_attr_mutex);
	*status = NFS4_OK;
	return 0;
}

uint32_t nfs4_op_chunk_escrow_takeover(struct compound *compound)
{
	CHUNK_ESCROW_TAKEOVER4res *res =
		NFS4_OP_RES_SETUP(compound, opchunk_escrow_takeover);
	nfsstat4 *status = &res->cetar_status;

	*status = NFS4ERR_NOTSUPP;

	return 0;
}
