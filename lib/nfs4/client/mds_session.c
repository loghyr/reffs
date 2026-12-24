/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * MDS session establishment for the EC demo client.
 *
 * Connects to the MDS via libtirpc, issues EXCHANGE_ID to get a
 * clientid, then CREATE_SESSION to get a sessionid and initial
 * slot state.  Teardown sends DESTROY_SESSION + DESTROY_CLIENTID.
 */

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <rpc/rpc.h>

#include "reffs/source_bind.h"

#include "host_port.h"

/*
 * GSS-RPC support requires BOTH:
 *   - libgssapi_krb5 (HAVE_GSSAPI_KRB5) for the GSSAPI itself, and
 *   - <rpc/auth_gss.h> (HAVE_RPC_AUTH_GSS_H) for the SunRPC/GSS
 *     integration layer (shipped with libtirpc on Linux; absent on
 *     FreeBSD base, whose gssrpc equivalent uses a different API).
 * Both must be present, or the gated mds_session_create_sec block
 * below returns -ENOSYS.
 */
#if defined(HAVE_GSSAPI_KRB5) && defined(HAVE_RPC_AUTH_GSS_H)
#define REFFS_HAVE_GSS_RPC 1
#endif

#ifdef REFFS_HAVE_GSS_RPC
#include <rpc/auth_gss.h>
#include <gssapi/gssapi.h>
#include <gssapi/gssapi_krb5.h>

/* krb5 OID: 1.2.840.113554.1.2.2 */
static gss_OID_desc krb5oid_desc = {
	9, (void *)"\x2a\x86\x48\x86\xf7\x12\x01\x02\x02"
};
#endif

#include <openssl/ssl.h>

#include "nfsv42_xdr.h"
#include "nfsv42_names.h"
#include "nfs4/proxy_deviceid.h"
#include "reffs/filehandle.h"
#include "reffs/settings.h"
#include "reffs/tls_client.h"
#include "ec_client.h"
#include "mds_tls_xprt.h"

/*
 * Surface the upstream nfsstat4 by symbolic name when we are about
 * to collapse it to -EREMOTEIO.  Without this, callers see "-121"
 * and have no way to tell NFS4ERR_PERM (Anvil strict-port reject)
 * from NFS4ERR_WRONGSEC, NFS4ERR_DELAY, NFS4ERR_RESOURCE, etc.
 * which all collapse to the same default in nfs4_to_errno.
 */
static void mds_log_nfs4_err(const char *op, const char *level, nfsstat4 status)
{
	fprintf(stderr, "ec_demo: %s %s status %s (%u)\n", op, level,
		nfs4_err_name(status), status);
}

/* ------------------------------------------------------------------ */
/* EXCHANGE_ID                                                         */
/* ------------------------------------------------------------------ */

static int mds_exchange_id(struct mds_session *ms)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	EXCHANGE_ID4args *args;
	int ret;

	ret = mds_compound_init(&mc, 1, "exchange_id");
	if (ret)
		return ret;

	slot = mds_compound_add_op(&mc, OP_EXCHANGE_ID);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	args = &slot->nfs_argop4_u.opexchange_id;

	args->eia_clientowner.co_ownerid.co_ownerid_val = ms->ms_owner;
	args->eia_clientowner.co_ownerid.co_ownerid_len = strlen(ms->ms_owner);
	memset(&args->eia_clientowner.co_verifier, 0,
	       sizeof(args->eia_clientowner.co_verifier));

	/* Random verifier -- new incarnation each time. */
	uint32_t pid = (uint32_t)getpid();

	memcpy(&args->eia_clientowner.co_verifier, &pid, sizeof(pid));

	/*
	 * EXCHGID4 flag is caller-controllable via ms_exchgid_flags
	 * so the same client lib serves both the PS-MDS path
	 * (USE_PROXY_SERVER, set by the PS boot and reconnect paths)
	 * and the future MDS-to-DS dstore path (USE_PNFS_MDS --
	 * required by trust_stateid_ops.c which gates TRUST_STATEID
	 * acceptance on the flag).  Default zero preserves the
	 * historical USE_NON_PNFS behaviour for every existing caller
	 * of mds_session_create.
	 */
	args->eia_flags = ms->ms_exchgid_flags ? ms->ms_exchgid_flags :
						 EXCHGID4_FLAG_USE_NON_PNFS;
	args->eia_state_protect.spa_how = SP4_NONE;
	args->eia_client_impl_id.eia_client_impl_id_len = 0;
	args->eia_client_impl_id.eia_client_impl_id_val = NULL;

	/*
	 * EXCHANGE_ID is a solo-op compound (no SEQUENCE), so we send
	 * it manually rather than through the session path.
	 */
	struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
	enum clnt_stat rpc_stat;

	memset(&mc.mc_res, 0, sizeof(mc.mc_res));
	rpc_stat = clnt_call(ms->ms_clnt, NFSPROC4_COMPOUND,
			     (xdrproc_t)xdr_COMPOUND4args, (caddr_t)&mc.mc_args,
			     (xdrproc_t)xdr_COMPOUND4res, (caddr_t)&mc.mc_res,
			     tv);
	if (rpc_stat != RPC_SUCCESS) {
		mds_compound_fini(&mc);
		return -EIO;
	}

	if (mc.mc_res.status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_len < 1) {
		mds_log_nfs4_err("EXCHANGE_ID", "compound", mc.mc_res.status);
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	nfs_resop4 *res_slot = &mc.mc_res.resarray.resarray_val[0];
	EXCHANGE_ID4res *eid_res = &res_slot->nfs_resop4_u.opexchange_id;

	if (eid_res->eir_status != NFS4_OK) {
		mds_log_nfs4_err("EXCHANGE_ID", "op", eid_res->eir_status);
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	EXCHANGE_ID4resok *resok = &eid_res->EXCHANGE_ID4res_u.eir_resok4;

	ms->ms_clientid = resok->eir_clientid;
	ms->ms_create_seq = resok->eir_sequenceid;
	ms->ms_exchgid_ack_flags = resok->eir_flags;

	mds_compound_fini(&mc);
	return 0;
}

/* ------------------------------------------------------------------ */
/* CREATE_SESSION                                                      */
/* ------------------------------------------------------------------ */

static int mds_create_session(struct mds_session *ms)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	CREATE_SESSION4args *args;
	int ret;

	ret = mds_compound_init(&mc, 1, "create_session");
	if (ret)
		return ret;

	slot = mds_compound_add_op(&mc, OP_CREATE_SESSION);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	args = &slot->nfs_argop4_u.opcreate_session;
	args->csa_clientid = ms->ms_clientid;
	args->csa_sequence = ms->ms_create_seq;
	args->csa_flags = 0;

	/*
	 * Fore channel sizes.  Must HEADROOM the largest expected
	 * data payload + RPC/NFS overhead -- a 1 MiB WRITE compound
	 * runs SEQUENCE + PUTFH + WRITE(1MiB) which overshoots a
	 * literal 1 MiB cap and the MDS rejects with
	 * NFS4ERR_REQ_TOO_BIG.  Ask for 4 MiB; the server clamps to
	 * its own NFS4_SESSION_MAX_REQUEST_SIZE (1 MiB + 64 KiB =
	 * ~1.06 MiB) which is enough for a 1 MiB data payload plus
	 * the sub-kilobyte compound prefix.
	 */
	args->csa_fore_chan_attrs.ca_headerpadsize = 0;
	args->csa_fore_chan_attrs.ca_maxrequestsize = 4U * 1024U * 1024U;
	args->csa_fore_chan_attrs.ca_maxresponsesize = 4U * 1024U * 1024U;
	args->csa_fore_chan_attrs.ca_maxresponsesize_cached = 4096;
	args->csa_fore_chan_attrs.ca_maxoperations = 16;
	args->csa_fore_chan_attrs.ca_maxrequests = 1;
	args->csa_fore_chan_attrs.ca_rdma_ird.ca_rdma_ird_len = 0;
	args->csa_fore_chan_attrs.ca_rdma_ird.ca_rdma_ird_val = NULL;

	/* No back channel needed. */
	args->csa_back_chan_attrs.ca_headerpadsize = 0;
	args->csa_back_chan_attrs.ca_maxrequestsize = 4096;
	args->csa_back_chan_attrs.ca_maxresponsesize = 4096;
	args->csa_back_chan_attrs.ca_maxresponsesize_cached = 0;
	args->csa_back_chan_attrs.ca_maxoperations = 2;
	args->csa_back_chan_attrs.ca_maxrequests = 1;
	args->csa_back_chan_attrs.ca_rdma_ird.ca_rdma_ird_len = 0;
	args->csa_back_chan_attrs.ca_rdma_ird.ca_rdma_ird_val = NULL;

	args->csa_cb_program = 0;
	args->csa_sec_parms.csa_sec_parms_len = 0;
	args->csa_sec_parms.csa_sec_parms_val = NULL;

	/* Solo-op compound, no SEQUENCE. */
	struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
	enum clnt_stat rpc_stat;

	memset(&mc.mc_res, 0, sizeof(mc.mc_res));
	rpc_stat = clnt_call(ms->ms_clnt, NFSPROC4_COMPOUND,
			     (xdrproc_t)xdr_COMPOUND4args, (caddr_t)&mc.mc_args,
			     (xdrproc_t)xdr_COMPOUND4res, (caddr_t)&mc.mc_res,
			     tv);
	if (rpc_stat != RPC_SUCCESS) {
		mds_compound_fini(&mc);
		return -EIO;
	}

	if (mc.mc_res.status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_len < 1) {
		mds_log_nfs4_err("CREATE_SESSION", "compound",
				 mc.mc_res.status);
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	nfs_resop4 *res_slot = &mc.mc_res.resarray.resarray_val[0];
	CREATE_SESSION4res *cs_res = &res_slot->nfs_resop4_u.opcreate_session;

	if (cs_res->csr_status != NFS4_OK) {
		mds_log_nfs4_err("CREATE_SESSION", "op", cs_res->csr_status);
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	CREATE_SESSION4resok *resok = &cs_res->CREATE_SESSION4res_u.csr_resok4;

	memcpy(ms->ms_sessionid, resok->csr_sessionid, sizeof(sessionid4));
	ms->ms_slot_seqid = 1; /* first request on slot 0 */
	ms->ms_maxrequestsize = resok->csr_fore_chan_attrs.ca_maxrequestsize;

	mds_compound_fini(&mc);
	return 0;
}

/* ------------------------------------------------------------------ */
/* RECLAIM_COMPLETE                                                    */
/* ------------------------------------------------------------------ */

static void mds_reclaim_complete(struct mds_session *ms)
{
	struct mds_compound mc;
	nfs_argop4 *slot;

	if (mds_compound_init(&mc, 2, "reclaim_complete"))
		return;

	if (mds_compound_add_sequence(&mc, ms))
		goto out;

	slot = mds_compound_add_op(&mc, OP_RECLAIM_COMPLETE);
	if (!slot)
		goto out;

	RECLAIM_COMPLETE4args *args = &slot->nfs_argop4_u.opreclaim_complete;
	args->rca_one_fs = FALSE;

	mds_compound_send(&mc, ms);
out:
	mds_compound_fini(&mc);
}

/* ------------------------------------------------------------------ */
/* Lease renewal -- SEQUENCE-only compound                              */
/* ------------------------------------------------------------------ */

int mds_session_renew_lease(struct mds_session *ms)
{
	return mds_session_renew_lease_ex(ms, NULL);
}

int mds_session_renew_lease_ex(struct mds_session *ms, nfsstat4 *sr_status_out)
{
	struct mds_compound mc;
	int ret;

	if (sr_status_out)
		*sr_status_out = NFS4_OK;

	if (!ms)
		return -EINVAL;

	/*
	 * SEQUENCE alone.  RFC 8881 S18.46 -- the SEQUENCE op refreshes
	 * the lease as a side effect of slot bookkeeping.
	 */
	ret = mds_compound_init(&mc, 1, "ps-renew-lease");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ms);
	if (ret)
		goto out;

	ret = mds_compound_send(&mc, ms);

	/*
	 * Even on -EREMOTEIO (non-OK COMPOUND status), the SEQUENCE op
	 * result is decoded.  The PS reconnect classifier needs the wire
	 * status to distinguish session-killers (BADSESSION, DEADSESSION,
	 * STALE_CLIENTID) from per-op transients like DELAY -- the bare
	 * -EREMOTEIO mapping flattens that distinction.
	 */
	if (sr_status_out && mc.mc_res.resarray.resarray_len > 0 &&
	    mc.mc_res.resarray.resarray_val[0].resop == OP_SEQUENCE)
		*sr_status_out = mc.mc_res.resarray.resarray_val[0]
					 .nfs_resop4_u.opsequence.sr_status;

out:
	mds_compound_fini(&mc);
	return ret;
}

/*
 * Session-death classifier shared by both the PS-to-MDS and the
 * MDS-to-DS keep-alive paths (lib/nfs4/ps/ps_renewal.c +
 * lib/nfs4/dstore/ds_renewal.c).  Promoted from
 * lib/nfs4/ps/ps_state.c::ps_session_is_dead so DS renewal can
 * share it.  PS keeps a thin wrapper for source compatibility;
 * future cleanup may delete that wrapper.
 */
bool mds_session_is_dead(int err, nfsstat4 sr_status)
{
	switch (sr_status) {
	case NFS4ERR_BADSESSION:
	case NFS4ERR_DEADSESSION:
	case NFS4ERR_STALE_CLIENTID:
	case NFS4ERR_BAD_SESSION_DIGEST:
		return true;
	default:
		break;
	}
	switch (err) {
	case -EIO:
	case -EPIPE:
	case -ECONNRESET:
	case -ETIMEDOUT:
	case -ENOTCONN:
	case -ENETUNREACH:
		return true;
	default:
		return false;
	}
}

uint32_t mds_reconnect_backoff_next(uint32_t *backoff_sec)
{
	if (!backoff_sec)
		return 0;

	uint32_t cur = *backoff_sec;

	/*
	 * Schedule: 0, 1, 2, 4, 8, 16, 32, 60, 60, ...  First call
	 * (cur == 0) returns 0 (immediate retry permitted), bumps to 1.
	 * Subsequent calls double the wait until the 60-second cap.
	 */
	if (cur == 0)
		*backoff_sec = 1;
	else if (cur < 32)
		*backoff_sec = cur * 2;
	else
		*backoff_sec = 60;
	return cur;
}

void mds_reconnect_backoff_reset(uint32_t *backoff_sec)
{
	if (backoff_sec)
		*backoff_sec = 0;
}

/* ------------------------------------------------------------------ */
/* PROXY_REGISTRATION                                                   */
/* ------------------------------------------------------------------ */

/*
 * Map a PROXY_REGISTRATION nfsstat4 -- whether at the COMPOUND level
 * (mc_res.status) or the per-op level (prrr_status) -- to an errno.
 *
 * Both levels surface the same error class because PROXY_REGISTRATION
 * is the last (and only failure-bearing) op in our compound: per RFC
 * 8881 S15.2, the COMPOUND status equals the status of the op that
 * failed, so a NFS4ERR_PERM at the op level shows up as a
 * NFS4ERR_PERM mc_res.status as well.  The same mapping is correct
 * for both.
 *
 * Return -EIO for unmapped statuses; caller diagnostics name the
 * specific value.
 */
int proxy_reg_nfsstat_to_errno(nfsstat4 status)
{
	switch (status) {
	case NFS4_OK:
		return 0;
	case NFS4ERR_PERM:
		return -EPERM;
	case NFS4ERR_DELAY:
		return -EAGAIN;
	case NFS4ERR_INVAL:
		return -EINVAL;
	case NFS4ERR_NOTSUPP:
	case NFS4ERR_OP_ILLEGAL:
		return -ENOSYS;
	case NFS4ERR_BADXDR:
		return -EBADMSG;
	case NFS4ERR_OP_NOT_IN_SESSION:
		return -EPROTO;
	default:
		return -EIO;
	}
}

int mds_session_send_proxy_registration(struct mds_session *ms,
					const uint8_t *registration_id,
					uint32_t registration_id_len)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret = -EIO;
	int sret;

	if (!ms || (registration_id_len > 0 && !registration_id))
		return -EINVAL;
	if (registration_id_len > PROXY_REGISTRATION_ID_MAX)
		return -EINVAL;
	if (!(ms->ms_exchgid_flags & EXCHGID4_FLAG_USE_PROXY_SERVER) ||
	    (ms->ms_exchgid_flags & (EXCHGID4_FLAG_USE_NON_PNFS |
				    EXCHGID4_FLAG_USE_PNFS_MDS |
				    EXCHGID4_FLAG_USE_PNFS_DS)))
		return -EPERM;

	if (mds_compound_init(&mc, 2, "proxy_registration"))
		return -ENOMEM;

	if (mds_compound_add_sequence(&mc, ms))
		goto out;

	slot = mds_compound_add_op(&mc, OP_PROXY_REGISTRATION);
	if (!slot)
		goto out;

	PROXY_REGISTRATION4args *args =
		&slot->nfs_argop4_u.opproxy_registration;
	args->prr_flags = 0;
	args->prr_registration_id.prr_registration_id_len = registration_id_len;
	args->prr_registration_id.prr_registration_id_val =
		(char *)registration_id; /* libtirpc XDR borrows */

	/*
	 * mds_compound_send returns -EREMOTEIO when the COMPOUND replied
	 * with a non-OK status.  That is information we care about, not
	 * a transport failure -- treat it as success-of-the-call so the
	 * COMPOUND-level mapping below can run.  Any OTHER negative
	 * return (RPC stat != RPC_SUCCESS, encoder failure) IS a real
	 * transport failure and should propagate as -EIO.
	 */
	sret = mds_compound_send(&mc, ms);
	if (sret && sret != -EREMOTEIO)
		goto out;

	/*
	 * COMPOUND-level status carries the failure when an op short-
	 * circuited.  Map it through the same nfsstat4 helper so the PS
	 * caller sees -EPERM / -ENOSYS / -EAGAIN / etc. rather than the
	 * historical default of -EIO.  fflush stderr because our process
	 * runs long-lived; without an explicit flush, line-buffered
	 * stderr does not appear in a redirected log file.
	 */
	if (mc.mc_res.status != NFS4_OK) {
		ret = proxy_reg_nfsstat_to_errno(mc.mc_res.status);
		fprintf(stderr,
			"proxy_registration: COMPOUND status %u (errno %d)\n",
			mc.mc_res.status, -ret);
		fflush(stderr);
		goto out;
	}
	if (mc.mc_res.resarray.resarray_len < 2) {
		fprintf(stderr, "proxy_registration: short resarray (%u)\n",
			mc.mc_res.resarray.resarray_len);
		fflush(stderr);
		goto out;
	}
	nfsstat4 op_status =
		mc.mc_res.resarray.resarray_val[1]
			.nfs_resop4_u.opproxy_registration.prrr_status;
	ret = proxy_reg_nfsstat_to_errno(op_status);
	if (ret == -EIO && op_status != NFS4_OK) {
		fprintf(stderr,
			"proxy_registration: MDS returned nfsstat4 %u\n",
			op_status);
		fflush(stderr);
	}

out:
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* PROXY_PROGRESS / PROXY_DONE / PROXY_CANCEL                          */
/* ------------------------------------------------------------------ */

/*
 * Map a proxy_done / cancel nfsstat4 into the PS-side errno.
 * Mirrors the priority-ordered authorization rule on the MDS:
 *   PERM           -> -EPERM   (not registered, owner mismatch)
 *   STALE_STATEID  -> -ESTALE  (stateid from prior boot)
 *   BAD_STATEID    -> -EBADF   (no record / file mismatch)
 *   OLD_STATEID    -> -EAGAIN  (seqid out of order)
 *   INVAL          -> -EINVAL  (reserved-flag bit set, etc.)
 *   NOTSUPP        -> -ENOSYS  (server doesn't speak this op)
 *   OK             ->  0
 *   default        -> -EIO
 */
static int proxy_op_nfsstat_to_errno(nfsstat4 status)
{
	switch (status) {
	case NFS4_OK:
		return 0;
	case NFS4ERR_PERM:
		return -EPERM;
	case NFS4ERR_STALE_STATEID:
		return -ESTALE;
	case NFS4ERR_BAD_STATEID:
		return -EBADF;
	case NFS4ERR_OLD_STATEID:
		return -EAGAIN;
	case NFS4ERR_INVAL:
		return -EINVAL;
	case NFS4ERR_NOTSUPP:
		return -ENOSYS;
	default:
		return -EIO;
	}
}

int mds_session_send_proxy_progress(
	struct mds_session *ms, struct ps_progress_assignment *out_assignments,
	uint32_t max_assignments, uint32_t *lease_remaining_sec)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret = -EIO;
	int sret;

	if (!ms)
		return -EINVAL;

	if (mds_compound_init(&mc, 2, "proxy_progress"))
		return -ENOMEM;
	if (mds_compound_add_sequence(&mc, ms))
		goto out;

	slot = mds_compound_add_op(&mc, OP_PROXY_PROGRESS);
	if (!slot)
		goto out;
	slot->nfs_argop4_u.opproxy_progress.ppa_flags = 0;

	sret = mds_compound_send(&mc, ms);
	if (sret && sret != -EREMOTEIO) {
		ret = sret;
		goto out;
	}

	if (mc.mc_res.status != NFS4_OK) {
		ret = proxy_op_nfsstat_to_errno(mc.mc_res.status);
		goto out;
	}
	if (mc.mc_res.resarray.resarray_len < 2) {
		ret = -EREMOTEIO;
		goto out;
	}

	PROXY_PROGRESS4res *res = &mc.mc_res.resarray.resarray_val[1]
					   .nfs_resop4_u.opproxy_progress;

	if (res->ppr_status != NFS4_OK) {
		ret = proxy_op_nfsstat_to_errno(res->ppr_status);
		goto out;
	}

	PROXY_PROGRESS4resok *resok = &res->PROXY_PROGRESS4res_u.ppr_resok;

	if (lease_remaining_sec)
		*lease_remaining_sec = resok->ppr_lease_remaining_sec;

	uint32_t n = resok->ppr_assignments.ppr_assignments_len;

	if (n > max_assignments)
		n = max_assignments;
	for (uint32_t i = 0; i < n; i++) {
		const proxy_assignment4 *a =
			&resok->ppr_assignments.ppr_assignments_val[i];
		out_assignments[i].pa_kind = (uint32_t)a->pa_kind;
		out_assignments[i].pa_stateid = a->pa_stateid;
		out_assignments[i].pa_source_dstore_id =
			proxy_deviceid_decode(a->pa_source_deviceid);
		out_assignments[i].pa_target_dstore_id =
			proxy_deviceid_decode(a->pa_target_deviceid);
		/*
		 * pa_file_fh is the network_file_handle bytes the MDS
		 * marshalled in the reply.  Decode
		 * back to (sb_id, ino) so the PS-side OPEN+LAYOUTGET
		 * has the file identity in hand.
		 */
		out_assignments[i].pa_sb_id = 0;
		out_assignments[i].pa_ino = 0;
		if (a->pa_file_fh.nfs_fh4_len ==
		    sizeof(struct network_file_handle)) {
			struct network_file_handle nfh;

			memcpy(&nfh, a->pa_file_fh.nfs_fh4_val, sizeof(nfh));
			out_assignments[i].pa_sb_id = nfh.nfh_sb;
			out_assignments[i].pa_ino = nfh.nfh_ino;
		}
	}
	ret = (int)n;

out:
	mds_compound_fini(&mc);
	return ret;
}

int mds_session_send_proxy_done(struct mds_session *ms,
				const stateid4 *pd_stateid, nfsstat4 pd_status)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret = -EIO;
	int sret;

	if (!ms || !pd_stateid)
		return -EINVAL;

	if (mds_compound_init(&mc, 2, "proxy_done"))
		return -ENOMEM;
	if (mds_compound_add_sequence(&mc, ms))
		goto out;

	slot = mds_compound_add_op(&mc, OP_PROXY_DONE);
	if (!slot)
		goto out;
	slot->nfs_argop4_u.opproxy_done.pd_stateid = *pd_stateid;
	slot->nfs_argop4_u.opproxy_done.pd_status = pd_status;

	sret = mds_compound_send(&mc, ms);
	if (sret && sret != -EREMOTEIO) {
		ret = sret;
		goto out;
	}
	if (mc.mc_res.status != NFS4_OK) {
		ret = proxy_op_nfsstat_to_errno(mc.mc_res.status);
		goto out;
	}
	if (mc.mc_res.resarray.resarray_len < 2) {
		ret = -EREMOTEIO;
		goto out;
	}
	ret = proxy_op_nfsstat_to_errno(
		mc.mc_res.resarray.resarray_val[1]
			.nfs_resop4_u.opproxy_done.pdr_status);

out:
	mds_compound_fini(&mc);
	return ret;
}

int mds_session_send_proxy_cancel(struct mds_session *ms,
				  const stateid4 *pc_stateid)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret = -EIO;
	int sret;

	if (!ms || !pc_stateid)
		return -EINVAL;

	if (mds_compound_init(&mc, 2, "proxy_cancel"))
		return -ENOMEM;
	if (mds_compound_add_sequence(&mc, ms))
		goto out;

	slot = mds_compound_add_op(&mc, OP_PROXY_CANCEL);
	if (!slot)
		goto out;
	slot->nfs_argop4_u.opproxy_cancel.pc_stateid = *pc_stateid;

	sret = mds_compound_send(&mc, ms);
	if (sret && sret != -EREMOTEIO) {
		ret = sret;
		goto out;
	}
	if (mc.mc_res.status != NFS4_OK) {
		ret = proxy_op_nfsstat_to_errno(mc.mc_res.status);
		goto out;
	}
	if (mc.mc_res.resarray.resarray_len < 2) {
		ret = -EREMOTEIO;
		goto out;
	}
	ret = proxy_op_nfsstat_to_errno(
		mc.mc_res.resarray.resarray_val[1]
			.nfs_resop4_u.opproxy_cancel.pcr_status);

out:
	mds_compound_fini(&mc);
	return ret;
}

int ps_migration_step(struct mds_session *ms, ps_assignment_handler handler,
		      void *ctx, uint32_t *lease_remaining_sec)
{
	if (!ms)
		return -EINVAL;

	/*
	 * Cap matches the MDS's PROXY_PROGRESS_MAX_BATCH (8 in slice
	 * 6c-y).  The MDS won't send more, so a fixed-size stack
	 * buffer is sufficient and avoids any allocation in the hot
	 * polling path.
	 */
	struct ps_progress_assignment items[8];
	uint32_t lease = 0;
	int got = mds_session_send_proxy_progress(
		ms, items, sizeof(items) / sizeof(items[0]), &lease);

	if (lease_remaining_sec)
		*lease_remaining_sec = lease;
	if (got < 0)
		return got;

	int processed = 0;

	for (int i = 0; i < got; i++) {
		if (handler) {
			int hret = handler(ms, &items[i], ctx);

			if (hret < 0)
				return hret;
		}
		processed++;
	}
	return processed;
}

/* ------------------------------------------------------------------ */
/* DESTROY_SESSION                                                     */
/* ------------------------------------------------------------------ */

static void mds_destroy_session(struct mds_session *ms)
{
	struct mds_compound mc;
	nfs_argop4 *slot;

	if (mds_compound_init(&mc, 2, "destroy_session"))
		return;

	if (mds_compound_add_sequence(&mc, ms))
		goto out;

	slot = mds_compound_add_op(&mc, OP_DESTROY_SESSION);
	if (!slot)
		goto out;

	DESTROY_SESSION4args *args = &slot->nfs_argop4_u.opdestroy_session;
	memcpy(args->dsa_sessionid, ms->ms_sessionid, sizeof(sessionid4));

	mds_compound_send(&mc, ms);
out:
	mds_compound_fini(&mc);
}

/* ------------------------------------------------------------------ */
/* DESTROY_CLIENTID                                                    */
/* ------------------------------------------------------------------ */

static void mds_destroy_clientid(struct mds_session *ms)
{
	struct mds_compound mc;
	nfs_argop4 *slot;

	if (mds_compound_init(&mc, 1, "destroy_clientid"))
		return;

	slot = mds_compound_add_op(&mc, OP_DESTROY_CLIENTID);
	if (!slot)
		goto out;

	DESTROY_CLIENTID4args *args = &slot->nfs_argop4_u.opdestroy_clientid;
	args->dca_clientid = ms->ms_clientid;

	/* Solo-op, no SEQUENCE. */
	struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };

	memset(&mc.mc_res, 0, sizeof(mc.mc_res));
	clnt_call(ms->ms_clnt, NFSPROC4_COMPOUND, (xdrproc_t)xdr_COMPOUND4args,
		  (caddr_t)&mc.mc_args, (xdrproc_t)xdr_COMPOUND4res,
		  (caddr_t)&mc.mc_res, tv);
out:
	mds_compound_fini(&mc);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void mds_session_set_owner(struct mds_session *ms, const char *id)
{
	char hostname[128];
	int n;

	if (gethostname(hostname, sizeof(hostname)) < 0)
		snprintf(hostname, sizeof(hostname), "reffs-mds-client");
	/*
	 * gethostname does not guarantee NUL-termination if the hostname
	 * fills the buffer.  Force a terminator so subsequent snprintf
	 * never reads past the end.
	 */
	hostname[sizeof(hostname) - 1] = '\0';

	if (id && id[0] != '\0')
		n = snprintf(ms->ms_owner, sizeof(ms->ms_owner), "%s:%s",
			     hostname, id);
	else
		n = snprintf(ms->ms_owner, sizeof(ms->ms_owner), "%s:%u",
			     hostname, (unsigned)getpid());

	/*
	 * EXCHANGE_ID's clientowner4.co_ownerid is what the server keys
	 * client identity on.  Two distinct hosts whose FQDNs differ
	 * only past the truncation point would collide on the server
	 * after this snprintf truncates.  Rare in practice but trivially
	 * possible in container/k8s names.  When that happens, fall
	 * back to the FQDN tail (most-distinguishing component) plus
	 * PID so the truncation is at least visible/recoverable.
	 */
	if (n < 0 || (size_t)n >= sizeof(ms->ms_owner)) {
		size_t hlen = strlen(hostname);
		const char *tail = hostname;

		if (hlen > 32)
			tail = hostname + (hlen - 32);
		snprintf(ms->ms_owner, sizeof(ms->ms_owner), "reffs..%s:%u",
			 tail, (unsigned)getpid());
	}
}

/*
 * Open an NFSv4 client handle to `host`.  If `host` contains a colon
 * (e.g. "reffs-ps-a:2049"), the part after the colon is parsed as a
 * TCP port number and the connection is made directly to that port
 * via clnttcp_create -- bypassing portmap.  This is required for PS
 * deployments where the proxy listener and the native listener live
 * on different ports and the standard NFS port (2049) hosts the
 * proxy listener that does not register with rpcbind.  Without a
 * colon the host is passed straight to clnt_create which uses
 * portmap as before.
 *
 * Returns a CLIENT * on success or NULL on failure.  Caller frees
 * via clnt_destroy.
 */
static CLIENT *mds_session_clnt_open(const char *host, const char *source_ip)
{
	if (!host) {
		fprintf(stderr, "mds_session_clnt_open: NULL host\n");
		return NULL;
	}

	char host_buf[256];
	int port = 0;

	if (mds_parse_host_port(host, host_buf, sizeof(host_buf), &port) < 0) {
		fprintf(stderr,
			"mds_session_clnt_open: cannot parse host:port '%s'\n",
			host);
		return NULL;
	}

	/*
	 * No explicit port AND no source-IP binding requested -> hand
	 * the bare host string to libtirpc's portmap-driven path.  This
	 * is the only call site that still goes through portmap; the
	 * explicit-port path below bypasses it for PS deployments where
	 * the proxy listener does not register with rpcbind.
	 *
	 * When source_ip is set we MUST own the socket so we can bind()
	 * the local address before connecting.  libtirpc's clnt_create
	 * internally creates and connects the socket itself with no hook
	 * for source-IP override; the only way to control the source is
	 * to do the socket setup ourselves and hand the fd to
	 * clnttcp_create.  Fall through to the explicit-port path,
	 * defaulting the port to 2049 (the standard NFS port).  Users
	 * needing a non-default port with source-IP binding pass an
	 * explicit "host:port" host string.
	 */
	if (port == 0 && (!source_ip || source_ip[0] == '\0')) {
		CLIENT *c = clnt_create(host_buf, NFS4_PROGRAM, NFS_V4, "tcp");

		if (!c)
			fprintf(stderr,
				"mds_session_clnt_open: clnt_create('%s') failed: %s\n",
				host_buf, clnt_spcreateerror(""));
		return c;
	}

	if (port == 0)
		port = 2049;

	struct addrinfo hints = {
		.ai_family = AF_INET,
		.ai_socktype = SOCK_STREAM,
	};
	struct addrinfo *res = NULL;

	if (getaddrinfo(host_buf, NULL, &hints, &res) != 0 || !res) {
		fprintf(stderr,
			"mds_session_clnt_open: getaddrinfo('%s') failed\n",
			host_buf);
		return NULL;
	}

	struct sockaddr_in sin = *(struct sockaddr_in *)res->ai_addr;

	freeaddrinfo(res);
	sin.sin_port = htons((uint16_t)port);

	int fd = socket(AF_INET, SOCK_STREAM, 0);

	if (fd < 0) {
		fprintf(stderr, "mds_session_clnt_open: socket() failed: %s\n",
			strerror(errno));
		return NULL;
	}

	/*
	 * Bind to source_ip BEFORE bindresvport, so the privileged-port
	 * pick lands on the caller-chosen local address.  When source_ip
	 * is NULL or empty this is a no-op (source_bind returns 0
	 * immediately) and bindresvport will use the kernel-assigned
	 * local address as before.
	 *
	 * Fatal: if the caller asked for a specific source IP and the
	 * bind fails (address not on this host, etc.), there is no
	 * useful fallback -- proceeding would silently use a different
	 * source than the caller wanted.
	 */
	if (source_bind(fd, source_ip, "mds_session_clnt_open") < 0) {
		close(fd);
		return NULL;
	}

	/*
	 * Best-effort: bind to a reserved source port (< 1024) before
	 * connecting.  Some NFS servers -- notably Hammerspace Anvil
	 * with `protod_config_nfs_strict_port_checking` enabled --
	 * reject any client whose source port is >= 1024 with
	 * NFS4ERR_PERM at the compound-level hook, before EXCHANGE_ID
	 * even runs.  The libtirpc clnt_create path uses bindresvport
	 * automatically; this explicit-port branch (added for PS
	 * deployments where the listener does not register with
	 * portmap) skips that and would otherwise get an ephemeral
	 * port from the kernel, tripping strict servers.
	 *
	 * When source_ip is set, source_bind already used
	 * bindresvport_sa to bind both the source address and a
	 * privileged port in one step -- skip the second bindresvport
	 * which would return EINVAL on Linux for an already-bound fd
	 * and pollute stderr with a misleading warning.
	 *
	 * Failure on EACCES/EPERM (running non-root) is non-fatal: we
	 * fall through to the kernel-assigned port and only strict
	 * servers will reject -- which they would have done anyway.
	 * Other failures (rare) get a one-line warning so the operator
	 * is not surprised when the connect succeeds but the server
	 * rejects at EXCHANGE_ID.
	 */
	if ((!source_ip || source_ip[0] == '\0') &&
	    bindresvport(fd, NULL) < 0 && errno != EACCES && errno != EPERM)
		fprintf(stderr,
			"ec_demo: bindresvport failed (%s); strict-port "
			"servers (e.g. Hammerspace Anvil) will reject the "
			"connection with NFS4ERR_PERM\n",
			strerror(errno));

	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		int e = errno;

		fprintf(stderr,
			"mds_session_clnt_open: connect(%s:%d) failed: %s\n",
			host_buf, port, strerror(e));
		close(fd);
		errno = e;
		return NULL;
	}

	CLIENT *clnt = clnttcp_create(&sin, NFS4_PROGRAM, NFS_V4, &fd, 0, 0);

	if (!clnt) {
		fprintf(stderr,
			"mds_session_clnt_open: clnttcp_create(%s:%d) failed: %s\n",
			host_buf, port, clnt_spcreateerror(""));
		close(fd);
		return NULL;
	}
	/* clnttcp_create takes ownership of fd via the xprt; freed by clnt_destroy. */
	return clnt;
}

/*
 * mds_clnt_destroy -- destroy a CLIENT together with the AUTH
 * installed on it.
 *
 * libtirpc's clnt_destroy frees the CLIENT and its transport but does
 * not touch cl_auth: an AUTH belongs to whoever created it.  Every
 * session below installs its own -- authunix_create_default for
 * AUTH_SYS, authgss_create_default for krb5 -- over the one
 * clnt_create supplied, so each teardown has to destroy it.  The
 * codebase already assumes this ownership in both directions:
 * mds_session_create destroys the clnt_create default before
 * installing its own, and mds_compound_send_with_auth destroys the
 * per-compound override it swapped in.
 *
 * Destroying a clnt_create default is safe on paths that never got
 * that far -- libtirpc's AUTH_NONE is a singleton whose destroy is a
 * no-op.
 */
static void mds_clnt_destroy(CLIENT *clnt)
{
	if (!clnt)
		return;
	if (clnt->cl_auth) {
		auth_destroy(clnt->cl_auth);
		clnt->cl_auth = NULL;
	}
	clnt_destroy(clnt);
}

int mds_session_create(struct mds_session *ms, const char *host)
{
	int ret;

	/*
	 * Preserve caller-set fields across the memset-zero pattern.
	 * ms_owner: optional client-owner override, else default to
	 * hostname:PID.  ms_exchgid_flags: caller picks USE_PROXY_SERVER
	 * (PS-MDS path) or USE_PNFS_MDS (MDS-to-DS path); zero
	 * defaults to USE_NON_PNFS in mds_exchange_id.
	 */
	char saved_owner[256];
	uint32_t saved_exchgid = ms->ms_exchgid_flags;
	const char *saved_source_ip = ms->ms_source_ip;

	memcpy(saved_owner, ms->ms_owner, sizeof(saved_owner));
	memset(ms, 0, sizeof(*ms));
	memcpy(ms->ms_owner, saved_owner, sizeof(ms->ms_owner));
	ms->ms_exchgid_flags = saved_exchgid;
	ms->ms_source_ip = saved_source_ip;

	if (ms->ms_owner[0] == '\0')
		mds_session_set_owner(ms, NULL);

	if (pthread_mutex_init(&ms->ms_call_mutex, NULL) != 0)
		return -ENOMEM;

	ms->ms_clnt = mds_session_clnt_open(host, ms->ms_source_ip);
	if (!ms->ms_clnt) {
		pthread_mutex_destroy(&ms->ms_call_mutex);
		return -ECONNREFUSED;
	}

	/* AUTH_SYS is required by most exports; clnt_create defaults
	 * to AUTH_NONE which the server rejects with NFS4ERR_WRONGSEC.
	 * Remember the default auth on ms_auth_default so
	 * mds_compound_send_with_auth can restore it after a per-
	 * compound override.
	 */
	{
		AUTH *auth = authunix_create_default();

		if (auth) {
			auth_destroy(ms->ms_clnt->cl_auth);
			ms->ms_clnt->cl_auth = auth;
			ms->ms_auth_default = auth;
		}
	}

	ret = mds_exchange_id(ms);
	if (ret)
		goto err;

	ret = mds_create_session(ms);
	if (ret)
		goto err;

	/* Best-effort: tell the server we have no state to reclaim. */
	mds_reclaim_complete(ms);

	return 0;

err:
	if (ms->ms_clnt)
		mds_clnt_destroy(ms->ms_clnt);
	pthread_mutex_destroy(&ms->ms_call_mutex);
	memset(ms, 0, sizeof(*ms));
	return ret;
}

/*
 * TLS-protected variant of mds_session_clnt_open.  Brings up an
 * mTLS connection (via tls_starttls or tls_direct_connect) and
 * wraps the SSL+fd in a libtirpc CLIENT* via mds_tls_xprt_create.
 *
 * On success returns a CLIENT* and stores the owning SSL_CTX into
 * *ctx_out -- caller (mds_session_create_tls) attaches it to
 * ms->ms_tls_ctx so mds_session_destroy frees it after
 * clnt_destroy.  On NULL return all transient resources are
 * released here.
 */
static CLIENT *
mds_session_clnt_open_tls(const char *host, uint16_t port, const char *tls_cert,
			  const char *tls_key, const char *tls_ca, int tls_mode,
			  bool insecure_no_verify, const char *source_ip,
			  SSL_CTX **ctx_out)
{
	struct tls_client_config cfg = {
		.cert_path = (tls_cert && tls_cert[0] != '\0') ? tls_cert :
								 NULL,
		.key_path = (tls_key && tls_key[0] != '\0') ? tls_key : NULL,
		.ca_path = (tls_ca && tls_ca[0] != '\0') ? tls_ca : NULL,
		/*
		 * Bind verification to the connect target so a CA-signed
		 * cert for some other host cannot MITM us.  X509_VERIFY_PARAM
		 * accepts both DNS names and IP literals; "host" here is
		 * whatever the operator put in the [[proxy_mds]] address
		 * field, which is the same value the certificate must have
		 * issued for.
		 */
		.hostname = host,
		/*
		 * Server-cert verification is on by default; an empty
		 * tls_ca path disables verification only when the
		 * operator explicitly set tls_insecure_no_verify=true.
		 * The config parser rejects the unset case at startup
		 * so a forgotten tls_ca line cannot silently downgrade.
		 */
		.no_verify = insecure_no_verify ? 1 : 0,
	};
	SSL_CTX *ctx = NULL;
	SSL *ssl = NULL;
	int fd = -1;

	*ctx_out = NULL;

	fd = tls_tcp_connect(host, (int)port, source_ip);
	if (fd < 0)
		return NULL;

	ctx = tls_client_ctx_create(&cfg);
	if (!ctx)
		goto err;

	if (tls_mode == REFFS_PROXY_TLS_DIRECT)
		ssl = tls_direct_connect(fd, ctx, 0);
	else
		ssl = tls_starttls(fd, ctx, 0);
	if (!ssl)
		goto err;

	CLIENT *clnt = mds_tls_xprt_create(fd, ssl, NFS4_PROGRAM, NFS_V4);

	if (!clnt) {
		SSL_free(ssl);
		goto err;
	}
	/*
	 * The XPRT now owns fd + ssl.  Hand the SSL_CTX out so the
	 * session lifetime owns it; the CTX MUST outlive every SSL
	 * spawned from it (per OpenSSL contract).  mds_session_destroy
	 * frees the CTX after clnt_destroy completes.
	 */
	*ctx_out = ctx;
	return clnt;
err:
	if (ssl)
		SSL_free(ssl);
	if (ctx)
		SSL_CTX_free(ctx);
	if (fd >= 0)
		close(fd);
	return NULL;
}

int mds_session_create_tls(struct mds_session *ms, const char *host,
			   uint16_t port, const char *tls_cert,
			   const char *tls_key, const char *tls_ca,
			   int tls_mode, bool tls_insecure_no_verify)
{
	int ret;

	/*
	 * No-cert config falls back to plain TCP -- a config carrying
	 * empty cert paths is the operator saying "this listener is
	 * pre-TLS"; refusing here would force every dev / smoke topology
	 * to add a cert to the [[proxy_mds]] block.
	 */
	if (!tls_cert || tls_cert[0] == '\0' || !tls_key ||
	    tls_key[0] == '\0') {
		/*
		 * port == 0 means "no explicit port" -- pass bare host so
		 * mds_session_create's portmap path runs (the legacy
		 * behaviour for callers that don't know which port the
		 * upstream listens on).  For any explicit port -- including
		 * the standard 2049 -- encode host:port so
		 * mds_session_clnt_open bypasses portmap and connects
		 * directly.  This is required when the upstream NFS service
		 * isn't registered with the host-side rpcbind (typical for
		 * containerised reffsd or PS deployments where rpcbind on
		 * the visible IP is the host's, not the container's).
		 *
		 * IPv4-only path today: IPv6 literals contain colons and
		 * the parser strrchr's the last one; bracketing in
		 * IPv6 bracketing is not handled by this parser yet.
		 */
		if (port == 0)
			return mds_session_create(ms, host);

		/* host:port = max 256 + 1 + 5 + NUL */
		char hostport[REFFS_CONFIG_MAX_HOST + 8];
		int n = snprintf(hostport, sizeof(hostport), "%s:%u", host,
				 (unsigned)port);

		if (n < 0 || (size_t)n >= sizeof(hostport))
			return -EINVAL;
		return mds_session_create(ms, hostport);
	}

	char saved_owner[256];
	const char *saved_source_ip = ms->ms_source_ip;

	memcpy(saved_owner, ms->ms_owner, sizeof(saved_owner));
	memset(ms, 0, sizeof(*ms));
	memcpy(ms->ms_owner, saved_owner, sizeof(ms->ms_owner));
	ms->ms_source_ip = saved_source_ip;

	if (ms->ms_owner[0] == '\0')
		mds_session_set_owner(ms, NULL);

	if (pthread_mutex_init(&ms->ms_call_mutex, NULL) != 0)
		return -ENOMEM;

	SSL_CTX *tls_ctx = NULL;

	ms->ms_clnt = mds_session_clnt_open_tls(host, port, tls_cert, tls_key,
						tls_ca, tls_mode,
						tls_insecure_no_verify,
						ms->ms_source_ip, &tls_ctx);
	if (!ms->ms_clnt) {
		pthread_mutex_destroy(&ms->ms_call_mutex);
		return -ECONNREFUSED;
	}
	ms->ms_tls_ctx = tls_ctx;

	{
		AUTH *auth = authunix_create_default();

		if (auth) {
			auth_destroy(ms->ms_clnt->cl_auth);
			ms->ms_clnt->cl_auth = auth;
			ms->ms_auth_default = auth;
		}
	}

	ret = mds_exchange_id(ms);
	if (ret)
		goto err;
	ret = mds_create_session(ms);
	if (ret)
		goto err;
	mds_reclaim_complete(ms);
	return 0;

err:
	if (ms->ms_clnt)
		mds_clnt_destroy(ms->ms_clnt);
	if (ms->ms_tls_ctx) {
		SSL_CTX_free(ms->ms_tls_ctx);
		ms->ms_tls_ctx = NULL;
	}
	pthread_mutex_destroy(&ms->ms_call_mutex);
	memset(ms, 0, sizeof(*ms));
	return ret;
}

int mds_session_create_sec(struct mds_session *ms, const char *host,
			   enum ec_sec_flavor sec)
{
	return mds_session_create_sec_spn(ms, host, sec, NULL);
}

int mds_session_create_sec_spn(struct mds_session *ms, const char *host,
			       enum ec_sec_flavor sec,
			       const char *spn __attribute__((unused)))
{
#ifdef REFFS_HAVE_GSS_RPC
	if (sec == EC_SEC_SYS)
		return mds_session_create(ms, host);

	int ret;
	char saved_owner[256];
	const char *saved_source_ip = ms->ms_source_ip;

	memcpy(saved_owner, ms->ms_owner, sizeof(saved_owner));
	memset(ms, 0, sizeof(*ms));
	memcpy(ms->ms_owner, saved_owner, sizeof(ms->ms_owner));
	ms->ms_source_ip = saved_source_ip;

	if (ms->ms_owner[0] == '\0')
		mds_session_set_owner(ms, NULL);

	if (pthread_mutex_init(&ms->ms_call_mutex, NULL) != 0)
		return -ENOMEM;

	ms->ms_clnt = mds_session_clnt_open(host, ms->ms_source_ip);
	if (!ms->ms_clnt) {
		pthread_mutex_destroy(&ms->ms_call_mutex);
		return -ECONNREFUSED;
	}

	/*
	 * RPCSEC_GSS via libtirpc's authgss_create_default.
	 *
	 * The service_name passed to authgss_create_default is the
	 * target Kerberos service principal the client asks the KDC
	 * for a ticket against.
	 *
	 * Default (spn == NULL): build "nfs@<host>" -- the host-based
	 * service form, which the krb5 library canonicalizes to
	 * nfs/<host>@<REALM>.  Strip any ":port" suffix: the bare
	 * host is what canonicalizes correctly.  mds_session_clnt_open()
	 * already parses host:port for the transport; do the same here.
	 *
	 * Caller override (spn != NULL): pass the SPN verbatim.  Used
	 * by the krb5 stress reproducer to drive the server's SPN-
	 * resolution path with caller-chosen principals rather than
	 * letting the library default.  Accepted forms documented at
	 * the mds_session_create_sec_spn prototype in ec_client.h.
	 */
	char service[512];

	if (spn && spn[0]) {
		snprintf(service, sizeof(service), "%s", spn);
	} else {
		char svc_host[256];
		int svc_port = 0;

		if (mds_parse_host_port(host, svc_host, sizeof(svc_host),
					&svc_port) == 0)
			snprintf(service, sizeof(service), "nfs@%s", svc_host);
		else
			snprintf(service, sizeof(service), "nfs@%s", host);
	}

	rpc_gss_svc_t gss_svc;

	switch (sec) {
	case EC_SEC_KRB5:
		gss_svc = RPCSEC_GSS_SVC_NONE;
		break;
	case EC_SEC_KRB5I:
		gss_svc = RPCSEC_GSS_SVC_INTEGRITY;
		break;
	case EC_SEC_KRB5P:
		gss_svc = RPCSEC_GSS_SVC_PRIVACY;
		break;
	default:
		mds_clnt_destroy(ms->ms_clnt);
		return -EINVAL;
	}

	struct rpc_gss_sec gss_sec = {
		.mech = &krb5oid_desc,
		.qop = GSS_C_QOP_DEFAULT,
		.svc = gss_svc,
		.cred = GSS_C_NO_CREDENTIAL,
		.req_flags = GSS_C_MUTUAL_FLAG,
	};

	AUTH *auth = authgss_create_default(ms->ms_clnt, service, &gss_sec);

	if (!auth) {
		fprintf(stderr,
			"mds_session_create_sec: authgss_create_default failed\n");
		mds_clnt_destroy(ms->ms_clnt);
		pthread_mutex_destroy(&ms->ms_call_mutex);
		memset(ms, 0, sizeof(*ms));
		return -EACCES;
	}

	auth_destroy(ms->ms_clnt->cl_auth);
	ms->ms_clnt->cl_auth = auth;
	/*
	 * Record the default auth so send_with_auth's restore path
	 * works the same way as the AUTH_SYS session.  GSS sessions
	 * never take the AUTH_SYS-override path today (PS proxy
	 * forwarders use AUTH_SYS), but
	 * keeping the bookkeeping uniform avoids a branch in the send
	 * helper.
	 */
	ms->ms_auth_default = auth;

	ret = mds_exchange_id(ms);
	if (ret)
		goto err;

	ret = mds_create_session(ms);
	if (ret)
		goto err;

	mds_reclaim_complete(ms);
	return 0;

err:
	if (ms->ms_clnt)
		mds_clnt_destroy(ms->ms_clnt);
	pthread_mutex_destroy(&ms->ms_call_mutex);
	memset(ms, 0, sizeof(*ms));
	return ret;
#else
	(void)sec;
	return mds_session_create(ms, host);
#endif
}

void mds_session_destroy(struct mds_session *ms)
{
	if (!ms->ms_clnt)
		return;

	mds_destroy_session(ms);
	mds_destroy_clientid(ms);
	/*
	 * Tear down secondary transports (ms_clnts[1..N-1]) before the
	 * primary -- they share the same sessionid which is already
	 * destroyed on the server side by mds_destroy_session above.
	 * mds_clnt_destroy releases each transport's CLIENT* and its
	 * per-transport GSS auth.  ms_clnts[0] aliases ms_clnt and gets
	 * torn down below with the primary path so it lands exactly once.
	 */
	if (ms->ms_clnts && ms->ms_nconnect > 1) {
		for (unsigned int i = 1; i < ms->ms_nconnect; i++) {
			if (ms->ms_clnts[i])
				mds_clnt_destroy(ms->ms_clnts[i]);
		}
		free(ms->ms_clnts);
		ms->ms_clnts = NULL;
	}
	mds_clnt_destroy(ms->ms_clnt);
	/*
	 * ms_auth_default aliased the AUTH that mds_clnt_destroy just
	 * released, so forget it rather than destroying it again.
	 */
	ms->ms_auth_default = NULL;
	/*
	 * SSL_CTX must outlive every SSL spawned from it (OpenSSL
	 * contract).  The custom XPRT freed its SSL inside
	 * mds_clnt_destroy above; freeing the CTX now is safe.  No-op
	 * for plain-TCP sessions where ms_tls_ctx stays NULL.
	 */
	if (ms->ms_tls_ctx) {
		SSL_CTX_free(ms->ms_tls_ctx);
		ms->ms_tls_ctx = NULL;
	}
	pthread_mutex_destroy(&ms->ms_call_mutex);
	memset(ms, 0, sizeof(*ms));
}

#ifdef REFFS_HAVE_GSS_RPC
/*
 * BIND_CONN_TO_SESSION compound builder (RFC 8881 sec 18.34).
 *
 * Used to attach a freshly-opened secondary transport to the
 * sessionid established on the primary transport by CREATE_SESSION.
 * Sends a one-op compound (no SEQUENCE -- BIND_CONN_TO_SESSION is
 * defined as a solo op like EXCHANGE_ID / CREATE_SESSION) on the
 * given clnt; the clnt parameter is the SECONDARY transport, NOT
 * ms->ms_clnt, because we are binding THIS specific transport to
 * the session.
 *
 * cdfc4_dir = CDFC4_FORE: the secondary transport is fore-channel
 * only (the back-channel stays on ms->ms_clnt; the PS does not
 * spread its callbacks across multiple transports).
 *
 * Caller's responsibility: clnt must have its own GSS auth installed
 * (each kernel-nconnect transport carries an independent RPCSEC_GSS
 * context, which is the axis the krb5 stress harness drives).
 */
static int mds_bind_conn_to_session(struct mds_session *ms, CLIENT *clnt)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	BIND_CONN_TO_SESSION4args *args;
	int ret;

	ret = mds_compound_init(&mc, 1, "bind_conn_to_session");
	if (ret)
		return ret;

	slot = mds_compound_add_op(&mc, OP_BIND_CONN_TO_SESSION);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	args = &slot->nfs_argop4_u.opbind_conn_to_session;
	memcpy(args->bctsa_sessid, ms->ms_sessionid, sizeof(sessionid4));
	args->bctsa_dir = CDFC4_FORE;
	args->bctsa_use_conn_in_rdma_mode = false;

	struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
	enum clnt_stat rpc_stat;

	memset(&mc.mc_res, 0, sizeof(mc.mc_res));
	rpc_stat = clnt_call(clnt, NFSPROC4_COMPOUND,
			     (xdrproc_t)xdr_COMPOUND4args, (caddr_t)&mc.mc_args,
			     (xdrproc_t)xdr_COMPOUND4res, (caddr_t)&mc.mc_res,
			     tv);
	if (rpc_stat != RPC_SUCCESS) {
		mds_compound_fini(&mc);
		return -EIO;
	}

	if (mc.mc_res.status != NFS4_OK ||
	    mc.mc_res.resarray.resarray_len < 1) {
		mds_log_nfs4_err("BIND_CONN_TO_SESSION", "compound",
				 mc.mc_res.status);
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	nfs_resop4 *res_slot = &mc.mc_res.resarray.resarray_val[0];
	BIND_CONN_TO_SESSION4res *bres =
		&res_slot->nfs_resop4_u.opbind_conn_to_session;

	if (bres->bctsr_status != NFS4_OK) {
		mds_log_nfs4_err("BIND_CONN_TO_SESSION", "op",
				 bres->bctsr_status);
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	mds_compound_fini(&mc);
	return 0;
}

/*
 * Open one secondary transport for an existing session and bind it
 * to ms->ms_sessionid via BIND_CONN_TO_SESSION.
 *
 * On success, returns 0 and the caller stores the returned CLIENT*
 * in ms->ms_clnts[i].  On failure, the transport is torn down
 * before returning -- the caller does not own anything partial.
 *
 * Each call independently runs authgss_create_default, which is a
 * full GSS_INIT exchange against the KDC + server.  That is exactly
 * the load axis the krb5 multi-mount stress harness drives: N
 * transports = N parallel gss_accept_sec_context calls on the
 * server, each of which traverses the server-side identmap path.
 */
static int mds_session_open_secondary(struct mds_session *ms, const char *host,
				      enum ec_sec_flavor sec, const char *spn,
				      CLIENT **out)
{
	/*
	 * mds_session_clnt_open prints a per-step failure diagnostic
	 * on stderr; preserve whatever errno it left so the caller's
	 * "secondary transport %u/%u failed: %d" log line carries a
	 * meaningful errno rather than the historical -ECONNREFUSED
	 * fallback (which masked bindresvport / getaddrinfo / etc.
	 * as TCP rejects).
	 */
	errno = 0;
	CLIENT *clnt = mds_session_clnt_open(host, ms->ms_source_ip);

	if (!clnt)
		return errno ? -errno : -ECONNREFUSED;

	char service[512];

	if (spn && spn[0]) {
		snprintf(service, sizeof(service), "%s", spn);
	} else {
		char svc_host[256];
		int svc_port = 0;

		if (mds_parse_host_port(host, svc_host, sizeof(svc_host),
					&svc_port) == 0)
			snprintf(service, sizeof(service), "nfs@%s", svc_host);
		else
			snprintf(service, sizeof(service), "nfs@%s", host);
	}

	rpc_gss_svc_t gss_svc;

	switch (sec) {
	case EC_SEC_KRB5:
		gss_svc = RPCSEC_GSS_SVC_NONE;
		break;
	case EC_SEC_KRB5I:
		gss_svc = RPCSEC_GSS_SVC_INTEGRITY;
		break;
	case EC_SEC_KRB5P:
		gss_svc = RPCSEC_GSS_SVC_PRIVACY;
		break;
	default:
		mds_clnt_destroy(clnt);
		return -EINVAL;
	}

	struct rpc_gss_sec gss_sec = {
		.mech = &krb5oid_desc,
		.qop = GSS_C_QOP_DEFAULT,
		.svc = gss_svc,
		.cred = GSS_C_NO_CREDENTIAL,
		.req_flags = GSS_C_MUTUAL_FLAG,
	};

	AUTH *auth = authgss_create_default(clnt, service, &gss_sec);

	if (!auth) {
		fprintf(stderr,
			"mds_session_open_secondary: authgss_create_default failed\n");
		mds_clnt_destroy(clnt);
		return -EACCES;
	}

	auth_destroy(clnt->cl_auth);
	clnt->cl_auth = auth;

	int ret = mds_bind_conn_to_session(ms, clnt);

	if (ret) {
		mds_clnt_destroy(clnt);
		return ret;
	}

	*out = clnt;
	return 0;
}
#endif /* REFFS_HAVE_GSS_RPC */

int mds_session_create_sec_spn_nc(struct mds_session *ms, const char *host,
				  enum ec_sec_flavor sec, const char *spn,
				  unsigned int nconnect)
{
	if (nconnect == 0)
		return -EINVAL;

	int ret = mds_session_create_sec_spn(ms, host, sec, spn);

	if (ret)
		return ret;

	if (nconnect == 1)
		return 0;

#ifdef REFFS_HAVE_GSS_RPC
	/*
	 * AUTH_SYS sessions fall through mds_session_create_sec_spn to
	 * mds_session_create above; the secondary-transport path here
	 * is GSS-only because authgss_create_default and the per-clnt
	 * RPCSEC_GSS context are the load axis the harness drives.
	 * Future: an AUTH_SYS secondary-transport helper for non-krb5
	 * multi-transport tests.  Out of scope here.
	 */
	if (sec == EC_SEC_SYS)
		return 0;

	ms->ms_clnts = calloc(nconnect, sizeof(CLIENT *));
	if (!ms->ms_clnts) {
		mds_session_destroy(ms);
		return -ENOMEM;
	}
	ms->ms_clnts[0] = ms->ms_clnt;
	ms->ms_nconnect = 1;

	for (unsigned int i = 1; i < nconnect; i++) {
		CLIENT *clnt = NULL;

		ret = mds_session_open_secondary(ms, host, sec, spn, &clnt);
		if (ret) {
			fprintf(stderr,
				"mds_session_create_sec_spn_nc: secondary transport %u/%u failed: %d\n",
				i, nconnect, ret);
			/*
			 * Tear down all transports established so far,
			 * including the primary -- a partially-bound
			 * session is not a useful return shape for the
			 * caller (the burst worker treats the whole
			 * session as the unit of pass/fail).
			 */
			mds_session_destroy(ms);
			return ret;
		}
		ms->ms_clnts[i] = clnt;
		ms->ms_nconnect++;
	}

	return 0;
#else
	(void)spn;
	mds_session_destroy(ms);
	return -ENOSYS;
#endif
}
