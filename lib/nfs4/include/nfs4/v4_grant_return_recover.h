/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_GRANT_RETURN_RECOVER_H
#define _NFS4_V4_GRANT_RETURN_RECOVER_H

#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_ioerr_batch.h"
#include "nfs4/v4_ioerr_receipt.h"

/* Offline cold recovery from an already published batch. Caller serializes
 * the directory and owns all outputs. Every output remains unchanged on
 * refusal. The original raw XDR body is absent; its digest is preserved as
 * earlier acceptance evidence, not reconstructed here. No repair authority
 * or production MDS ACK follows from a successful read. */
int reffs_v4_grant_return_recover_at(
	int dirfd, const char *batch_name, const uint8_t store_id[16],
	const uint8_t super_id[16], const uint8_t file_id[16],
	uint64_t inode_no, size_t max_batch_bytes,
	struct reffs_v4_ioerr_batch *batch_out, uint8_t *seals_out,
	size_t seals_capacity, struct reffs_v4_ioerr_receipt *receipts_out,
	size_t receipts_capacity);

#endif
