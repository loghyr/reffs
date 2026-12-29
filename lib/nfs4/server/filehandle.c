/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <string.h>

#include "nfsv42_xdr.h"
#include "nfsv42_names.h"
#include "reffs/log.h"
#include "reffs/rpc.h"
#include "reffs/memory.h"
#include "reffs/test.h"
#include "nfs4/compound.h"
#include "nfs4/ops.h"
#include "nfs4/errors.h"

uint32_t nfs4_op_getfh(struct compound *compound)
{
	GETFH4res *res = NFS4_OP_RES_SETUP(compound, opgetfh);
	nfsstat4 *status = &res->status;
	GETFH4resok *resok = NFS4_OP_RESOK_SETUP(res, GETFH4res_u, resok4);

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	resok->object.nfs_fh4_val = (char *)network_file_handle_construct(
		compound->c_curr_nfh.nfh_sb,
		compound->c_curr_nfh.nfh_ino);
	if (!resok->object.nfs_fh4_val) {
		*status = NFS4ERR_DELAY; // Yes, not valid, but a missing error!
		return 0;
	}
	resok->object.nfs_fh4_len = sizeof(compound->c_curr_nfh);

	return 0;
}

uint32_t nfs4_op_putfh(struct compound *compound)
{
	PUTFH4args *args = NFS4_OP_ARG_SETUP(compound, opputfh);
	PUTFH4res *res = NFS4_OP_RES_SETUP(compound, opputfh);
	nfsstat4 *status = &res->status;

	if (args->object.nfs_fh4_len != sizeof(compound->c_curr_nfh) ||
	    !args->object.nfs_fh4_val) {
		*status = NFS4ERR_BADHANDLE;
		return 0;
	}
	struct network_file_handle decoded;
	memcpy(&decoded, args->object.nfs_fh4_val, sizeof(decoded));
	struct network_file_handle *nfh = &decoded;
	if (nfh->nfh_vers != FILEHANDLE_VERSION_1 || nfh->nfh_reserved_1 ||
	    nfh->nfh_reserved_2 || nfh->nfh_reserved_3) {
		*status = NFS4ERR_BADHANDLE;
		return 0;
	}

	if (network_file_handle_empty(nfh)) {
		*status = NFS4ERR_BADHANDLE;
		return 0;
	}

	if (nfh->nfh_sb == 0 || nfh->nfh_ino == 0) {
		*status = NFS4ERR_BADHANDLE;
		return 0;
	}

	if (nfh->nfh_sb != compound->c_curr_nfh.nfh_sb) {
		super_block_put(compound->c_curr_sb);
		compound->c_curr_sb = super_block_find_for_listener(
			nfh->nfh_sb, compound->c_listener_id);
		if (!compound->c_curr_sb) {
			*status = NFS4ERR_STALE;
			return 0;
		}

		inode_active_put(compound->c_inode);
		compound->c_inode = NULL;
		/*
		 * Switching inodes: a DS attr refresh done for inode A must
		 * not suppress the fan-out needed for inode B.
		 */
		compound->c_flags &= ~COMPOUND_DS_ATTRS_REFRESHED;
	} else if (nfh->nfh_ino != compound->c_curr_nfh.nfh_ino) {
		inode_active_put(compound->c_inode);
		compound->c_inode = NULL;
		compound->c_flags &= ~COMPOUND_DS_ATTRS_REFRESHED;
	}

	compound->c_curr_nfh.nfh_sb = nfh->nfh_sb;
	compound->c_curr_nfh.nfh_ino = nfh->nfh_ino;

	if (!compound->c_inode) {
		compound->c_inode = inode_find(compound->c_curr_sb,
					       compound->c_curr_nfh.nfh_ino);
		if (!compound->c_inode) {
			*status = NFS4ERR_STALE;
			return 0;
		}
	}

	/*
	 * RFC 8881 S2.6.3.1: WRONGSEC enforcement depends on what
	 * follows this put-FH op.  Check AFTER resolving the target
	 * sb so we test against the correct export's flavor list.
	 */
	if (nfs4_putfh_should_check_wrongsec(compound)) {
		*status = nfs4_check_wrongsec(compound);
		if (*status)
			return 0;
	}

	stateid_put(compound->c_curr_stid);
	compound->c_curr_stid = NULL;

	return 0;
}

uint32_t nfs4_op_putpubfh(struct compound *compound)
{
	PUTPUBFH4res *res = NFS4_OP_RES_SETUP(compound, opputpubfh);
	nfsstat4 *status = &res->status;

	if (compound->c_curr_nfh.nfh_sb != SUPER_BLOCK_ROOT_ID) {
		super_block_put(compound->c_curr_sb);
		compound->c_curr_sb = super_block_find_for_listener(
			SUPER_BLOCK_ROOT_ID, compound->c_listener_id);
		if (!compound->c_curr_sb) {
			*status = NFS4ERR_SERVERFAULT;
			return 0;
		}
		inode_active_put(compound->c_inode);
		compound->c_inode = NULL;
	} else if (compound->c_curr_nfh.nfh_ino != INODE_ROOT_ID) {
		inode_active_put(compound->c_inode);
		compound->c_inode = NULL;
	}

	compound->c_curr_nfh.nfh_sb = SUPER_BLOCK_ROOT_ID;
	compound->c_curr_nfh.nfh_ino = INODE_ROOT_ID;

	if (!compound->c_inode) {
		compound->c_inode = inode_find(compound->c_curr_sb,
					       compound->c_curr_nfh.nfh_ino);
		if (!compound->c_inode) {
			*status = NFS4ERR_STALE;
			return 0;
		}
	}

	if (nfs4_putfh_should_check_wrongsec(compound)) {
		*status = nfs4_check_wrongsec(compound);
		if (*status)
			return 0;
	}

	stateid_put(compound->c_curr_stid);
	compound->c_curr_stid = NULL;

	return 0;
}

uint32_t nfs4_op_putrootfh(struct compound *compound)
{
	PUTROOTFH4res *res = NFS4_OP_RES_SETUP(compound, opputrootfh);
	nfsstat4 *status = &res->status;

	if (compound->c_curr_nfh.nfh_sb != SUPER_BLOCK_ROOT_ID) {
		super_block_put(compound->c_curr_sb);
		compound->c_curr_sb = super_block_find_for_listener(
			SUPER_BLOCK_ROOT_ID, compound->c_listener_id);
		if (!compound->c_curr_sb) {
			*status = NFS4ERR_SERVERFAULT;
			return 0;
		}
		inode_active_put(compound->c_inode);
		compound->c_inode = NULL;
	} else if (compound->c_curr_nfh.nfh_ino != INODE_ROOT_ID) {
		inode_active_put(compound->c_inode);
		compound->c_inode = NULL;
	}

	compound->c_curr_nfh.nfh_sb = SUPER_BLOCK_ROOT_ID;
	compound->c_curr_nfh.nfh_ino = INODE_ROOT_ID;

	if (!compound->c_inode) {
		compound->c_inode = inode_find(compound->c_curr_sb,
					       compound->c_curr_nfh.nfh_ino);
		if (!compound->c_inode) {
			*status = NFS4ERR_STALE;
			return 0;
		}
	}

	if (nfs4_putfh_should_check_wrongsec(compound)) {
		*status = nfs4_check_wrongsec(compound);
		if (*status)
			return 0;
	}

	stateid_put(compound->c_curr_stid);
	compound->c_curr_stid = NULL;

	return 0;
}

uint32_t nfs4_op_restorefh(struct compound *compound)
{
	RESTOREFH4res *res = NFS4_OP_RES_SETUP(compound, oprestorefh);
	nfsstat4 *status = &res->status;

	if (network_file_handle_empty(&compound->c_saved_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	super_block_put(compound->c_curr_sb);
	compound->c_curr_sb = super_block_get(compound->c_saved_sb);
	compound->c_curr_nfh = compound->c_saved_nfh;
	inode_active_put(compound->c_inode);
	compound->c_inode = NULL;

	if (!compound->c_inode) {
		compound->c_inode = inode_find(compound->c_curr_sb,
					       compound->c_curr_nfh.nfh_ino);
		if (!compound->c_inode) {
			*status = NFS4ERR_STALE;
			return 0;
		}
	}

	/*
	 * RFC 8881 S2.6.3.1: RESTOREFH is a put-FH op and follows
	 * the same WRONGSEC rules as PUTFH/PUTROOTFH/PUTPUBFH.
	 * Check after resolving the target sb.
	 */
	if (nfs4_putfh_should_check_wrongsec(compound)) {
		*status = nfs4_check_wrongsec(compound);
		if (*status)
			return 0;
	}

	stateid_put(compound->c_curr_stid);
	compound->c_curr_stid = NULL;
	if (compound->c_saved_stid) {
		compound->c_curr_stid = stateid_get(compound->c_saved_stid);
		verify_msg(compound->c_curr_stid,
			   "Could not get loaded stateid");
	}

	return 0;
}

uint32_t nfs4_op_savefh(struct compound *compound)
{
	SAVEFH4res *res = NFS4_OP_RES_SETUP(compound, opsavefh);
	nfsstat4 *status = &res->status;

	if (network_file_handle_empty(&compound->c_curr_nfh)) {
		*status = NFS4ERR_NOFILEHANDLE;
		return 0;
	}

	super_block_put(compound->c_saved_sb);
	compound->c_saved_sb = super_block_get(compound->c_curr_sb);
	if (!compound->c_saved_sb) {
		*status = NFS4ERR_DELAY;
		return 0;
	}

	compound->c_saved_nfh = compound->c_curr_nfh;

	stateid_put(compound->c_saved_stid);
	compound->c_saved_stid = NULL;
	if (compound->c_curr_stid) {
		compound->c_saved_stid = stateid_get(compound->c_curr_stid);
		verify_msg(compound->c_saved_stid,
			   "Could not get loaded stateid");
	}

	return 0;
}
