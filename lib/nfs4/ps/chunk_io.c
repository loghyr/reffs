/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * NFSv4.2 CHUNK I/O for the EC demo client.
 *
 * Sends CHUNK_WRITE, CHUNK_READ, CHUNK_FINALIZE, CHUNK_COMMIT
 * compounds to data servers via NFSv4.2.  Each DS has its own
 * mds_session (reusing the compound builder infrastructure).
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nfsv42_xdr.h"
#include "ec_client.h"
#include "ffv2_status.h"
#include "chunk_result.h"
#include "nfs4/chunk_checksum.h"

/* ------------------------------------------------------------------ */
/* Per-process chunk-write identity                                    */
/*                                                                     */
/* Each writer process needs a UNIQUE cg_client_id so the server's     */
/* CAS-guard check (cwa_guard.cwg_check=TRUE) can distinguish writers. */
/* Pre-Option-C all writers hard-coded {cg_gen_id=1, cg_client_id=1}   */
/* which collapsed every block's "writer identity" to the same tuple   */
/* -- the guard CAS could not see cross-writer contention even when    */
/* it tried.                                                           */
/*                                                                     */
/* Derive cg_client_id from getpid() (with the two reserved sentinels  */
/* avoided per draft-haynes-nfsv4-flexfiles-v2 sec-chunk_guard_none /  */
/* sec-chunk_guard_mds: 0x00000000 and 0xFFFFFFFF respectively).       */
/*                                                                     */
/* cg_gen_id is NOT minted here.  The data server owns it: it stores   */
/* old+1 on every accepted CHUNK_WRITE and returns the current value   */
/* in cr_guard on CHUNK_READ.  A writer only ever echoes back the      */
/* generation it read, which is what makes the CAS a real check --     */
/* while the client picked the generation, it supplied both sides of   */
/* the server's comparison and the guard could not fail.               */
/* ------------------------------------------------------------------ */

/*
 * The CHUNK binding uses the metadata-server-assigned ffv2m_client_id.
 *
 * draft-haynes-nfsv4-flexfiles-v2: the writer identity belongs to the
 * metadata server.  It assigns it, publishes it to the client as the
 * layout's ffv2m_client_id, and registers the same value with each
 * data server as tsa_client_id; a data server rejects a CHUNK
 * operation presenting anything else with NFS4ERR_BAD_STATEID,
 * because a client presenting another writer's identity is
 * indistinguishable from one spoofing it.  Echo the assigned identity;
 * it is not the client's choice to make.
 *
 * Neither reserved sentinel is an assigned FFv2 writer identity.  Refuse
 * it before sending any CHUNK mutation rather than inventing a local one.
 */
static bool chunk_layout_client_id_valid(uint32_t layout_client_id)
{
	return layout_client_id != CHUNK_GUARD_CLIENT_ID_NONE &&
	       layout_client_id != CHUNK_GUARD_CLIENT_ID_MDS;
}

/* A transport-successful COMPOUND is not an operation receipt until its
 * ordered NFS result array and preceding operation statuses are validated. */
static nfs_resop4 *chunk_compound_result(struct mds_compound *mc,
					 nfs_opnum4 final_op)
{
	nfs_resop4 *ops = mc->mc_res.resarray.resarray_val;

	if (mc->mc_res.status != NFS4_OK ||
	    mc->mc_res.resarray.resarray_len != 3 || !ops ||
	    ops[0].resop != OP_SEQUENCE ||
	    ops[0].nfs_resop4_u.opsequence.sr_status != NFS4_OK ||
	    ops[1].resop != OP_PUTFH ||
	    ops[1].nfs_resop4_u.opputfh.status != NFS4_OK ||
	    ops[2].resop != final_op)
		return NULL;
	return &ops[2];
}

/* Ordinary v4.2 PASSTHROUGH receipts.  The caller owns mirror selection,
 * continuation, and any recovery after a partial operation. */
int ds_v42_plain_write_once(struct mds_session *ds, const uint8_t *fh,
			    uint32_t fh_len, const stateid4 *stateid,
			    uint64_t offset, const uint8_t *data, uint32_t len,
			    const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	nfs_resop4 *reply;
	int ret;

	if (!ds || !fh || !fh_len || fh_len > NFS4_FHSIZE || !stateid ||
	    !data || !len || offset > UINT64_MAX - (uint64_t)(len - 1))
		return -EINVAL;
	ret = mds_compound_init(&mc, 3, "plain_ds_write");
	if (ret)
		return ret;
	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;
	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot = mds_compound_add_op(&mc, OP_WRITE);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	WRITE4args *wa = &slot->nfs_argop4_u.opwrite;

	wa->stateid = *stateid;
	wa->offset = offset;
	wa->stable = FILE_SYNC4;
	wa->data.data_val = (char *)data;
	wa->data.data_len = len;
	ret = mds_compound_send_with_auth(&mc, ds, creds);
	if (ret)
		goto out;
	if (mc.mc_res.status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_len != 3 ||
	    !mc.mc_res.resarray.resarray_val ||
	    mc.mc_res.resarray.resarray_val[0].resop != OP_SEQUENCE ||
	    mc.mc_res.resarray.resarray_val[1].resop != OP_PUTFH ||
	    mc.mc_res.resarray.resarray_val[0]
			    .nfs_resop4_u.opsequence.sr_status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_val[1].nfs_resop4_u.opputfh.status !=
		    NFS4_OK ||
	    mc.mc_res.resarray.resarray_val[2].resop != OP_WRITE) {
		ret = -EPROTO;
		goto out;
	}
	reply = &mc.mc_res.resarray.resarray_val[2];
	if (reply->nfs_resop4_u.opwrite.status != NFS4_OK) {
		ret = -EREMOTEIO;
		goto out;
	}
	WRITE4resok *ok = &reply->nfs_resop4_u.opwrite.WRITE4res_u.resok4;

	ret = ok->count == len && ok->committed == FILE_SYNC4 ? 0 : -EIO;
out:
	mds_compound_fini(&mc);
	return ret;
}

int ds_v42_plain_read_once(struct mds_session *ds, const uint8_t *fh,
			   uint32_t fh_len, const stateid4 *stateid,
			   uint64_t offset, uint8_t *data, uint32_t len,
			   uint32_t *nread, bool *eof,
			   const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	nfs_resop4 *reply;
	int ret;

	if (!ds || !fh || !fh_len || fh_len > NFS4_FHSIZE || !stateid ||
	    !data || !len || !nread || !eof ||
	    offset > UINT64_MAX - (uint64_t)(len - 1))
		return -EINVAL;
	ret = mds_compound_init(&mc, 3, "plain_ds_read");
	if (ret)
		return ret;
	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;
	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot = mds_compound_add_op(&mc, OP_READ);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	READ4args *ra = &slot->nfs_argop4_u.opread;

	ra->stateid = *stateid;
	ra->offset = offset;
	ra->count = len;
	ret = mds_compound_send_with_auth(&mc, ds, creds);
	if (ret)
		goto out;
	if (mc.mc_res.status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_len != 3 ||
	    !mc.mc_res.resarray.resarray_val ||
	    mc.mc_res.resarray.resarray_val[0].resop != OP_SEQUENCE ||
	    mc.mc_res.resarray.resarray_val[1].resop != OP_PUTFH ||
	    mc.mc_res.resarray.resarray_val[0]
			    .nfs_resop4_u.opsequence.sr_status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_val[1].nfs_resop4_u.opputfh.status !=
		    NFS4_OK ||
	    mc.mc_res.resarray.resarray_val[2].resop != OP_READ) {
		ret = -EPROTO;
		goto out;
	}
	reply = &mc.mc_res.resarray.resarray_val[2];
	if (reply->nfs_resop4_u.opread.status != NFS4_OK) {
		ret = -EREMOTEIO;
		goto out;
	}
	READ4resok *ok = &reply->nfs_resop4_u.opread.READ4res_u.resok4;

	if (ok->data.data_len > len ||
	    (ok->data.data_len && !ok->data.data_val) ||
	    (ok->eof != FALSE && ok->eof != TRUE)) {
		ret = -EPROTO;
		goto out;
	}
	if (ok->data.data_len)
		memcpy(data, ok->data.data_val, ok->data.data_len);
	*nread = ok->data.data_len;
	*eof = ok->eof;
out:
	mds_compound_fini(&mc);
	return ret;
}

/*
 * A client-side generation counter used to live here and was written
 * into chunk_owner4.co_guard.cg_gen_id.  Removed: cg_gen_id is the
 * data server's per-chunk counter (draft sec-chunk_guard4), so a
 * writer choosing its own value made the compare-and-swap compare
 * against something the writer controlled.  Clients state an EXPECTED
 * generation via cwa_guard; they do not mint one.
 */

/* ------------------------------------------------------------------ */
/* CHUNK_WRITE                                                         */
/* ------------------------------------------------------------------ */

int ds_chunk_write_plan(uint64_t block_offset, uint32_t chunk_size,
			uint32_t data_len, uint32_t owner_id, uint32_t *nchunks)
{
	uint32_t count;

	if (!chunk_size || !nchunks)
		return -EINVAL;
	/* The nominal stride, not only the supplied payload, is bounded. */
	if (chunk_size > CHUNK_MAX_PAYLOAD_BYTES)
		return -EINVAL;
	if (data_len > CHUNK_MAX_PAYLOAD_BYTES)
		return -E2BIG;
	if (!data_len) {
		*nchunks = 0;
		return 0;
	}
	count = data_len / chunk_size + (data_len % chunk_size != 0);
	if (count > CHUNK_MAX_CHUNKS_PER_OP)
		return -E2BIG;
	if (block_offset > UINT64_MAX - (uint64_t)(count - 1) ||
	    owner_id > UINT32_MAX - (count - 1))
		return -EOVERFLOW;
	*nchunks = count;
	return 0;
}

int ds_chunk_write_observed(struct mds_session *ds, const uint8_t *fh,
			    uint32_t fh_len, uint64_t block_offset,
			    uint32_t chunk_size, const uint8_t *data,
			    uint32_t data_len, uint64_t cohort_id,
			    uint32_t owner_id, uint32_t layout_client_id,
			    uint32_t checksum_algorithm,
			    const stateid4 *stateid, const chunk_guard4 *guard,
			    const struct authunix_parms *creds,
			    struct ps_chunk_write_observation *observation)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;
	uint32_t nchunks;

	if (observation)
		memset(observation, 0, sizeof(*observation));

	ret = ds_chunk_write_plan(block_offset, chunk_size, data_len, owner_id,
				  &nchunks);
	if (ret)
		return ret;
	if (!chunk_layout_client_id_valid(layout_client_id))
		return -EINVAL;

	/* SEQUENCE + PUTFH + CHUNK_WRITE = 3 ops */
	ret = mds_compound_init(&mc, 3, "chunk_write");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;

	slot = mds_compound_add_op(&mc, OP_CHUNK_WRITE);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}

	CHUNK_WRITE4args *cwa = &slot->nfs_argop4_u.opchunk_write;

	/*
	 * Use the selected data stateid for tight coupling (TRUST_STATEID),
	 * or the anonymous stateid for the traditional unauthenticated path.
	 */
	if (stateid)
		memcpy(&cwa->cwa_stateid, stateid, sizeof(stateid4));
	else
		memset(&cwa->cwa_stateid, 0, sizeof(cwa->cwa_stateid));
	cwa->cwa_offset = block_offset;
	cwa->cwa_stable = FILE_SYNC4;
	/*
	 * No generation here: cg_gen_id is the DATA SERVER's
	 * per-chunk counter, not something a writer chooses
	 * (draft sec-chunk_guard4).  The client states what it
	 * EXPECTS via cwa_guard when it wants a compare-and-swap;
	 * the owner carries transaction identity only.
	 *
	 * co_cohort_id names this write transaction and owner_id is the
	 * first co_id in the payload.  The compact carrier below emits one
	 * co_id per payload chunk.
	 */
	cwa->cwa_cohort_id = cohort_id;
	cwa->cwa_client_id = layout_client_id;
	cwa->cwa_payload_id = 0;
	cwa->cwa_flags = 0;
	if (guard) {
		/*
		 * CAS guard: present the version the caller captured at
		 * its prior CHUNK_READ.  Server rejects with NFS4ERR_DELAY
		 * if the current block has a different {cg_gen_id,
		 * cg_client_id}; mapped below to -EAGAIN for the RMW retry
		 * path (see ec_write_encoding_range).
		 */
		cwa->cwa_guard.cwg_check = TRUE;
		cwa->cwa_guard.write_chunk_guard4_u.cwg_guard = *guard;
	} else {
		cwa->cwa_guard.cwg_check = FALSE;
	}
	cwa->cwa_chunk_size = chunk_size;

	/*
	 * Compute the layout-selected checksum per chunk.  The
	 * last chunk may be shorter than chunk_size when data_len is
	 * not a multiple (Mojette parity projections produce variable-
	 * sized shards).
	 */
	cwa->cwa_co_ids.cwa_co_ids_len = nchunks;
	cwa->cwa_co_ids.cwa_co_ids_val =
		nchunks ? calloc(nchunks, sizeof(uint32_t)) : NULL;
	if (nchunks && !cwa->cwa_co_ids.cwa_co_ids_val) {
		ret = -ENOMEM;
		goto out;
	}
	for (uint32_t i = 0; i < nchunks; i++)
		cwa->cwa_co_ids.cwa_co_ids_val[i] = owner_id + i;

	cwa->cwa_checksums.cwa_checksums_len = nchunks;
	cwa->cwa_checksums.cwa_checksums_val =
		nchunks ? calloc(nchunks, sizeof(checksum4)) : NULL;
	if (nchunks && !cwa->cwa_checksums.cwa_checksums_val) {
		ret = -ENOMEM;
		goto out;
	}

	for (uint32_t i = 0; i < nchunks; i++) {
		uint32_t clen = chunk_size;

		if (i == nchunks - 1 && data_len % chunk_size != 0)
			clen = data_len % chunk_size;
		ret = chunk_checksum_pack_data(
			&cwa->cwa_checksums.cwa_checksums_val[i],
			checksum_algorithm, data + (size_t)i * chunk_size,
			clen);
		if (ret)
			goto out_crc;
	}

	cwa->cwa_chunks.cwa_chunks_len = data_len;
	cwa->cwa_chunks.cwa_chunks_val = (char *)data;

	ret = mds_compound_send_with_auth(&mc, ds, creds);
	/*
	 * mds_compound_send returns -EREMOTEIO when any op in the
	 * COMPOUND replied with status != NFS4_OK; mc_res.status holds
	 * the failing op's status (RFC 8881 S15.1.4).  When that op is
	 * CHUNK_WRITE failing with NFS4ERR_BAD_STATEID -- the trust-
	 * stateid revocation signal -- map to -ESTALE so the inner
	 * retry in ec_chunk_write and the outer retry in
	 * ec_write_encoding can recognise it.  Without this
	 * remap the BAD_STATEID surfaces as -EREMOTEIO, the per-op
	 * status check below is unreachable, and the retry path is
	 * effectively dead for the only error mode it was designed
	 * to handle.
	 */
	if (ret == -EREMOTEIO) {
		/* Surface the failing op's status so retry callers (and
		 * developers) can see WHICH op failed -- resarray_len
		 * tells us how far the COMPOUND got (1 = SEQUENCE failed,
		 * 2 = PUTFH failed, 3 = CHUNK_WRITE failed).
		 */
		fprintf(stderr,
			"ds_chunk_write: COMPOUND failed status=%u (resarray_len=%u)\n",
			(unsigned)mc.mc_res.status,
			mc.mc_res.resarray.resarray_len);
		if (mc.mc_res.status == NFS4ERR_BAD_STATEID)
			ret = -ESTALE;
		else if (mc.mc_res.status == NFS4ERR_DELAY)
			ret = -EAGAIN;
	}
	if (ret)
		goto out_crc;

	nfs_resop4 *res_slot = chunk_compound_result(&mc, OP_CHUNK_WRITE);

	if (!res_slot) {
		ret = -EIO;
	} else {
		nfsstat4 st = res_slot->nfs_resop4_u.opchunk_write.cwr_status;

		if (st != NFS4_OK) {
			if (st == NFS4ERR_BAD_STATEID)
				ret = -ESTALE;
			else if (st == NFS4ERR_DELAY)
				ret = -EAGAIN;
			else
				ret = -EIO;
		} else {
			CHUNK_WRITE4resok *ok =
				&res_slot->nfs_resop4_u.opchunk_write
					 .CHUNK_WRITE4res_u.cwr_resok4;
			struct ps_chunk_write_observation parsed = {
				.requested_count = nchunks,
			};

			if (ok->cwr_committed > FILE_SYNC4 ||
			    ps_chunk_write_result_plan(
				    ok, nchunks, cohort_id, cwa->cwa_client_id,
				    owner_id, false, parsed.accepted_indices,
				    CHUNK_MAX_CHUNKS_PER_OP,
				    &parsed.accepted_count)) {
				ret = -EIO;
			} else {
				parsed.valid = true;
				parsed.committed = ok->cwr_committed;
				memcpy(parsed.writeverf, ok->cwr_writeverf,
				       sizeof(parsed.writeverf));
				if (observation)
					*observation = parsed;
				if (parsed.accepted_count != nchunks ||
				    parsed.committed != FILE_SYNC4)
					ret = -EIO;
			}
		}
	}

out_crc:
	free(cwa->cwa_co_ids.cwa_co_ids_val);
	cwa->cwa_co_ids.cwa_co_ids_val = NULL;
	cwa->cwa_co_ids.cwa_co_ids_len = 0;
	/* Don't let mds_compound_fini free our caller's data buffer. */
	cwa->cwa_chunks.cwa_chunks_val = NULL;
	cwa->cwa_chunks.cwa_chunks_len = 0;
	/*
	 * Release the cs_value buffer inside each checksum4 entry
	 * before freeing the array.  mds_compound_fini cannot walk
	 * into the inner opaque<> buffers for us because it operates
	 * on the top-level argop array.
	 */
	if (cwa->cwa_checksums.cwa_checksums_val) {
		for (uint32_t i = 0; i < cwa->cwa_checksums.cwa_checksums_len;
		     i++) {
			free(cwa->cwa_checksums.cwa_checksums_val[i]
				     .cs_value.cs_value_val);
		}
		free(cwa->cwa_checksums.cwa_checksums_val);
	}
	cwa->cwa_checksums.cwa_checksums_val = NULL;
	cwa->cwa_checksums.cwa_checksums_len = 0;
out:
	/* Don't let fini free our caller's FH. */
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];
		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}

	mds_compound_fini(&mc);
	return ret;
}

int ds_chunk_write(struct mds_session *ds, const uint8_t *fh, uint32_t fh_len,
		   uint64_t block_offset, uint32_t chunk_size,
		   const uint8_t *data, uint32_t data_len, uint64_t cohort_id,
		   uint32_t owner_id, uint32_t layout_client_id,
		   uint32_t checksum_algorithm, const stateid4 *stateid,
		   const chunk_guard4 *guard,
		   const struct authunix_parms *creds)
{
	return ds_chunk_write_observed(ds, fh, fh_len, block_offset, chunk_size,
				       data, data_len, cohort_id, owner_id,
				       layout_client_id, checksum_algorithm,
				       stateid, guard, creds, NULL);
}

/* ------------------------------------------------------------------ */
/* CHUNK_WRITE_REPAIR                                                    */
/* ------------------------------------------------------------------ */

/*
 * ds_chunk_write_repair -- OP_CHUNK_WRITE_REPAIR to a data server.
 *
 * Wire-equivalent of ds_chunk_write minus the chunk_guard4 -- the
 * repair path bypasses CHUNK_WRITE's guarded-CAS gate because the
 * MDS-issued repair-flagged layout (FFV2_DS_FLAGS_REPAIR + iomode RW
 * trust entry) gates concurrency at the layout layer, not the chunk
 * layer.  See lib/nfs4/server/chunk.c nfs4_op_chunk_write_repair
 * for the matching server-side justification.
 *
 * Stateid is REQUIRED (not NULL) -- the repair handler rejects
 * special stateids with NFS4ERR_BAD_STATEID.  Caller passes the real
 * layout stateid from the LAYOUTGET that triggered the repair.
 *
 * Returns 0 on success, -ESTALE for NFS4ERR_BAD_STATEID, -EAGAIN
 * for NFS4ERR_DELAY, or -EIO for other status.  Mirrors
 * ds_chunk_write's mapping so the ec_repair_encoding retry loop can
 * reuse the same backoff logic.
 */
int ds_chunk_write_repair(struct mds_session *ds, const uint8_t *fh,
			  uint32_t fh_len, uint64_t block_offset,
			  uint32_t chunk_size, const uint8_t *data,
			  uint32_t data_len, uint64_t cohort_id,
			  uint32_t owner_id, uint32_t layout_client_id,
			  uint32_t checksum_algorithm, const stateid4 *stateid,
			  const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;
	uint32_t nchunks;

	if (!stateid || !data_len)
		return -EINVAL;
	ret = ds_chunk_write_plan(block_offset, chunk_size, data_len, owner_id,
				  &nchunks);
	if (ret)
		return ret;
	if (!chunk_layout_client_id_valid(layout_client_id))
		return -EINVAL;

	/* SEQUENCE + PUTFH + CHUNK_WRITE_REPAIR = 3 ops */
	ret = mds_compound_init(&mc, 3, "chunk_write_repair");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;

	slot = mds_compound_add_op(&mc, OP_CHUNK_WRITE_REPAIR);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}

	CHUNK_WRITE_REPAIR4args *cwra =
		&slot->nfs_argop4_u.opchunk_write_repair;

	memcpy(&cwra->cwra_stateid, stateid, sizeof(stateid4));
	cwra->cwra_offset = block_offset;
	cwra->cwra_stable = FILE_SYNC4;
	/*
	 * No generation here: cg_gen_id is the DATA SERVER's
	 * per-chunk counter, not something a writer chooses
	 * (draft sec-chunk_guard4).  The client states what it
	 * EXPECTS via cwa_guard when it wants a compare-and-swap;
	 * the owner carries transaction identity only.
	 *
	 * co_cohort_id names this repair transaction and owner_id is the
	 * first co_id in the payload.  The compact carrier emits one co_id
	 * per reconstructed chunk.
	 */
	cwra->cwra_cohort_id = cohort_id;
	cwra->cwra_client_id = layout_client_id;
	cwra->cwra_payload_id = 0;
	cwra->cwra_chunk_size = chunk_size;

	cwra->cwra_co_ids.cwra_co_ids_len = nchunks;
	cwra->cwra_co_ids.cwra_co_ids_val = calloc(nchunks, sizeof(uint32_t));
	if (!cwra->cwra_co_ids.cwra_co_ids_val) {
		ret = -ENOMEM;
		goto out;
	}
	for (uint32_t i = 0; i < nchunks; i++)
		cwra->cwra_co_ids.cwra_co_ids_val[i] = owner_id + i;

	cwra->cwra_checksums.cwra_checksums_len = nchunks;
	cwra->cwra_checksums.cwra_checksums_val =
		calloc(nchunks, sizeof(checksum4));
	if (!cwra->cwra_checksums.cwra_checksums_val) {
		ret = -ENOMEM;
		goto out;
	}

	for (uint32_t i = 0; i < nchunks; i++) {
		uint32_t clen = chunk_size;

		if (i == nchunks - 1 && data_len % chunk_size != 0)
			clen = data_len % chunk_size;
		ret = chunk_checksum_pack_data(
			&cwra->cwra_checksums.cwra_checksums_val[i],
			checksum_algorithm, data + (size_t)i * chunk_size,
			clen);
		if (ret)
			goto out_crc;
	}

	cwra->cwra_chunks.cwra_chunks_len = data_len;
	cwra->cwra_chunks.cwra_chunks_val = (char *)data;

	ret = mds_compound_send_with_auth(&mc, ds, creds);
	if (ret == -EREMOTEIO) {
		if (mc.mc_res.status == NFS4ERR_BAD_STATEID)
			ret = -ESTALE;
		else if (mc.mc_res.status == NFS4ERR_DELAY)
			ret = -EAGAIN;
	}
	if (ret)
		goto out_crc;

	nfs_resop4 *res_slot =
		chunk_compound_result(&mc, OP_CHUNK_WRITE_REPAIR);

	if (!res_slot) {
		ret = -EIO;
	} else {
		nfsstat4 st =
			res_slot->nfs_resop4_u.opchunk_write_repair.cwrr_status;

		if (st != NFS4_OK) {
			if (st == NFS4ERR_BAD_STATEID)
				ret = -ESTALE;
			else if (st == NFS4ERR_DELAY)
				ret = -EAGAIN;
			else
				ret = -EIO;
		} else {
			CHUNK_WRITE_REPAIR4resok *ok =
				&res_slot->nfs_resop4_u.opchunk_write_repair
					 .CHUNK_WRITE_REPAIR4res_u.cwrr_resok4;

			if (ok->cwrr_count != nchunks ||
			    ok->cwrr_committed != FILE_SYNC4 ||
			    ok->cwrr_block_status.cwrr_block_status_len !=
				    nchunks ||
			    !ok->cwrr_block_status.cwrr_block_status_val ||
			    ok->cwrr_owners.cwrr_owners_len != nchunks ||
			    !ok->cwrr_owners.cwrr_owners_val) {
				ret = -EIO;
			} else {
				for (uint32_t i = 0; i < nchunks; i++) {
					chunk_owner4 *owner =
						&ok->cwrr_owners
							 .cwrr_owners_val[i];

					if (ok->cwrr_block_status
							    .cwrr_block_status_val
								    [i] !=
						    NFS4_OK ||
					    owner->co_cohort_id != cohort_id ||
					    owner->co_client_id !=
						    cwra->cwra_client_id ||
					    owner->co_id != owner_id + i) {
						ret = -EIO;
						break;
					}
				}
			}
		}
	}

out_crc:
	free(cwra->cwra_co_ids.cwra_co_ids_val);
	cwra->cwra_co_ids.cwra_co_ids_val = NULL;
	cwra->cwra_co_ids.cwra_co_ids_len = 0;
	cwra->cwra_chunks.cwra_chunks_val = NULL;
	cwra->cwra_chunks.cwra_chunks_len = 0;
	if (cwra->cwra_checksums.cwra_checksums_val) {
		for (uint32_t i = 0;
		     i < cwra->cwra_checksums.cwra_checksums_len; i++) {
			free(cwra->cwra_checksums.cwra_checksums_val[i]
				     .cs_value.cs_value_val);
		}
		free(cwra->cwra_checksums.cwra_checksums_val);
	}
	cwra->cwra_checksums.cwra_checksums_val = NULL;
	cwra->cwra_checksums.cwra_checksums_len = 0;
out:
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];
		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* CHUNK_READ                                                          */
/* ------------------------------------------------------------------ */

int ds_chunk_read(struct mds_session *ds, const uint8_t *fh, uint32_t fh_len,
		  uint64_t block_offset, uint32_t count, uint8_t *out_data,
		  uint32_t chunk_size, uint32_t checksum_algorithm,
		  uint32_t expected_bytes, uint32_t *nread,
		  const stateid4 *stateid, chunk_owner4 *out_owners,
		  chunk_guard4 *out_guards, const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	if (!nread)
		return -EINVAL;
	*nread = 0;
	if (count > CHUNK_MAX_CHUNKS_PER_OP ||
	    expected_bytes > CHUNK_MAX_PAYLOAD_BYTES)
		return -E2BIG;
	if (!chunk_size ||
	    (count == 0 ?
		     expected_bytes != 0 :
		     (!expected_bytes || !out_data ||
		      expected_bytes > (uint64_t)count * chunk_size ||
		      expected_bytes <= (uint64_t)(count - 1) * chunk_size)))
		return -EINVAL;

	ret = mds_compound_init(&mc, 3, "chunk_read");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;

	slot = mds_compound_add_op(&mc, OP_CHUNK_READ);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}

	CHUNK_READ4args *cra = &slot->nfs_argop4_u.opchunk_read;

	/*
	 * Use the selected data stateid for tight coupling, anonymous otherwise.
	 */
	if (stateid)
		memcpy(&cra->cra_stateid, stateid, sizeof(stateid4));
	else
		memset(&cra->cra_stateid, 0, sizeof(cra->cra_stateid));
	cra->cra_offset = block_offset;
	cra->cra_count = count;

	ret = mds_compound_send_with_auth(&mc, ds, creds);
	/* Surface CHUNK_READ BAD_STATEID as -ESTALE
	 * so the retry path can recognise it.  NFS4ERR_DELAY
	 * is the "in-flight write, retry shortly" signal --
	 * map to -EAGAIN so the RMW retry can distinguish it from
	 * fatal -EIO.
	 */
	if (ret == -EREMOTEIO) {
		if (mc.mc_res.status == NFS4ERR_BAD_STATEID)
			ret = -ESTALE;
		else if (mc.mc_res.status == NFS4ERR_DELAY)
			ret = -EAGAIN;
		else if (mc.mc_res.status == NFS4ERR_PAYLOAD_LOST)
			ret = FFV2_ERR_PAYLOAD_LOST;
	}
	if (ret)
		goto out;

	nfs_resop4 *res_slot = chunk_compound_result(&mc, OP_CHUNK_READ);

	if (!res_slot) {
		ret = -EIO;
		goto out;
	}

	if (res_slot->nfs_resop4_u.opchunk_read.crr_status != NFS4_OK) {
		nfsstat4 st = res_slot->nfs_resop4_u.opchunk_read.crr_status;

		if (st == NFS4ERR_BAD_STATEID)
			ret = -ESTALE;
		else if (st == NFS4ERR_DELAY)
			ret = -EAGAIN;
		else if (st == NFS4ERR_PAYLOAD_LOST)
			ret = FFV2_ERR_PAYLOAD_LOST;
		else
			ret = -EIO;
		goto out;
	}

	CHUNK_READ4resok *resok =
		&res_slot->nfs_resop4_u.opchunk_read.CHUNK_READ4res_u.crr_resok4;

	uint32_t got = resok->crr_chunks.crr_chunks_len;

	if ((resok->crr_eof != FALSE && resok->crr_eof != TRUE) ||
	    got > count || (got && !resok->crr_chunks.crr_chunks_val)) {
		ret = -EIO;
		goto out;
	}

	for (uint32_t i = 0; i < got; i++) {
		read_chunk4 *rc = &resok->crr_chunks.crr_chunks_val[i];
		uint32_t copy = rc->cr_chunk.cr_chunk_len;
		uint32_t required = i + 1 == count ?
					    expected_bytes - i * chunk_size :
					    chunk_size;
		bool hole = rc->cr_status == NFS4ERR_NOENT;

		/* A per-chunk failure is not a usable erasure-code shard. */
		if (rc->cr_status != NFS4_OK &&
		    rc->cr_status != NFS4ERR_NOENT) {
			ret = rc->cr_status == NFS4ERR_PAYLOAD_LOST ?
				      FFV2_ERR_PAYLOAD_LOST :
				      -EIO;
			goto out;
		}
		if (copy > chunk_size || copy > CHUNK_MAX_PAYLOAD_BYTES ||
		    copy != rc->cr_effective_len ||
		    (copy && !rc->cr_chunk.cr_chunk_val)) {
			ret = -EIO;
			goto out;
		}
		/* EMPTY is always transmitted as a full nominal chunk.  A
		 * short final caller projection limits publication, not the
		 * synthetic zero payload or its checksum input. */
		if (copy != (hole ? chunk_size : required)) {
			ret = -EIO;
			goto out;
		}
		if (hole) {
			/* EMPTY is a full-size, zero-filled synthetic chunk. */
			if (copy != chunk_size || rc->cr_owner.co_cohort_id ||
			    rc->cr_owner.co_id ||
			    rc->cr_owner.co_client_id !=
				    CHUNK_GUARD_CLIENT_ID_NONE ||
			    rc->cr_guard.cg_gen_id ||
			    rc->cr_guard.cg_client_id !=
				    CHUNK_GUARD_CLIENT_ID_NONE ||
			    rc->cr_payload_id) {
				ret = -EIO;
				goto out;
			}
			for (uint32_t byte = 0; byte < copy; byte++) {
				if (rc->cr_chunk.cr_chunk_val[byte] != 0) {
					ret = -EIO;
					goto out;
				}
			}
		}
		/*
		 * Test-only fault-injection hook (experiment 14, bit-flip-
		 * on-wire row).  When EC_DEMO_INJECT_WIRE_FLIP is set in the
		 * environment, XOR the byte at the configured offset within
		 * each returned chunk BEFORE the CRC verify below runs.
		 * The verify should then catch the flip and return -EIO,
		 * which is exactly what the deck claim about client-side
		 * CRC32 catching wire corruption needs to demonstrate.
		 *
		 * Two recognised values:
		 *   EC_DEMO_INJECT_WIRE_FLIP=1            flip byte 0 (default)
		 *   EC_DEMO_INJECT_WIRE_FLIP=<int N>      flip byte N
		 *
		 * Production builds never have this set; deliberately
		 * env-gated so an accidentally-shipped binary can't
		 * silently corrupt reads.  Drops out of every flow when the
		 * env var is absent.
		 */
		{
			const char *flip = getenv("EC_DEMO_INJECT_WIRE_FLIP");

			if (flip && *flip && copy > 0) {
				long off = atol(flip);
				if (off < 0)
					off = 0;
				if ((uint32_t)off < copy) {
					/* Verification sees the changed wire
					 * payload before any caller buffer is
					 * published.
					 */
					rc->cr_chunk.cr_chunk_val[off] ^= 0x01;
					fprintf(stderr,
						"ds_chunk_read: TEST wire-flip "
						"block %u byte %ld\n",
						i, off);
				}
			}
		}

		/*
		 * Verify the server-supplied checksum against the received
		 * data.  Detects network corruption on the read path.
		 *
		 * The response tag must match the layout that authorized this
		 * I/O.  Unknown, malformed, and mismatched values all fail closed.
		 */
		if (rc->cr_checksum.cs_algorithm != checksum_algorithm) {
			fprintf(stderr,
				"ds_chunk_read: block %u checksum algorithm "
				"%u does not match layout algorithm %u\n",
				i, (unsigned)rc->cr_checksum.cs_algorithm,
				(unsigned)checksum_algorithm);
			ret = -EIO;
			goto out;
		}
		if (chunk_checksum_verify(
			    &rc->cr_checksum,
			    (const uint8_t *)rc->cr_chunk.cr_chunk_val,
			    copy) != 0) {
			fprintf(stderr,
				"ds_chunk_read: checksum mismatch block %u "
				"algorithm %u\n",
				i, (unsigned)checksum_algorithm);
			ret = -EIO;
			goto out;
		}
	}
	/* The caller requested a complete shard.  EOF before count cannot
	 * become a retryable zero-progress response or a usable prefix. */
	if (got < count && resok->crr_eof) {
		ret = -ENODATA;
		goto out;
	}

	/* Publish only after every returned entry and the EOF shape passed.
	 * A failed later entry must not leave an earlier payload or guard in
	 * caller-owned buffers while nread still says zero.
	 */
	for (uint32_t i = 0; i < got; i++) {
		read_chunk4 *rc = &resok->crr_chunks.crr_chunks_val[i];
		uint32_t publish = i + 1 == count ?
					   expected_bytes - i * chunk_size :
					   chunk_size;

		memcpy(out_data + (size_t)i * chunk_size,
		       rc->cr_chunk.cr_chunk_val, publish);
		if (out_owners)
			out_owners[i] = rc->cr_owner;
		if (out_guards)
			out_guards[i] = rc->cr_guard;
	}

	*nread = got;

out:
	/* Don't free caller's FH. */
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];

		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* CHUNK_FINALIZE                                                      */
/* ------------------------------------------------------------------ */

static int chunk_lifecycle_request_plan(uint64_t offset, uint32_t count,
					uint32_t owner_id)
{
	if (count > CHUNK_MAX_CHUNKS_PER_OP)
		return -E2BIG;
	if (count && (offset > UINT64_MAX - (uint64_t)(count - 1) ||
		      owner_id > UINT32_MAX - (count - 1)))
		return -EOVERFLOW;
	return 0;
}

static bool chunk_lifecycle_statuses_ok(const nfsstat4 *statuses,
					uint32_t length, uint32_t count)
{
	if (length != count || (count && !statuses))
		return false;
	for (uint32_t i = 0; i < count; i++)
		if (statuses[i] != NFS4_OK)
			return false;
	return true;
}

int ds_chunk_finalize(struct mds_session *ds, const uint8_t *fh,
		      uint32_t fh_len, uint64_t block_offset, uint32_t count,
		      uint64_t cohort_id, uint32_t layout_client_id,
		      uint32_t owner_id, const stateid4 *stateid,
		      const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	if (!stateid || !chunk_layout_client_id_valid(layout_client_id))
		return -EINVAL;
	ret = chunk_lifecycle_request_plan(block_offset, count, owner_id);
	if (ret)
		return ret;

	ret = mds_compound_init(&mc, 3, "chunk_finalize");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;

	slot = mds_compound_add_op(&mc, OP_CHUNK_FINALIZE);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}

	CHUNK_FINALIZE4args *cfa = &slot->nfs_argop4_u.opchunk_finalize;

	/*
	 * Each lifecycle request carries the selected file-info data
	 * authorization stateid, including when sent in its own compound.
	 */
	cfa->cfa_stateid = *stateid;
	cfa->cfa_offset = block_offset;
	cfa->cfa_count = count;
	cfa->cfa_chunks.cfa_chunks_len = count;
	cfa->cfa_chunks.cfa_chunks_val =
		count ? calloc(count, sizeof(chunk_owner4)) : NULL;
	if (count && !cfa->cfa_chunks.cfa_chunks_val) {
		ret = -ENOMEM;
		goto out;
	}
	/*
	 * Lifecycle operations identify the stored block by the full owner
	 * triple.  Keep the cohort and client identity identical to the
	 * corresponding write; co_id alone is not sufficient.  The client
	 * identity is the same MDS-assigned value as CHUNK_WRITE.
	 */
	for (uint32_t i = 0; i < count; i++) {
		cfa->cfa_chunks.cfa_chunks_val[i].co_cohort_id = cohort_id;
		cfa->cfa_chunks.cfa_chunks_val[i].co_client_id =
			layout_client_id;
		cfa->cfa_chunks.cfa_chunks_val[i].co_id = owner_id + i;
	}

	ret = mds_compound_send_with_auth(&mc, ds, creds);
	if (ret)
		goto out;

	nfs_resop4 *res_slot = chunk_compound_result(&mc, OP_CHUNK_FINALIZE);

	if (!res_slot ||
	    res_slot->nfs_resop4_u.opchunk_finalize.cfr_status != NFS4_OK)
		ret = -EIO;
	else {
		CHUNK_FINALIZE4resok *ok =
			&res_slot->nfs_resop4_u.opchunk_finalize
				 .CHUNK_FINALIZE4res_u.cfr_resok4;

		if (!chunk_lifecycle_statuses_ok(ok->cfr_status.cfr_status_val,
						 ok->cfr_status.cfr_status_len,
						 count))
			ret = -EIO;
	}

out:
	if (mc.mc_args.argarray.argarray_len > 2) {
		nfs_argop4 *op = &mc.mc_args.argarray.argarray_val[2];

		free(op->nfs_argop4_u.opchunk_finalize.cfa_chunks
			     .cfa_chunks_val);
		op->nfs_argop4_u.opchunk_finalize.cfa_chunks.cfa_chunks_val =
			NULL;
	}
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];

		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* CHUNK_COMMIT                                                        */
/* ------------------------------------------------------------------ */

int ds_chunk_commit(struct mds_session *ds, const uint8_t *fh, uint32_t fh_len,
		    uint64_t block_offset, uint32_t count, uint64_t cohort_id,
		    uint32_t layout_client_id, uint32_t owner_id,
		    const stateid4 *stateid, uint8_t writeverf_out[8],
		    const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	if (!stateid || !chunk_layout_client_id_valid(layout_client_id))
		return -EINVAL;
	ret = chunk_lifecycle_request_plan(block_offset, count, owner_id);
	if (ret)
		return ret;

	ret = mds_compound_init(&mc, 3, "chunk_commit");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;

	slot = mds_compound_add_op(&mc, OP_CHUNK_COMMIT);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}

	CHUNK_COMMIT4args *cca = &slot->nfs_argop4_u.opchunk_commit;

	/*
	 * Match CHUNK_WRITE's selected file-info data authorization pair.
	 */
	cca->cca_stateid = *stateid;
	cca->cca_offset = block_offset;
	cca->cca_count = count;
	cca->cca_chunks.cca_chunks_len = count;
	cca->cca_chunks.cca_chunks_val =
		count ? calloc(count, sizeof(chunk_owner4)) : NULL;
	if (count && !cca->cca_chunks.cca_chunks_val) {
		ret = -ENOMEM;
		goto out;
	}
	/*
	 * Lifecycle operations identify the stored block by the full owner
	 * triple.  Keep the cohort and client identity identical to the
	 * corresponding write; co_id alone is not sufficient.  The client
	 * identity is the same MDS-assigned value as CHUNK_WRITE.
	 */
	for (uint32_t i = 0; i < count; i++) {
		cca->cca_chunks.cca_chunks_val[i].co_cohort_id = cohort_id;
		cca->cca_chunks.cca_chunks_val[i].co_client_id =
			layout_client_id;
		cca->cca_chunks.cca_chunks_val[i].co_id = owner_id + i;
	}

	ret = mds_compound_send_with_auth(&mc, ds, creds);
	if (ret)
		goto out;

	nfs_resop4 *res_slot = chunk_compound_result(&mc, OP_CHUNK_COMMIT);

	if (!res_slot ||
	    res_slot->nfs_resop4_u.opchunk_commit.ccr_status != NFS4_OK) {
		ret = -EIO;
	} else {
		CHUNK_COMMIT4resok *ok =
			&res_slot->nfs_resop4_u.opchunk_commit
				 .CHUNK_COMMIT4res_u.ccr_resok4;

		if (!chunk_lifecycle_statuses_ok(ok->ccr_status.ccr_status_val,
						 ok->ccr_status.ccr_status_len,
						 count))
			ret = -EIO;
		else if (writeverf_out) {
			/*
			 * Capture the per-DS writeverf. Folded into the PS
			 * composed verifier so a DS reboot surfaces to the client.
			 */
			memcpy(writeverf_out, ok->ccr_writeverf, 8);
		}
	}

out:
	if (mc.mc_args.argarray.argarray_len > 2) {
		nfs_argop4 *op = &mc.mc_args.argarray.argarray_val[2];

		free(op->nfs_argop4_u.opchunk_commit.cca_chunks.cca_chunks_val);
		op->nfs_argop4_u.opchunk_commit.cca_chunks.cca_chunks_val =
			NULL;
	}
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];

		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* CHUNK_ROLLBACK for an explicitly accepted subset                   */
/* ------------------------------------------------------------------ */

int ds_chunk_rollback_accepted(struct mds_session *ds, const uint8_t *fh,
			       uint32_t fh_len, uint64_t block_offset,
			       uint32_t requested_count, uint64_t cohort_id,
			       uint32_t layout_client_id,
			       uint32_t first_owner_id,
			       const uint32_t *accepted_indices,
			       uint32_t accepted_count, const stateid4 *stateid,
			       const struct authunix_parms *creds)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	if (!ds || !fh || !fh_len || fh_len > NFS4_FHSIZE || !stateid ||
	    !chunk_layout_client_id_valid(layout_client_id) ||
	    accepted_count > requested_count ||
	    (accepted_count && !accepted_indices))
		return -EINVAL;
	ret = chunk_lifecycle_request_plan(block_offset, requested_count,
					   first_owner_id);
	if (ret)
		return ret;
	for (uint32_t i = 0; i < accepted_count; i++) {
		if (accepted_indices[i] >= requested_count ||
		    (i && accepted_indices[i] <= accepted_indices[i - 1]))
			return -EINVAL;
	}
	if (!accepted_count)
		return 0;

	ret = mds_compound_init(&mc, 3, "chunk_rollback");
	if (ret)
		return ret;
	ret = mds_compound_add_sequence(&mc, ds);
	if (ret)
		goto out;
	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_len = fh_len;
	slot->nfs_argop4_u.opputfh.object.nfs_fh4_val = (char *)fh;
	slot = mds_compound_add_op(&mc, OP_CHUNK_ROLLBACK);
	if (!slot) {
		ret = -ENOSPC;
		goto out;
	}
	CHUNK_ROLLBACK4args *cra = &slot->nfs_argop4_u.opchunk_rollback;

	cra->cra_stateid = *stateid;
	cra->cra_offset = block_offset;
	cra->cra_count = requested_count;
	cra->cra_chunks.cra_chunks_len = accepted_count;
	cra->cra_chunks.cra_chunks_val =
		calloc(accepted_count, sizeof(chunk_owner4));
	if (!cra->cra_chunks.cra_chunks_val) {
		ret = -ENOMEM;
		goto out;
	}
	for (uint32_t i = 0; i < accepted_count; i++) {
		chunk_owner4 *owner = &cra->cra_chunks.cra_chunks_val[i];

		owner->co_cohort_id = cohort_id;
		owner->co_client_id = layout_client_id;
		owner->co_id = first_owner_id + accepted_indices[i];
	}
	ret = mds_compound_send_with_auth(&mc, ds, creds);
	if (ret)
		goto out;
	nfs_resop4 *res_slot = chunk_compound_result(&mc, OP_CHUNK_ROLLBACK);

	if (!res_slot ||
	    res_slot->nfs_resop4_u.opchunk_rollback.crr_status != NFS4_OK) {
		ret = -EIO;
	} else {
		CHUNK_ROLLBACK4resok *ok =
			&res_slot->nfs_resop4_u.opchunk_rollback
				 .CHUNK_ROLLBACK4res_u.crr_resok4;

		if (!chunk_lifecycle_statuses_ok(
			    ok->crr_chunk_status.crr_chunk_status_val,
			    ok->crr_chunk_status.crr_chunk_status_len,
			    accepted_count))
			ret = -EIO;
	}
out:
	if (mc.mc_args.argarray.argarray_len > 2) {
		nfs_argop4 *op = &mc.mc_args.argarray.argarray_val[2];

		free(op->nfs_argop4_u.opchunk_rollback.cra_chunks
			     .cra_chunks_val);
		op->nfs_argop4_u.opchunk_rollback.cra_chunks.cra_chunks_val =
			NULL;
	}
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];

		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}
	mds_compound_fini(&mc);
	return ret;
}
