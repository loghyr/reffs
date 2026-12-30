/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_GRANT_RETURN_BIND_H
#define _NFS4_V4_GRANT_RETURN_BIND_H

#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_issued_layout.h"
#include "nfs4/v4_ioerr_batch.h"
#include "nfs4/v4_ioerr_receipt.h"

/* Offline V4 check of a complete nonempty FILE return against the exact
 * retained grant body. The caller owns all inputs and serialization. This
 * does not publish a batch, release a layout, or authorize an MDS ACK. */
int reffs_v4_grant_return_bind(const struct reffs_v4_issued_layout *grant,
			       const struct reffs_v4_ioerr_batch *batch,
			       const uint8_t *raw_body, size_t raw_body_len,
			       const struct reffs_v4_ioerr_receipt *receipts,
			       size_t receipt_count, size_t receipt_seal_bytes);

/* Cold join after the raw body is gone: validate sealed receipt tuples and
 * exact grant membership. This does not re-prove the original raw body digest
 * or authorize repair; that was checked at batch publication. */
int reffs_v4_grant_receipts_bind(const struct reffs_v4_issued_layout *grant,
				 const struct reffs_v4_ioerr_batch *batch,
				 const struct reffs_v4_ioerr_receipt *receipts,
				 size_t receipt_count,
				 size_t receipt_seal_bytes);

#endif
