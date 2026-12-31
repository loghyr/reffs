/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_GRANT_RETURN_RECOVER_H
#define _NFS4_V4_GRANT_RETURN_RECOVER_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "nfs4/v4_ioerr_batch.h"
#include "nfs4/v4_ioerr_receipt.h"

/* Offline cold recovery from an already published batch. Caller serializes
 * the directory and owns all outputs. Every output remains unchanged on
 * refusal. The original raw XDR body is absent; its digest is preserved as
 * earlier acceptance evidence, not reconstructed here. No repair authority
 * or production MDS ACK follows from a successful read. seals_capacity is
 * measured in bytes; receipts_capacity is measured in receipt objects. */
int reffs_v4_grant_return_recover_at(
	int dirfd, const char *batch_name, const uint8_t store_id[16],
	const uint8_t super_id[16], const uint8_t file_id[16],
	uint64_t inode_no, size_t max_batch_bytes,
	struct reffs_v4_ioerr_batch *batch_out, uint8_t *seals_out,
	size_t seals_capacity, struct reffs_v4_ioerr_receipt *receipts_out,
	size_t receipts_capacity);

/* Read-only cold inventory of one caller-serialized, per-file directory
 * containing an optional checked scope marker, issued grants, receipts,
 * batches, and acceptance outcomes. The owner-bound inventory requires the
 * marker separately and checks its state ID against the retained root.
 * max_entries bounds all
 * non-dot names, including outstanding grants. Every batch is joined to
 * its grant and receipts; each acceptance outcome joins its exact batch.
 * An orphan receipt, outcome, or unknown temporary entry
 * refuses the inventory. Batch names and count remain unchanged on failure.
 * Outstanding issued grants are allowed. This does not grant repair or ACK
 * authority and has no production caller. */
int reffs_v4_grant_return_scan_at(
	int dirfd, const uint8_t store_id[16], const uint8_t super_id[16],
	const uint8_t file_id[16], uint64_t inode_no, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], size_t capacity,
	size_t *count);

/* Same checked inventory, with a per-batch accepted marker alongside each
 * sorted name. Absence of that marker means staged only, not rejected or
 * repaired. All outputs remain unchanged on refusal. */
int reffs_v4_grant_return_scan_with_outcomes_at(
	int dirfd, const uint8_t store_id[16], const uint8_t super_id[16],
	const uint8_t file_id[16], uint64_t inode_no, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], bool *accepted_out,
	size_t capacity, size_t *count);

#endif
