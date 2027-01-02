/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_RETURN_OUTCOME_H
#define _NFS4_V4_RETURN_OUTCOME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_ioerr_batch.h"
#include "nfs4/v4_ioerr_receipt.h"

/* Offline immutable decision: one fully joined return batch was accepted.
 * This is not a claim that any reported data has been repaired. The decision
 * is published only after the grant, receipts and batch cold-join. No live
 * MDS caller or LAYOUTRETURN ACK authority exists yet. */
#define REFFS_V4_RETURN_OUTCOME_LEN 156U
#define REFFS_V4_RETURN_OUTCOME_NAME_LEN 76U

struct reffs_v4_return_outcome {
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	uint8_t batch_seal[32];
};

int reffs_v4_return_outcome_name(
	const char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN],
	char name[REFFS_V4_RETURN_OUTCOME_NAME_LEN]);
int reffs_v4_return_outcome_encode(const struct reffs_v4_return_outcome *outcome,
				   uint8_t bytes[REFFS_V4_RETURN_OUTCOME_LEN]);
int reffs_v4_return_outcome_decode(const uint8_t *bytes, size_t length,
				   struct reffs_v4_return_outcome *outcome);

/* The caller owns and serializes dirfd. A full cold grant/receipt/batch join
 * precedes immutable publication. An exact existing outcome is a retry.
 * On post-link failure *linked remains true; inspect it before any retry.
 * A zero return means synced bytes, never permission for a live MDS ACK. */
int reffs_v4_return_outcome_publish_at(int dirfd, const char *temp_name,
				       const char *batch_name,
				       const uint8_t store_id[16],
				       const uint8_t super_id[16],
				       const uint8_t file_id[16],
				       uint64_t inode_no,
				       size_t max_batch_bytes, bool *linked);

/* Cold join the outcome with the exact batch, grant and receipts. Outputs
 * remain unchanged on refusal; the batch points at caller-owned seals_out. */
int reffs_v4_return_outcome_read_at(int dirfd, const char *outcome_name,
				    const uint8_t store_id[16],
				    const uint8_t super_id[16],
				    const uint8_t file_id[16],
				    uint64_t inode_no, size_t max_batch_bytes,
				    struct reffs_v4_ioerr_batch *batch_out,
				    uint8_t *seals_out, size_t seals_capacity,
				    struct reffs_v4_ioerr_receipt *receipts_out,
				    size_t receipts_capacity);

int reffs_v4_return_outcome_sync_file(int fd);
int reffs_v4_return_outcome_sync_directory(int dirfd);

#endif
