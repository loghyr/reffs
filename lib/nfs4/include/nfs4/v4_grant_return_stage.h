/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_GRANT_RETURN_STAGE_H
#define _NFS4_V4_GRANT_RETURN_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

#endif
