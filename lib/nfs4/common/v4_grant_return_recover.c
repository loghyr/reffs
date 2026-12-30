/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_ioerr_batch_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"
#include "nfs4/v4_issued_layout_io.h"

#define MAX_RECOVER_RECEIPTS 32U

int reffs_v4_grant_return_recover_at(
	int dirfd, const char *batch_name, const uint8_t store_id[16],
	const uint8_t super_id[16], const uint8_t file_id[16],
	uint64_t inode_no, size_t max_batch_bytes,
	struct reffs_v4_ioerr_batch *batch_out, uint8_t *seals_out,
	size_t seals_capacity, struct reffs_v4_ioerr_receipt *receipts_out,
	size_t receipts_capacity)
{
	struct reffs_v4_ioerr_receipt receipts[MAX_RECOVER_RECEIPTS];
	struct reffs_v4_issued_layout grant;
	struct reffs_v4_ioerr_batch batch;
	uint8_t body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint8_t seals[MAX_RECOVER_RECEIPTS * 32];
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	int ret;

	if (dirfd < 0 || !batch_name || !store_id || !super_id || !file_id ||
	    !inode_no || !batch_out || !seals_out || !receipts_out)
		return -EINVAL;
	if (max_batch_bytes >
	    REFFS_V4_IOERR_BATCH_FIXED_LEN + MAX_RECOVER_RECEIPTS * 32)
		max_batch_bytes = REFFS_V4_IOERR_BATCH_FIXED_LEN +
				  MAX_RECOVER_RECEIPTS * 32;
	ret = reffs_v4_ioerr_batch_read_at(dirfd, batch_name, store_id,
					   super_id, file_id, inode_no,
					   max_batch_bytes, &batch, seals,
					   MAX_RECOVER_RECEIPTS);
	if (ret)
		return ret;
	if (batch.receipt_count > seals_capacity ||
	    batch.receipt_count > receipts_capacity)
		return -ENOSPC;
	ret = reffs_v4_issued_layout_name_for(batch.file_id, batch.grant_serial,
					      grant_name, sizeof(grant_name));
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_read_at(dirfd, grant_name, batch.store_id,
					     batch.super_id, batch.file_id,
					     batch.inode_no, batch.grant_serial,
					     &grant, body, sizeof(body));
	if (ret)
		return ret;
	for (uint32_t i = 0; i < batch.receipt_count; i++) {
		ret = reffs_v4_ioerr_receipt_name_from_seal(
			seals + (size_t)i * 32, name, sizeof(name));
		if (ret)
			return ret;
		ret = reffs_v4_ioerr_receipt_read_at(dirfd, name, store_id,
						     super_id, file_id,
						     inode_no, &receipts[i]);
		if (ret)
			return ret;
	}
	ret = reffs_v4_grant_receipts_bind(&grant, &batch, receipts,
					   batch.receipt_count,
					   (size_t)batch.receipt_count * 32);
	if (ret)
		return ret;
	memcpy(seals_out, seals, (size_t)batch.receipt_count * 32);
	memcpy(receipts_out, receipts,
	       (size_t)batch.receipt_count * sizeof(*receipts_out));
	batch.receipt_seals = seals_out;
	*batch_out = batch;
	return 0;
}
