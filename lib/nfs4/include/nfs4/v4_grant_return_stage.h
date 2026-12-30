/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_GRANT_RETURN_STAGE_H
#define _NFS4_V4_GRANT_RETURN_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_issued_layout.h"
#include "nfs4/v4_ioerr_batch.h"
#include "nfs4/v4_ioerr_receipt.h"

/* Offline fixture: verify an exact cold grant and complete incoming body,
 * publish each immutable receipt, then publish the batch last. Caller owns
 * dirfd, serializes its mutations, and retains failed temporary files. A
 * zero return means the batch was synced; it is not permission to ACK a
 * LAYOUTRETURN. On post-link failure, *batch_linked reports uncertainty. */
int reffs_v4_grant_return_stage_at(int dirfd, const char *temp_prefix,
				   const struct reffs_v4_ioerr_batch *batch,
				   const uint8_t *raw_body, size_t raw_body_len,
				   const struct reffs_v4_ioerr_receipt *receipts,
				   size_t receipt_count, bool *batch_linked);

/* Offline join of exact-grant preparation and ordered receipt/batch staging.
 * Caller outputs are published only after a fully successful stage; a true
 * batch_linked on error reports uncertain durability and requires recovery.
 * This neither admits production V4 I/O nor authorizes LAYOUTRETURN ACK. */
int reffs_v4_grant_return_prepare_stage_at(
	int dirfd, const char *temp_prefix,
	const struct reffs_v4_issued_layout *grants, size_t grant_count,
	const uint8_t *raw_body, size_t raw_body_len,
	struct reffs_v4_ioerr_batch *batch,
	struct reffs_v4_ioerr_receipt *receipts_out, size_t receipt_capacity,
	uint8_t *seals_out, size_t seal_capacity, bool *batch_linked);

#endif
