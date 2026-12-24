/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_FFV2_STATUS_H
#define _REFFS_FFV2_STATUS_H

#include "nfsv42_xdr.h"
#include "nfs4/errors.h"

/*
 * Private pipeline result, outside the errno range used by these paths.
 * A CHUNK_READ terminal declaration must survive the EC and proxy layers;
 * only the NFS operation boundary converts it back to the wire status.
 */
#define FFV2_ERR_PAYLOAD_LOST (-(int)NFS4ERR_PAYLOAD_LOST)

static inline nfsstat4 ffv2_proxy_error_status(int error, nfs_opnum4 op)
{
	if (error == FFV2_ERR_PAYLOAD_LOST)
		return NFS4ERR_PAYLOAD_LOST;
	return errno_to_nfs4(error, op);
}

#endif /* _REFFS_FFV2_STATUS_H */
